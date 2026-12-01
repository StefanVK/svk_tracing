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

// The interface multicast announcements are restricted to for a server bound to bind_address
// (Config::bind_address, already validated): 0 = every up interface (0.0.0.0), 127.0.0.1 for any
// loopback address (and for "", which listen_tcp refuses), else that address (the interface the
// server listens on). Host byte order.
uint32_t announce_interface_for_bind(const std::string& bind_address) noexcept;
// Whether a server bound to bind_address gets a registry file (PROTOCOL 7.2): consumers connect to
// 127.0.0.1:port for it, so only for 0.0.0.0 and 127.0.0.1 itself. A server bound to one interface's
// address does not listen there and is found by multicast only; one bound to another loopback address is not
// discovered at all (multicast_for_bind).
bool registry_for_bind(const std::string& bind_address) noexcept;
// Whether a server bound to bind_address may announce itself by multicast (PROTOCOL 7.1): not for a
// loopback address other than 127.0.0.1, whose announcement goes out on loopback, where consumers
// connect to 127.0.0.1:port for it and are refused. Such a server is not discovered (PROTOCOL 7.2).
bool multicast_for_bind(const std::string& bind_address) noexcept;

class Discovery {
public:
    // Writes the registry file (if registry is true) and opens the multicast socket (if multicast is
    // true). only_iface (host byte order, see announce_interface_for_bind): announce on that interface
    // only; 0 = on every up interface.
    void start(const AnnounceInfo& info, bool multicast, uint32_t only_iface = 0, bool registry = true);
    // Rewrites the registry file when the busy state changed, or when an earlier write failed (called
    // on every server loop iteration: retries are rate-limited).
    void set_busy(bool busy);
    // Sends the announcement on every interface (or the one of start()) if at least 1 s passed since
    // the last one.
    void tick(uint64_t mono_ns);
    // Deletes the registry file (unless another instance rewrote it meanwhile) and closes the socket.
    void stop();
    bool running() const { return running_; }
    // Whether announcements are also sent by multicast (asked for in start() and the socket opened).
    bool multicast() const { return multicast_; }
    const std::string& registry_path() const { return path_; }  // "" without a registry file
    // Interfaces the last announcement went out on (empty: default route). For tests.
    const std::vector<uint32_t>& interfaces() const { return ifaces_; }

private:
    bool write_registry();
    void announce();

    bool running_ = false;
    bool multicast_ = false;
    uint32_t only_iface_ = 0;
    AnnounceInfo info_;
    std::string path_;
    std::vector<uint8_t> written_;  // content of the registry file as last written by this instance
    net::Socket udp_;
    std::vector<uint32_t> ifaces_;
    uint64_t next_announce_ns_ = 0;
    uint64_t next_iface_refresh_ns_ = 0;
    uint64_t registry_retry_ns_ = 0;  // != 0: the last registry write failed, retry from then on
};

}  // namespace svkt::detail
