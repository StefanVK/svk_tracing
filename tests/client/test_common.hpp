#pragma once

#include "svkt_test_decoder.hpp"

#include <svkt/svkt.hpp>

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

namespace svkt_test {

inline std::string temp_path(const std::string& name) {
    namespace fs = std::filesystem;
    static const fs::path dir = [] {
        fs::path d =
            fs::temp_directory_path() / ("svkt_client_tests_" + std::to_string(svkt::instance_id() & 0xFFFFFF));
        fs::create_directories(d);
        return d;
    }();
    return (dir / name).string();
}

// Config for tests: no networking, no discovery, no process metrics (their thread and samples would
// change the thread and event counts the tests check; test_metrics.cpp covers them).
inline svkt::Config test_config() {
    svkt::Config c;
    c.enable_server = false;
    c.enable_discovery = false;
    c.port = 0;
    c.bind_address = "127.0.0.1";
    c.metrics_interval_ms = 0;
    return c;
}

inline File save_and_load(const std::string& name) {
    std::string p = temp_path(name);
    bool ok = svkt::save(p.c_str());
    File f = ok ? load(p) : File{};
    if (!ok) f.errors.push_back("save failed");
    std::error_code ec;
    std::filesystem::remove(p, ec);
    return f;
}

// Simple reusable barrier (C++20 std::barrier works too, but this keeps g++ 11 + MSVC identical).
class Latch {
public:
    void open() { flag_.store(true, std::memory_order_release); }
    void wait() const {
        while (!flag_.load(std::memory_order_acquire)) std::this_thread::yield();
    }

private:
    std::atomic<bool> flag_{false};
};

}  // namespace svkt_test
