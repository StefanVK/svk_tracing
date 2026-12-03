// commands: commands from a client, each traced as an svkt::AsyncZone of the group "Commands" (USER_GUIDE
// "Async zones"). A client thread submits named commands; a pool of workers runs several at once; a command
// that waits for the device is finished later by the "device" thread. Each command's bar runs from its
// submission to its end, on whichever thread that happens: in the viewer the group "Commands" packs the
// overlapping commands into rows, each bar named after its command, and its header strip counts how many
// are in flight.
//
//   svkt_example_commands [--seconds N] [--port P] [--bind ADDR] [--save FILE] [--no-discovery] [--no-server]
//                         [--auth-token T] [--auth-password USER:PASS] [--auth-keys FILE]
#include <svkt/coro.hpp>  // svkt::FiberScope
#include <svkt/svkt.hpp>

#include "example_common.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Command {
    uint64_t id = 0;
    std::string name;
    int work_us = 0;
    bool needs_device = false;
    svkt::AsyncZone trace;  // the command's bar: begun at submission, ended when the command is done
};
using CommandPtr = std::unique_ptr<Command>;

// A closable blocking queue.
class Queue {
public:
    void push(CommandPtr c) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            q_.push_back(std::move(c));
        }
        cv_.notify_one();
    }
    CommandPtr pop() {  // nullptr once closed and empty
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this] { return closed_ || !q_.empty(); });
        if (q_.empty()) return nullptr;
        CommandPtr c = std::move(q_.front());
        q_.pop_front();
        return c;
    }
    void close() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            closed_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<CommandPtr> q_;
    bool closed_ = false;
};

Queue g_work, g_device;

void spin_us(int us) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < end) {
    }
}

void client(double seconds) {
    svkt::set_thread_name("client");
    static const char* const kNames[] = {"LoadRecipe", "StartCamera", "SetExposure",
                                         "Calibrate",  "MoveAxis",    "ReadStatus"};
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    uint32_t rnd = 12345;
    uint64_t id = 0;
    while (std::chrono::steady_clock::now() < t_end && !example::stop_flag()) {
        // A burst of 1-5 commands: more than there are workers, so some wait in the queue.
        rnd = rnd * 1664525u + 1013904223u;
        for (uint32_t n = 1 + (rnd >> 24) % 5; n > 0; --n) {
            rnd = rnd * 1664525u + 1013904223u;
            auto cmd = std::make_unique<Command>();
            cmd->id = ++id;
            cmd->name = kNames[(rnd >> 8) % 6];
            cmd->work_us = 500 + static_cast<int>((rnd >> 16) % 4000);
            cmd->needs_device = (rnd >> 4) % 3 == 0;
            // The bar begins now; its runtime name and args are written when it ends.
            SVKT_ASYNC_BEGIN(cmd->trace, "Commands").name(cmd->name).arg("id", cmd->id);
            g_work.push(std::move(cmd));
            spin_us(200);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    g_work.close();
}

void execute(const Command& cmd) {
    SVKT_ZONE("execute");
    spin_us(cmd.work_us);
}

void worker(int index) {
    svkt::set_thread_name("worker " + std::to_string(index));
    while (CommandPtr cmd = g_work.pop()) {
        // Optional: while this thread works on the command, its zones go to the command's row (the thread
        // shows a slice linked to it). Without the scope they stay on the thread.
        if (svkt::Fiber* f = cmd->trace.fiber()) {
            svkt::FiberScope scope(*f);
            execute(*cmd);
        } else {
            execute(*cmd);
        }
        if (cmd->needs_device) g_device.push(std::move(cmd));  // finished on another thread
        else cmd->trace.end();                                 // or let ~Command end it
    }
}

void device() {
    svkt::set_thread_name("device");
    while (CommandPtr cmd = g_device.pop()) {
        {
            SVKT_ZONE("device io");
            spin_us(1500);
        }
        cmd.reset();  // ~AsyncZone ends the bar here
    }
}

}  // namespace

int main(int argc, char** argv) {
    example::Options o;
    o.seconds = 3;
    if (!example::parse(argc, argv, o)) return 0;
    example::install_ctrl_c();
    if (!svkt::init(example::make_config(o, "commands"))) return 1;
    example::print_startup("commands");

    std::thread dev(device);
    std::vector<std::thread> workers;
    for (int i = 1; i <= 3; ++i) workers.emplace_back(worker, i);
    client(o.seconds > 0 ? o.seconds : 1e9);  // 0: until Ctrl+C
    for (auto& w : workers) w.join();
    g_device.close();
    dev.join();

    example::print_stats();
    example::save_and_report(o.save);
    svkt::shutdown();
    return 0;
}
