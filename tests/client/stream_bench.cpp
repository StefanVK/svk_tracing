// svkt_stream_bench: instrumentation overhead and streaming throughput with a live consumer
// connected over loopback TCP (not part of ctest).
//
//   svkt_stream_bench [--seconds S] [--threads N] [--quick]
//
// For several target event rates (paced writer threads emitting static zones) and an unpaced
// "max rate" run, a consumer thread receives the stream and counts records; reported:
// events written / received / reported lost (Dropped), streamed MB/s, per-event cost of the
// zone (p50 .. max, from timestamps around each zone) while streaming.
#include <svkt/svkt.hpp>

#include "core.hpp"
#include "net.hpp"
#include "server.hpp"

#include <svkt/protocol.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

namespace net = svkt::detail::net;
namespace proto = svkt::proto;
using Clock = std::chrono::steady_clock;

struct ConsumerStats {
    std::atomic<uint64_t> records{0}, bytes{0}, dropped{0}, events_msgs{0};
    std::atomic<bool> history_done{false};
};

// Lightweight consumer: frames messages, counts Events records and Dropped counts.
void consumer_main(uint16_t port, std::atomic<bool>& stop, ConsumerStats& st) {
    net::Socket s;
    if (!net::connect_tcp("127.0.0.1", port, s, 3000)) {
        std::fprintf(stderr, "consumer: connect failed\n");
        return;
    }
    std::vector<uint8_t> hdr;
    proto::write_stream_header(hdr, proto::Role::Consumer);
    net::send_all(s.get(), hdr.data(), hdr.size());
    std::vector<uint8_t> buf;
    std::vector<uint8_t> tmp(1u << 20);
    bool header = false;
    auto last_ping = Clock::now();
    uint64_t token = 0;
    while (!stop.load(std::memory_order_relaxed)) {
        if (Clock::now() - last_ping > std::chrono::milliseconds(500)) {
            std::vector<uint8_t> p;
            proto::Writer w(p);
            size_t t = w.begin_message(proto::Msg::Ping);
            w.u64(++token);
            w.u64(0);
            w.end_message(t);
            net::send_all(s.get(), p.data(), p.size());
            last_ping = Clock::now();
        }
        long n = net::recv_timeout(s.get(), tmp.data(), tmp.size(), 20);
        if (n < 0) break;
        if (n == 0) continue;
        st.bytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
        buf.insert(buf.end(), tmp.data(), tmp.data() + n);
        size_t off = 0;
        if (!header) {
            if (buf.size() < 8) continue;
            header = true;
            off = 8;
        }
        uint64_t recs = 0;
        while (buf.size() - off >= 4) {
            uint32_t size;
            std::memcpy(&size, buf.data() + off, 4);
            if (buf.size() - off - 4 < size) break;
            const uint8_t type = buf[off + 4];
            const uint8_t* body = buf.data() + off + 5;
            const size_t blen = size - 1;
            if (type == static_cast<uint8_t>(proto::Msg::Events) && blen >= 8) {
                st.events_msgs.fetch_add(1, std::memory_order_relaxed);
                for (size_t p = 8; p + 3 <= blen;) {
                    uint16_t bs;
                    std::memcpy(&bs, body + p + 1, 2);
                    p += 3u + bs;
                    ++recs;
                }
            } else if (type == static_cast<uint8_t>(proto::Msg::Dropped) && blen >= 16) {
                uint64_t c;
                std::memcpy(&c, body + 8, 8);
                st.dropped.fetch_add(c, std::memory_order_relaxed);
            } else if (type == static_cast<uint8_t>(proto::Msg::HistoryEnd)) {
                st.history_done.store(true);
            }
            off += 4 + size;
        }
        st.records.fetch_add(recs, std::memory_order_relaxed);
        buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(off));
    }
}

struct Histo {
    // log2 buckets of ns (bucket i: [2^i, 2^(i+1)))
    uint64_t b[40] = {};
    uint64_t n = 0;
    double max_ns = 0;
    void add(double ns) {
        int i = 0;
        for (double v = ns; v >= 2.0 && i < 39; v /= 2.0) ++i;
        ++b[i];
        ++n;
        if (ns > max_ns) max_ns = ns;
    }
    void merge(const Histo& o) {
        for (int i = 0; i < 40; ++i) b[i] += o.b[i];
        n += o.n;
        max_ns = std::max(max_ns, o.max_ns);
    }
    double pct(double p) const {
        const uint64_t target = static_cast<uint64_t>(p * static_cast<double>(n));
        uint64_t acc = 0;
        for (int i = 0; i < 40; ++i) {
            acc += b[i];
            if (acc > target) return static_cast<double>(1ull << (i + 1));  // bucket upper bound
        }
        return max_ns;
    }
};

struct RunResult {
    uint64_t written, received, dropped;
    double seconds, mbps;
    Histo h;
};

// target_rate: total events/s (0 = unpaced).
RunResult run(uint16_t port, unsigned threads, double seconds, double target_rate, bool with_consumer) {
    ConsumerStats cs;
    std::atomic<bool> stop_consumer{false};
    std::thread consumer;
    if (with_consumer) consumer = std::thread(consumer_main, port, std::ref(stop_consumer), std::ref(cs));
    else cs.history_done = true;
    for (int i = 0; i < 500 && !cs.history_done.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const uint64_t rec0 = cs.records.load(), bytes0 = cs.bytes.load(), drop0 = cs.dropped.load();
    const svkt::Stats s0 = svkt::stats();

    std::atomic<bool> stop{false};
    std::vector<Histo> hs(threads);
    std::vector<std::thread> ws;
    const double npt = svkt::ns_per_tick();
    const auto t0 = Clock::now();
    for (unsigned t = 0; t < threads; ++t) {
        ws.emplace_back([&, t] {
            Histo& h = hs[t];
            const double per_thread = target_rate / threads;
            uint64_t n = 0;
            const auto start = Clock::now();
            while (!stop.load(std::memory_order_relaxed)) {
                for (int k = 0; k < 256; ++k) {
                    const uint64_t a = svkt::now_ticks();
                    {
                        SVKT_ZONE("stream_bench_zone");
                    }
                    const uint64_t b = svkt::now_ticks();
                    h.add(static_cast<double>(b - a) * npt);
                }
                n += 256;
                if (per_thread > 0) {
                    // pace: wait until n events are due
                    const auto due = start + std::chrono::duration_cast<Clock::duration>(
                                                 std::chrono::duration<double>(static_cast<double>(n) / per_thread));
                    while (Clock::now() < due && !stop.load(std::memory_order_relaxed)) {
                    }
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    stop = true;
    for (auto& w : ws) w.join();
    const double dt = std::chrono::duration<double>(Clock::now() - t0).count();
    const svkt::Stats s1 = svkt::stats();
    // let the stream drain
    uint64_t last = ~0ull;
    for (int i = 0; i < 300 && with_consumer; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const uint64_t r = cs.records.load() + cs.dropped.load();
        if (r == last && i > 25) break;
        last = r;
    }
    const double dt_drain = std::chrono::duration<double>(Clock::now() - t0).count();
    stop_consumer = true;
    if (consumer.joinable()) consumer.join();
    RunResult r{};
    r.written = s1.events_written - s0.events_written;
    r.received = cs.records.load() - rec0;
    r.dropped = cs.dropped.load() - drop0;
    r.seconds = dt;
    r.mbps = static_cast<double>(cs.bytes.load() - bytes0) / dt_drain / 1e6;
    for (auto& h : hs) r.h.merge(h);
    // wait until the server noticed the disconnect
    for (int i = 0; i < 200 && svkt::stats().client_connected; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 3;
    unsigned threads = 4;
    bool quick = false;
    bool baseline = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc)
            threads = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--quick")) quick = true;
        else if (!std::strcmp(argv[i], "--baseline")) baseline = true;  // also run without a consumer
    }
    if (quick) seconds = 1;
    svkt::Config c;
    c.process_name = "svkt_stream_bench";
    c.enable_discovery = false;
    c.bind_address = "127.0.0.1";
    c.port = 0;
    if (!svkt::init(c)) return 1;
    const uint16_t port = svkt::stats().port;
    std::printf("svkt_stream_bench: server on 127.0.0.1:%u, %u writer threads, %.1f s per run, pool %" PRIu64
                " chunks\n",
                port, threads, seconds, svkt::stats().chunks_total);
    std::printf("%12s %12s %12s %12s %8s %9s | zone cost ns: %6s %6s %7s %8s %9s\n", "target ev/s", "written/s",
                "received", "lost(Drop)", "recv %", "MB/s", "p50", "p99", "p99.9", "p99.99", "max");
    const double rates[] = {1e6, 4e6, 10e6, 20e6, 0};
    for (int pass = baseline ? 0 : 1; pass < 2; ++pass) {
        std::printf(pass == 0 ? "-- without consumer (baseline) --\n" : "-- consumer connected --\n");
        for (double rate : rates) {
            RunResult r = run(port, threads, seconds, rate, pass == 1);
            char tgt[32];
            if (rate > 0) std::snprintf(tgt, sizeof tgt, "%.0f", rate);
            else std::snprintf(tgt, sizeof tgt, "max");
            std::printf("%12s %12.0f %12" PRIu64 " %12" PRIu64 " %7.1f%% %9.1f | %18.0f %6.0f %7.0f %8.0f %9.0f\n", tgt,
                        static_cast<double>(r.written) / r.seconds, r.received, r.dropped,
                        r.written ? 100.0 * static_cast<double>(r.received) / static_cast<double>(r.written) : 0.0,
                        r.mbps, r.h.pct(0.5), r.h.pct(0.99), r.h.pct(0.999), r.h.pct(0.9999), r.h.max_ns);
            std::fflush(stdout);
        }
    }
    const svkt::detail::SlowPathStats sp = svkt::detail::slow_path_stats();
    std::printf("chunk switches %" PRIu64 ", self-recycled %" PRIu64 ", chunks dropped %" PRIu64
                ", max switch %.0f us\n",
                sp.switches, sp.self_recycles, sp.chunks_dropped, sp.max_switch_ns / 1000.0);
    const svkt::detail::ServerDetails d = svkt::detail::server_details();
    std::printf("server: records sent %" PRIu64 ", lost %" PRIu64 ", recovered %" PRIu64 ", recovery scans %" PRIu64
                "\n",
                d.records_sent, d.records_lost, d.records_recovered, d.recovery_scans);
    std::printf("(zone cost percentiles are log2 bucket upper bounds; includes two now_ticks() calls)\n");
    svkt::shutdown();
    return 0;
}
