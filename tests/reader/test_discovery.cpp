// Discovery: announcement parsing, registry scanning (with dead-pid pruning), dedupe by instance id.
#include "temp_path.hpp"

#include <ostream>
#include <doctest/doctest.h>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/platform.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace svkt::reader;
namespace fs = std::filesystem;

namespace {

Announcement ann(uint64_t instance, uint32_t pid, uint16_t port, const char* name = "proc") {
    Announcement a;
    a.protocol_version = 1;
    a.tcp_port = port;
    a.pid = pid;
    a.instance_id = instance;
    a.busy = false;
    a.process_name = name;
    a.host_name = "h";
    a.clock_domain_id = "d";
    return a;
}

void write_file(const fs::path& p, const std::vector<uint8_t>& bytes) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

std::string hex16(uint64_t v) {
    char b[17];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

TEST_CASE("discovery: announcement encode/parse and malformed input") {
    Announcement a = ann(0x1234, 77, 47474, "camera");
    a.busy = true;
    auto bytes = encode_announcement(a);
    Announcement b;
    REQUIRE(parse_announcement(bytes, b));
    CHECK(b.instance_id == 0x1234);
    CHECK(b.pid == 77);
    CHECK(b.tcp_port == 47474);
    CHECK(b.busy);
    CHECK(b.process_name == "camera");
    CHECK(b.clock_domain_id == "d");
    // trailing bytes are fine
    auto longer = bytes;
    longer.push_back(1);
    CHECK(parse_announcement(longer, b));
    // truncated / bad magic / zero port / zero instance
    for (size_t n = 0; n < bytes.size(); ++n) CHECK_FALSE(parse_announcement(std::span(bytes.data(), n), b));
    auto bad = bytes;
    bad[0] = 'X';
    CHECK_FALSE(parse_announcement(bad, b));
    CHECK_FALSE(parse_announcement(encode_announcement(ann(0x1, 1, 0)), b));
    CHECK_FALSE(parse_announcement(encode_announcement(ann(0x0, 1, 5)), b));
}

TEST_CASE("discovery: datagrams dedupe by instance id and prefer loopback") {
    DiscoveryOptions o;
    o.multicast = false;
    o.registry = false;
    Discovery d(o);
    d.ingest_datagram(encode_announcement(ann(0xAA, 1, 5000)), "10.9.8.7");
    d.ingest_datagram(encode_announcement(ann(0xAA, 1, 5000)), "127.0.0.1");
    d.ingest_datagram(encode_announcement(ann(0xAA, 1, 5000)), "10.9.8.7");
    d.ingest_datagram(encode_announcement(ann(0xBB, 2, 5001, "other")), "10.9.8.6");
    std::vector<uint8_t> junk = {1, 2, 3};
    d.ingest_datagram(junk, "1.2.3.4");
    auto list = d.producers();
    REQUIRE(list.size() == 2);
    const ProducerInfo* aa = list[0].ann.instance_id == 0xAA ? &list[0] : &list[1];
    CHECK(aa->local);
    CHECK(aa->address == "127.0.0.1");
    CHECK(aa->endpoint() == "127.0.0.1:5000");
    CHECK(aa->via_multicast);
}

TEST_CASE("discovery: registry scan, dead pid pruning, unrelated files untouched") {
    const svkt::test::TempPath tmp_dir("test_registry");
    const fs::path& dir = tmp_dir.path();
    fs::create_directories(dir);
    const uint64_t alive = 0x00000000000A11CEull, dead = 0x00000000000DEADull, mism = 0x123ull;
    write_file(dir / (hex16(alive) + ".ann"), encode_announcement(ann(alive, current_pid(), 40001, "me")));
    // A pid that does not exist (Windows pids are multiples of 4; this one is odd and huge).
    write_file(dir / (hex16(dead) + ".ann"), encode_announcement(ann(dead, 0x7FFFFFF1u, 40002, "gone")));
    write_file(dir / (hex16(0x999) + ".ann"), encode_announcement(ann(mism, current_pid(), 40003, "mismatch")));
    write_file(dir / "notes.ann", encode_announcement(ann(0x777, current_pid(), 40004)));
    write_file(dir / (hex16(0x555) + ".ann"), std::vector<uint8_t>{1, 2, 3});
    DiscoveryOptions o;
    o.multicast = false;
    o.registry_dir = tmp_dir.str();
    Discovery d(o);
    d.scan_registry_now();
    auto list = d.producers();
    REQUIRE(list.size() == 1);
    CHECK(list[0].ann.process_name == "me");
    CHECK(list[0].via_registry);
    CHECK(list[0].local);
    CHECK(list[0].address == "127.0.0.1");
    CHECK_FALSE(fs::exists(dir / (hex16(dead) + ".ann")));  // pruned
    CHECK(fs::exists(dir / (hex16(0x999) + ".ann")));       // mismatched name: ignored, kept
    CHECK(fs::exists(dir / "notes.ann"));
    CHECK(fs::exists(dir / (hex16(0x555) + ".ann")));
    // Producer exits: its file disappears and so does the entry (with the background thread running).
    REQUIRE(d.start());
    fs::remove(dir / (hex16(alive) + ".ann"));
    d.scan_registry_now();
    CHECK(d.producers().empty());
    d.stop();
    fs::remove_all(dir);
}

TEST_CASE("discovery: registry files with non-ASCII names are ignored without throwing") {
    const svkt::test::TempPath tmp_dir("test_registry_u8");
    const fs::path& dir = tmp_dir.path();
    fs::create_directories(dir);
    const uint64_t alive = 0x00000000000B0B0Bull;
    write_file(dir / (hex16(alive) + ".ann"), encode_announcement(ann(alive, current_pid(), 40011, "me")));
    // CJK + Cyrillic: not representable in any single ANSI code page (path::string() throws on Windows).
    write_file(dir / fs::path(u8"中文Ж.ann"), encode_announcement(ann(0x42, current_pid(), 40012)));
    write_file(dir / fs::path(u8"中文Ж中文Ж中文Ж中文Ж中文Ж中.ann"),
               encode_announcement(ann(0x43, current_pid(), 40013)));
    DiscoveryOptions o;
    o.multicast = false;
    o.registry_dir = tmp_dir.str();
    Discovery d(o);
    CHECK_NOTHROW(d.scan_registry_now());
    auto list = d.producers();
    REQUIRE(list.size() == 1);
    CHECK(list[0].ann.instance_id == alive);
    // The background thread survives the same directory.
    REQUIRE(d.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    d.stop();
    CHECK(d.producers().size() == 1);
    fs::remove_all(dir);
}

TEST_CASE("discovery: an announcement flood is bounded") {
    DiscoveryOptions o;
    o.multicast = false;
    o.registry = false;
    Discovery d(o);
    for (uint64_t i = 1; i <= Discovery::kMaxProducers + 500; ++i)
        d.ingest_datagram(encode_announcement(ann(i, 1, 5000)), "10.1.2.3");
    CHECK(d.producers().size() == Discovery::kMaxProducers);
    CHECK(d.flood_dropped() == 500);
    // Known instances keep being refreshed.
    d.ingest_datagram(encode_announcement(ann(7, 1, 5007)), "10.1.2.3");
    bool found = false;
    for (const ProducerInfo& p : d.producers())
        if (p.ann.instance_id == 7) found = p.ann.tcp_port == 5007;
    CHECK(found);
}

TEST_CASE("platform helpers") {
    uint64_t a = monotonic_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    uint64_t b = monotonic_ns();
    CHECK(b > a);
    CHECK(realtime_ns() > 1600000000000000000ull);
    CHECK(process_alive(current_pid()));
    CHECK_FALSE(process_alive(0));
    CHECK_FALSE(temp_directory().empty());
    MESSAGE("clock domain: " << local_clock_domain_id());
}
