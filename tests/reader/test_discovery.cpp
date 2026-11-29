// Discovery: announcement parsing, registry scanning (with dead-pid pruning), dedupe by instance id, the address a
// local producer is listed with.
#include "temp_path.hpp"

#include <ostream>
#include "svkt_gtest.hpp"
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/platform.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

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

// Sets a file's modification time that far into the past.
void set_age(const fs::path& p, std::chrono::seconds age) {
    std::error_code ec;
    fs::last_write_time(p, fs::file_time_type::clock::now() - age, ec);
    SVKT_THROW_ON_FAILURE(EXPECT_FALSE(ec));
}

}  // namespace

// discovery: announcement encode/parse and malformed input
TEST(Discovery, AnnouncementEncodeParseAndMalformedInput) {
    Announcement a = ann(0x1234, 77, 47474, "camera");
    a.busy = true;
    auto bytes = encode_announcement(a);
    Announcement b;
    ASSERT_TRUE(parse_announcement(bytes, b));
    EXPECT_EQ(b.instance_id, 0x1234);
    EXPECT_EQ(b.pid, 77);
    EXPECT_EQ(b.tcp_port, 47474);
    EXPECT_TRUE(b.busy);
    EXPECT_EQ(b.process_name, "camera");
    EXPECT_EQ(b.clock_domain_id, "d");
    // trailing bytes are fine
    auto longer = bytes;
    longer.push_back(1);
    EXPECT_TRUE(parse_announcement(longer, b));
    // truncated / bad magic / zero port / zero instance
    for (size_t n = 0; n < bytes.size(); ++n) EXPECT_FALSE(parse_announcement(std::span(bytes.data(), n), b));
    auto bad = bytes;
    bad[0] = 'X';
    EXPECT_FALSE(parse_announcement(bad, b));
    EXPECT_FALSE(parse_announcement(encode_announcement(ann(0x1, 1, 0)), b));
    EXPECT_FALSE(parse_announcement(encode_announcement(ann(0x0, 1, 5)), b));
}

// discovery: datagrams dedupe by instance id and prefer loopback
TEST(Discovery, DatagramsDedupeByInstanceIdAndPreferLoopback) {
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
    ASSERT_EQ(list.size(), 2);
    const ProducerInfo* aa = list[0].ann.instance_id == 0xAA ? &list[0] : &list[1];
    EXPECT_TRUE(aa->local);
    EXPECT_EQ(aa->address, "127.0.0.1");
    EXPECT_EQ(aa->endpoint(), "127.0.0.1:5000");
    EXPECT_TRUE(aa->via_multicast);
}

// discovery: registry scan, dead pid pruning, unrelated files untouched
TEST(Discovery, RegistryScanDeadPidPruningUnrelatedFilesUntouched) {
    const svkt::test::TempPath tmp_dir("test_registry");
    const fs::path& dir = tmp_dir.path();
    fs::create_directories(dir);
    const uint64_t alive = 0x00000000000A11CEull, dead = 0x00000000000DEADull, mism = 0x123ull;
    write_file(dir / (hex16(alive) + ".ann"), encode_announcement(ann(alive, current_pid(), 40001, "me")));
    // A pid that does not exist (Windows pids are multiples of 4; this one is odd and huge).
    write_file(dir / (hex16(dead) + ".ann"), encode_announcement(ann(dead, 0x7FFFFFF1u, 40002, "gone")));
    set_age(dir / (hex16(dead) + ".ann"), std::chrono::minutes(10));  // (a fresh one is only hidden)
    write_file(dir / (hex16(0x999) + ".ann"), encode_announcement(ann(mism, current_pid(), 40003, "mismatch")));
    write_file(dir / "notes.ann", encode_announcement(ann(0x777, current_pid(), 40004)));
    write_file(dir / (hex16(0x555) + ".ann"), std::vector<uint8_t>{1, 2, 3});
    DiscoveryOptions o;
    o.multicast = false;
    o.registry_dir = tmp_dir.str();
    Discovery d(o);
    d.scan_registry_now();
    auto list = d.producers();
    ASSERT_EQ(list.size(), 1);
    EXPECT_EQ(list[0].ann.process_name, "me");
    EXPECT_TRUE(list[0].via_registry);
    EXPECT_TRUE(list[0].local);
    EXPECT_EQ(list[0].address, "127.0.0.1");
    EXPECT_FALSE(fs::exists(dir / (hex16(dead) + ".ann")));  // pruned
    EXPECT_TRUE(fs::exists(dir / (hex16(0x999) + ".ann")));  // mismatched name: ignored, kept
    EXPECT_TRUE(fs::exists(dir / "notes.ann"));
    EXPECT_TRUE(fs::exists(dir / (hex16(0x555) + ".ann")));
    // Producer exits: its file disappears and so does the entry (with the background thread running).
    ASSERT_TRUE(d.start());
    fs::remove(dir / (hex16(alive) + ".ann"));
    d.scan_registry_now();
    EXPECT_TRUE(d.producers().empty());
    d.stop();
    fs::remove_all(dir);
}

// discovery: registry files with non-ASCII names are ignored without throwing
TEST(Discovery, RegistryFilesWithNonASCIINamesAreIgnoredWithoutThrowing) {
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
    EXPECT_NO_THROW(d.scan_registry_now());
    auto list = d.producers();
    ASSERT_EQ(list.size(), 1);
    EXPECT_EQ(list[0].ann.instance_id, alive);
    // The background thread survives the same directory.
    ASSERT_TRUE(d.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    d.stop();
    EXPECT_EQ(d.producers().size(), 1);
    fs::remove_all(dir);
}

// discovery: an announcement flood is bounded
TEST(Discovery, AnAnnouncementFloodIsBounded) {
    DiscoveryOptions o;
    o.multicast = false;
    o.registry = false;
    Discovery d(o);
    for (uint64_t i = 1; i <= Discovery::kMaxProducers + 500; ++i)
        d.ingest_datagram(encode_announcement(ann(i, 1, 5000)), "10.1.2.3");
    EXPECT_EQ(d.producers().size(), Discovery::kMaxProducers);
    EXPECT_EQ(d.flood_dropped(), 500);
    // Known instances keep being refreshed.
    d.ingest_datagram(encode_announcement(ann(7, 1, 5007)), "10.1.2.3");
    bool found = false;
    for (const ProducerInfo& p : d.producers())
        if (p.ann.instance_id == 7) found = p.ann.tcp_port == 5007;
    EXPECT_TRUE(found);
}

// discovery: a local producer not seen on loopback keeps the address it announces from
TEST(Discovery, ALocalProducerNotSeenOnLoopbackKeepsTheAddressItAnnouncesFrom) {
    // This machine's clock domain from a non-loopback source: a producer in a container on a bridge network (Linux's
    // boot_id is not namespaced), or one bound to one interface's address. 127.0.0.1 need not reach it.
    DiscoveryOptions o;
    o.multicast = false;
    o.registry = false;
    Discovery d(o);
    Announcement a = ann(0xCC, 3, 5100);
    a.clock_domain_id = local_clock_domain_id();
    if (a.clock_domain_id.empty()) {
        SVKT_NOTE("no clock domain id on this machine: skipped");
        return;
    }
    d.ingest_datagram(encode_announcement(a), "172.17.0.5");
    auto list = d.producers();
    ASSERT_EQ(list.size(), 1);
    EXPECT_TRUE(list[0].local);
    EXPECT_EQ(list[0].address, "172.17.0.5");
    // A datagram from elsewhere with the same clock domain does not redirect a local entry.
    d.ingest_datagram(encode_announcement(a), "10.9.8.7");
    EXPECT_EQ(d.producers()[0].address, "172.17.0.5");
    // Seen on loopback: loopback is preferred from then on.
    d.ingest_datagram(encode_announcement(a), "127.0.0.1");
    EXPECT_EQ(d.producers()[0].address, "127.0.0.1");
    d.ingest_datagram(encode_announcement(a), "172.17.0.5");
    EXPECT_EQ(d.producers()[0].address, "127.0.0.1");
    EXPECT_TRUE(d.producers()[0].local);
}

// discovery: a registry entry switches a local producer to loopback
TEST(Discovery, ARegistryEntrySwitchesALocalProducerToLoopback) {
    const svkt::test::TempPath tmp_dir("test_registry_lo");
    fs::create_directories(tmp_dir.path());
    const uint64_t id = 0x00000000000C0C0Cull;
    write_file(tmp_dir.path() / (hex16(id) + ".ann"), encode_announcement(ann(id, current_pid(), 40021, "me")));
    DiscoveryOptions o;
    o.multicast = false;
    o.registry_dir = tmp_dir.str();
    Discovery d(o);
    d.ingest_datagram(encode_announcement(ann(id, current_pid(), 40021, "me")), "192.168.77.5");
    EXPECT_EQ(d.producers()[0].address, "192.168.77.5");
    d.scan_registry_now();
    ASSERT_EQ(d.producers().size(), 1);
    EXPECT_EQ(d.producers()[0].address, "127.0.0.1");
    EXPECT_TRUE(d.producers()[0].local);
    fs::remove_all(tmp_dir.path());
}

// discovery: a fresh registry file of a pid not seen here is hidden, not deleted
TEST(Discovery, AFreshRegistryFileOfAPidNotSeenHereIsHiddenNotDeleted) {
    // The pid is the producer's in its own PID namespace: a consumer in another one sees it as dead. Only this
    // user's files, and not before they are a minute old, are deleted.
    const svkt::test::TempPath tmp_dir("test_registry_grace");
    const fs::path& dir = tmp_dir.path();
    fs::create_directories(dir);
    const uint64_t id = 0x00000000000F2E50ull;
    const fs::path file = dir / (hex16(id) + ".ann");
    write_file(file, encode_announcement(ann(id, 0x7FFFFFF1u, 40031, "elsewhere")));
    DiscoveryOptions o;
    o.multicast = false;
    o.registry_dir = tmp_dir.str();
    Discovery d(o);
    d.scan_registry_now();
    EXPECT_TRUE(d.producers().empty());
    EXPECT_TRUE(fs::exists(file));
    set_age(file, std::chrono::seconds(30));
    d.scan_registry_now();
    EXPECT_TRUE(fs::exists(file));
    set_age(file, std::chrono::seconds(120));
    d.scan_registry_now();
    EXPECT_FALSE(fs::exists(file));
    // With pruning off nothing is deleted at any age.
    write_file(file, encode_announcement(ann(id, 0x7FFFFFF1u, 40031, "elsewhere")));
    set_age(file, std::chrono::hours(1));
    o.prune_dead = false;
    Discovery keep(o);
    keep.scan_registry_now();
    EXPECT_TRUE(keep.producers().empty());
    EXPECT_TRUE(fs::exists(file));
    fs::remove_all(dir);
}

#ifndef _WIN32
// discovery: a FIFO or a link in the registry is skipped without blocking the scan
TEST(Discovery, AFIFOOrALinkInTheRegistryIsSkippedWithoutBlockingTheScan) {
    // /tmp/svkt-registry is writable by every user: a FIFO swapped in for a file must not block the open (which
    // would hang the discovery thread and stop()), and a link is not followed.
    const svkt::test::TempPath tmp_dir("test_registry_fifo");
    const fs::path& dir = tmp_dir.path();
    fs::create_directories(dir);
    const uint64_t alive = 0x00000000000F1F0Aull;
    write_file(dir / (hex16(alive) + ".ann"), encode_announcement(ann(alive, current_pid(), 40041, "me")));
    const fs::path fifo = dir / (hex16(0xF1F0B) + ".ann");
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    const fs::path fifo_target = dir / "pipe";
    ASSERT_EQ(::mkfifo(fifo_target.c_str(), 0600), 0);
    std::error_code ec;
    fs::create_symlink(fifo_target, dir / (hex16(0xF1F0C) + ".ann"), ec);
    ASSERT_FALSE(ec);
    const uint64_t linked = 0x00000000000F1F0Dull;
    write_file(dir / "real", encode_announcement(ann(linked, current_pid(), 40042, "linked")));
    fs::create_symlink(dir / "real", dir / (hex16(linked) + ".ann"), ec);
    ASSERT_FALSE(ec);
    DiscoveryOptions o;
    o.multicast = false;
    o.registry_dir = tmp_dir.str();
    Discovery d(o);
    std::atomic<bool> done{false};
    std::thread scan([&] {
        d.scan_registry_now();
        done = true;
    });
    for (int i = 0; i < 500 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool returned = done.load();
    EXPECT_TRUE(returned);  // (a hang guard)
    if (!returned) {
        // Unblock the open so the test can end: a writer on each FIFO.
        const int w1 = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
        const int w2 = ::open(fifo_target.c_str(), O_WRONLY | O_NONBLOCK);
        scan.join();
        if (w1 >= 0) ::close(w1);
        if (w2 >= 0) ::close(w2);
    } else {
        scan.join();
    }
    const auto list = d.producers();
    ASSERT_EQ(list.size(), 1);
    EXPECT_EQ(list[0].ann.instance_id, alive);
    EXPECT_TRUE(fs::exists(fifo));  // (not ours to delete)
    ASSERT_TRUE(d.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    d.stop();
    fs::remove_all(dir);
}
#endif

TEST(Discovery, PlatformHelpers) {
    uint64_t a = monotonic_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    uint64_t b = monotonic_ns();
    EXPECT_GT(b, a);
    EXPECT_GT(realtime_ns(), 1600000000000000000ull);
    EXPECT_TRUE(process_alive(current_pid()));
    EXPECT_FALSE(process_alive(0));
    EXPECT_FALSE(temp_directory().empty());
    SVKT_NOTE("clock domain: " << local_clock_domain_id());
}
