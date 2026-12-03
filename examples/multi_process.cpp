// multi_process: cross-process program flow. The parent spawns K child processes of itself; work
// items carrying SVKT flow ids travel parent -> child -> parent over local TCP, so the viewer
// (connected to all K+1 producers, each running its own svkt server on its own port) draws
// arrows across processes:
//
//   parent "dispatch item" (flow begin) -> child "process item" (flow step)
//                                       -> parent "collect result" (flow end)
//
//   multi_process [--children K] [--seconds N] [--port P] [--bind ADDR] [--name NAME]
//                 [--save PREFIX] [--no-discovery] [--no-server]
//                 [--auth-token T] [--auth-password USER:PASS] [--auth-keys FILE]
// With --save PREFIX every process saves PREFIX_<role>.svkt at exit. The --auth-* options apply to every process.
#include <svkt/svkt.hpp>

#include "example_common.hpp"
#include "example_net.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
namespace xn = example::net;

// kHello: child -> parent once after connecting; item = child index, flow = the child's svkt port.
enum : uint32_t { kWork = 1, kResult = 2, kStop = 3, kHello = 4 };
struct Msg {
    uint32_t type;
    uint32_t item;
    uint64_t flow;
    double value;
};
static_assert(sizeof(Msg) == 24, "wire message layout");

void busy_us(double us) {
    const auto end = Clock::now() + std::chrono::duration<double, std::micro>(us);
    while (Clock::now() < end) {
    }
}

std::string save_name(const std::string& prefix, const std::string& role) {
    return prefix.empty() ? std::string() : prefix + "_" + role + ".svkt";
}

// ---------------------------------------------------------------------------------------
// Child
// ---------------------------------------------------------------------------------------
int run_child(const example::Options& o) {
    char role[32];
    std::snprintf(role, sizeof role, "child%d", o.child_index);
    svkt::Config cfg = example::make_config(o, std::string("mp_") + role);
    if (!svkt::init(cfg)) return 1;
    svkt::set_thread_name("receiver");
    xn::startup();
    xn::sock_t s = xn::connect_loopback(static_cast<uint16_t>(o.parent_port));
    if (s == xn::kBad) {
        std::fprintf(stderr, "%s: cannot connect to parent port %d\n", role, o.parent_port);
        return 1;
    }
    {
        // Tell the parent which svkt port this child listens on, so the parent prints every producer's port in
        // one place (a child's stdout is not necessarily connected to the parent's stdout).
        const Msg hello{kHello, static_cast<uint32_t>(o.child_index), svkt::stats().port, 0};
        xn::send_all(s, &hello, sizeof hello);
    }

    std::mutex mu;
    std::condition_variable cv;
    std::deque<Msg> q;
    bool done = false;
    std::mutex send_mu;
    std::thread worker([&] {
        svkt::set_thread_name("worker");
        std::mt19937 rng(static_cast<unsigned>(o.child_index) * 31u + 7u);
        std::uniform_real_distribution<double> uni(0, 1);
        for (;;) {
            Msg m;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return done || !q.empty(); });
                if (q.empty()) return;
                m = q.front();
                q.pop_front();
            }
            SVKT_ZONE("process item").flow_step(m.flow).args("item", m.item, "child", o.child_index);
            {
                SVKT_ZONE("decode", svkt::Level::Detail);
                busy_us(150);
            }
            double value;
            {
                SVKT_ZONE_NAMED(c, "compute");
                busy_us(400 + 800 * uni(rng));
                value = uni(rng);
                c.arg("value", value);
            }
            if (value > 0.995) SVKT_MESSAGEF(svkt::Level::Important, "item %u: unusual value %.4f", m.item, value);
            Msg r{kResult, m.item, m.flow, value};
            std::lock_guard<std::mutex> lk(send_mu);
            xn::send_all(s, &r, sizeof r);
        }
    });
    for (;;) {
        Msg m;
        if (!xn::recv_all(s, &m, sizeof m) || m.type == kStop) break;
        {
            SVKT_ZONE("receive item").arg("item", m.item);
            std::lock_guard<std::mutex> lk(mu);
            q.push_back(m);
            SVKT_PLOT("child queue", static_cast<double>(q.size()));
        }
        cv.notify_one();
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
    }
    cv.notify_all();
    worker.join();
    xn::close_sock(s);
    example::save_and_report(save_name(o.save, role));
    svkt::shutdown();
    return 0;
}

// ---------------------------------------------------------------------------------------
// Parent
// ---------------------------------------------------------------------------------------
int run_parent(const example::Options& o) {
    if (!svkt::init(example::make_config(o, "mp_parent"))) return 1;
    svkt::set_thread_name("dispatcher");
    example::print_startup("multi_process parent");
    xn::startup();
    uint16_t ipc_port = 0;
    xn::sock_t l = xn::listen_loopback(ipc_port);
    if (l == xn::kBad) {
        std::fprintf(stderr, "cannot listen for IPC\n");
        return 1;
    }
    const int k = std::clamp(o.children, 1, 15);
    const std::string exe = xn::self_path();
    std::vector<xn::Child> children(static_cast<size_t>(k));
    for (int i = 0; i < k; ++i) {
        std::vector<std::string> args = {"--child", std::to_string(i),      "--parent-port", std::to_string(ipc_port),
                                         "--port",  std::to_string(o.port), "--bind",        o.bind};
        if (!o.discovery) args.push_back("--no-discovery");
        if (!o.multicast) args.push_back("--no-multicast");
        if (!o.server) args.push_back("--no-server");
        if (!o.save.empty()) {
            args.push_back("--save");
            args.push_back(o.save);
        }
        // The children's ports need the same authentication as the parent's (demo options: on the command line).
        const auto forward = [&](const char* flag, const std::string& value) {
            if (value.empty()) return;
            args.push_back(flag);
            args.push_back(value);
        };
        forward("--auth-token", o.auth_token);
        forward("--auth-password", o.auth_password);
        forward("--auth-keys", o.auth_keys);
        SVKT_ZONE("spawn child").arg("index", i);
        if (!xn::spawn(exe, args, children[static_cast<size_t>(i)])) {
            std::fprintf(stderr, "failed to spawn child %d\n", i);
            return 1;
        }
    }
    // Children connect in any order; each first sends kHello{index, svkt port}. conns[] is indexed by child.
    std::vector<xn::sock_t> conns(static_cast<size_t>(k), xn::kBad);
    std::string ports = std::to_string(svkt::stats().port);
    for (int i = 0; i < k; ++i) {
        xn::sock_t s = xn::accept_one(l);
        Msg hello{};
        if (s == xn::kBad || !xn::recv_all(s, &hello, sizeof hello) || hello.type != kHello ||
            hello.item >= static_cast<uint32_t>(k) || conns[hello.item] != xn::kBad) {
            std::fprintf(stderr, "accept / child hello failed\n");
            return 1;
        }
        conns[hello.item] = s;
        std::printf("multi_process parent: child%u svkt port %llu\n", hello.item,
                    static_cast<unsigned long long>(hello.flow));
        ports += "," + std::to_string(hello.flow);
    }
    xn::close_sock(l);
    // One line with every producer's port, e.g. for: svkt capture 127.0.0.1:P1 127.0.0.1:P2 ... -o all.svkt
    std::printf("multi_process: all producers ready, svkt ports %s\n", ports.c_str());
    std::fflush(stdout);

    std::atomic<uint64_t> results{0};
    std::atomic<int> readers_done{0};
    std::vector<std::thread> readers;
    std::mutex t_mu;
    std::vector<Clock::time_point> sent_at(1u << 20);
    for (int i = 0; i < k; ++i) {
        readers.emplace_back([&, i] {
            char name[32];
            std::snprintf(name, sizeof name, "collector %d", i);
            svkt::set_thread_name(name);
            Msg m;
            while (xn::recv_all(conns[static_cast<size_t>(i)], &m, sizeof m)) {
                SVKT_ZONE("collect result").flow_end(m.flow).args("item", m.item, "value", m.value);
                Clock::time_point t0;
                {
                    std::lock_guard<std::mutex> lk(t_mu);
                    t0 = sent_at[m.item % sent_at.size()];
                }
                const double rtt_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                SVKT_PLOT("round trip ms", rtt_ms);
                results.fetch_add(1);
            }
            readers_done.fetch_add(1);
        });
    }

    const auto t_start = Clock::now();
    uint32_t item = 0;
    {
        SVKT_ZONE("dispatch loop", svkt::Level::Important);
        while (!example::stop_flag().load()) {
            if (o.seconds > 0 && Clock::now() - t_start >= std::chrono::duration<double>(o.seconds)) break;
            const int target = static_cast<int>(item % static_cast<uint32_t>(k));
            {
                const uint64_t fid = svkt::new_flow_id();  // travels with the item to the child
                SVKT_ZONE("dispatch item").flow_begin(fid).args("item", item, "child", target);
                {
                    std::lock_guard<std::mutex> lk(t_mu);
                    sent_at[item % sent_at.size()] = Clock::now();
                }
                Msg m{kWork, item, fid, 0};
                xn::send_all(conns[static_cast<size_t>(target)], &m, sizeof m);
            }
            ++item;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    for (auto s : conns) {
        Msg m{kStop, 0, 0, 0};
        xn::send_all(s, &m, sizeof m);
    }
    int failures = 0;
    for (auto& c : children) failures += xn::wait_child(c) != 0;
    // The children have exited, so each collector reads the remaining results and then sees end of stream. Should
    // one still be blocked after a grace period, shutdown_sock() wakes it; sockets are closed only after the join
    // (see example_net.hpp).
    const auto t_grace = Clock::now() + std::chrono::seconds(5);
    while (readers_done.load() < k && Clock::now() < t_grace) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    for (auto s : conns) xn::shutdown_sock(s);
    for (auto& t : readers) t.join();
    for (auto s : conns) xn::close_sock(s);
    std::printf("dispatched %u items, %llu results, %d child failures\n", item,
                static_cast<unsigned long long>(results.load()), failures);
    example::print_stats();
    example::save_and_report(save_name(o.save, "parent"));
    svkt::shutdown();
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    example::Options o;
    if (!example::parse(argc, argv, o, " [--children K]")) return 0;
    example::install_ctrl_c();
    return o.child_index >= 0 ? run_child(o) : run_parent(o);
}
