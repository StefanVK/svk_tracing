// Producer side of discovery (PROTOCOL 7): multicast announcements every second and the local
// registry file <temp>/svkt-registry/<instance_id as 16 hex digits>.ann. Used only by the server
// thread.
#pragma once

#include "net.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace svkt::detail {

struct AnnounceInfo {
    uint16_t tcp_port = 0;
    uint32_t pid = 0;
    uint64_t instance_id = 0;
    bool busy = false;
    std::string process_name, host_name, clock_domain;
};

// PROTOCOL 7.1 announcement bytes (also the registry file content).
std::vector<uint8_t> build_announcement(const AnnounceInfo& a);

// <temp>/svkt-registry (Windows %TEMP%, Linux /tmp) unless overridden (tests).
std::string registry_directory();
std::string registry_file_path(uint64_t instance_id);

// Test overrides (call before init()): registry directory ("" = default) and whether multicast
// announcements are restricted to the loopback interface.
void set_discovery_overrides(const std::string& registry_dir, bool multicast_loopback_only);

class Discovery {
public:
    // Writes the registry file and opens the multicast socket (if multicast is true).
    void start(const AnnounceInfo& info, bool multicast);
    // Rewrites the registry file when the busy state changed.
    void set_busy(bool busy);
    // Sends the announcement on every interface if at least 1 s passed since the last one.
    void tick(uint64_t mono_ns);
    // Deletes the registry file (unless another instance rewrote it meanwhile) and closes the socket.
    void stop();
    bool running() const { return running_; }
    const std::string& registry_path() const { return path_; }

private:
    void write_registry();
    void announce();

    bool running_ = false;
    bool multicast_ = false;
    AnnounceInfo info_;
    std::string path_;
    std::vector<uint8_t> written_;  // content of the registry file as last written by this instance
    net::Socket udp_;
    std::vector<uint32_t> ifaces_;
    uint64_t next_announce_ns_ = 0;
    uint64_t next_iface_refresh_ns_ = 0;
};

}  // namespace svkt::detail
