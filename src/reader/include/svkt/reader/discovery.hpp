// SVKT reader: producer discovery (PROTOCOL 7) - multicast announcements + the local registry directory.
//
// A background thread listens for multicast announcements and rescans the registry directory periodically.
// Entries are deduplicated by instance_id; a producer seen on loopback (registry, 127.x source) is reported with a
// loopback address, any other with the source address of its announcements.
// Registry files of dead processes are hidden, and deleted once they are a minute old and (POSIX) owned by this
// process's effective user (only files named <16 hex digits>.ann are ever touched).
#pragma once

#include <svkt/protocol.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace svkt::reader {

struct Announcement {
    uint16_t protocol_version = 0;
    uint16_t tcp_port = 0;
    uint32_t pid = 0;
    uint64_t instance_id = 0;
    bool busy = false;
    std::string process_name, host_name, clock_domain_id;
};

// Parses announcement bytes ("SVKTANN1" ...). Returns false if malformed. Trailing bytes are ignored.
bool parse_announcement(std::span<const uint8_t> bytes, Announcement& out);
// Encodes an announcement (used by tests and tools that simulate producers).
std::vector<uint8_t> encode_announcement(const Announcement& a);

struct ProducerInfo {
    Announcement ann;
    std::string address;  // IPv4 address to connect to (127.0.0.1 once seen on loopback, else the datagrams' source)
    bool local = false;   // same machine (registry, loopback source or matching clock domain)
    bool via_multicast = false;
    bool via_registry = false;
    uint64_t last_seen_ns = 0;  // consumer monotonic
    std::string endpoint() const { return address + ":" + std::to_string(ann.tcp_port); }
};

struct DiscoveryOptions {
    bool multicast = true;
    std::string group = proto::kDiscoveryGroup;
    uint16_t port = proto::kDiscoveryPort;
    // Address to bind the UDP listener to. PROTOCOL: 0.0.0.0. Tests use 127.0.0.1.
    std::string bind_address = "0.0.0.0";
    // Join the group only on the loopback interface (tests).
    bool loopback_only = false;
    bool registry = true;
    std::string registry_dir;  // empty = <temp>/svkt-registry
    // Delete registry files of processes that no longer exist (pids as this process sees them: only this user's
    // files, at least 60 s old; others are only left out).
    bool prune_dead = true;
    int scan_interval_ms = 1000;
    int expire_ms = 5000;  // forget producers not seen for this long
};

class Discovery {
public:
    // At most this many producers are tracked (announcements of further unknown instances are ignored until
    // entries expire); protects against announcement floods.
    static constexpr size_t kMaxProducers = 1024;

    explicit Discovery(DiscoveryOptions opt = {});
    ~Discovery();
    Discovery(const Discovery&) = delete;
    Discovery& operator=(const Discovery&) = delete;

    // Starts the background thread. Returns false if the multicast socket could not be set up (the registry
    // scanner still runs; see multicast_error()).
    bool start();
    void stop();

    // Snapshot of currently known producers, sorted by process name then pid.
    std::vector<ProducerInfo> producers() const;
    // Synchronous registry scan (also usable without start()).
    void scan_registry_now();
    std::string multicast_error() const;
    // Announcements ignored because kMaxProducers entries were already tracked.
    uint64_t flood_dropped() const {
        std::lock_guard lk(mu_);
        return flood_dropped_;
    }
    const DiscoveryOptions& options() const { return opt_; }
    std::string registry_dir() const;

    // Feeds one received datagram (exposed for tests).
    void ingest_datagram(std::span<const uint8_t> bytes, const std::string& source_address);

private:
    void run();
    void run_loop();
    void rebuild_index();
    bool open_multicast();
    void upsert(const Announcement& a, const std::string& address, bool via_multicast, bool via_registry);
    void expire();

    DiscoveryOptions opt_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    std::vector<ProducerInfo> list_;
    std::unordered_map<uint64_t, size_t> index_;  // instance_id -> list_ position
    uint64_t flood_dropped_ = 0;
    std::string mc_error_;
    std::vector<std::string> local_addrs_;  // this machine's IPv4 addresses (refreshed periodically)
    uint64_t sock_ = ~0ull;
};

}  // namespace svkt::reader
