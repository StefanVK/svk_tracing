#include "discovery.hpp"

#include "clock.hpp"
#include "fsutil.hpp"

#include <svkt/protocol.hpp>

#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <system_error>

namespace svkt::detail {

namespace fs = std::filesystem;

namespace {
std::mutex g_override_mu;
std::string g_registry_override;
bool g_loopback_only = false;

fs::path temp_root() {
#if defined(_WIN32)
    std::error_code ec;
    fs::path p = fs::temp_directory_path(ec);
    if (ec) p = fs::path("C:\\Windows\\Temp");
    return p;
#else
    return fs::path("/tmp");  // PROTOCOL 7.2: fixed, so every consumer finds it regardless of TMPDIR
#endif
}
}  // namespace

void set_discovery_overrides(const std::string& registry_dir, bool multicast_loopback_only) {
    std::lock_guard<std::mutex> lk(g_override_mu);
    g_registry_override = registry_dir;
    g_loopback_only = multicast_loopback_only;
}

std::string registry_directory() {
    {
        std::lock_guard<std::mutex> lk(g_override_mu);
        if (!g_registry_override.empty()) return g_registry_override;
    }
    return fsu::to_utf8(temp_root() / "svkt-registry");
}

std::string registry_file_path(uint64_t instance_id) {
    char name[32];
    std::snprintf(name, sizeof name, "%016" PRIx64 ".ann", instance_id);
    return fsu::to_utf8(fsu::from_utf8(registry_directory()) / name);
}

std::vector<uint8_t> build_announcement(const AnnounceInfo& a) {
    std::vector<uint8_t> out;
    proto::Writer w(out);
    w.bytes(proto::kAnnounceMagic, 8);
    w.u16(proto::kVersion);
    w.u16(a.tcp_port);
    w.u32(a.pid);
    w.u64(a.instance_id);
    w.u8(a.busy ? 1 : 0);
    // announcements must fit in one UDP datagram: keep the strings short
    w.str(a.process_name, 256);
    w.str(a.host_name, 256);
    w.str(a.clock_domain, 256);
    return out;
}

void Discovery::start(const AnnounceInfo& info, bool multicast) {
    stop();
    info_ = info;
    running_ = true;
    path_ = registry_file_path(info.instance_id);
    write_registry();
    multicast_ = multicast && net::open_multicast_sender(udp_);
    next_announce_ns_ = 0;
    next_iface_refresh_ns_ = 0;
}

void Discovery::set_busy(bool busy) {
    if (!running_ || busy == info_.busy) return;
    info_.busy = busy;
    write_registry();
    next_announce_ns_ = 0;  // announce the new state right away
}

void Discovery::write_registry() {
    // Written to a temporary name and renamed, so scanners never read a partial file.
    try {
        const std::vector<uint8_t> bytes = build_announcement(info_);
        const fs::path final_path = fsu::from_utf8(path_);
        std::error_code ec;
        const fs::path dir = final_path.parent_path();
        if (!fs::exists(dir, ec) && fs::create_directories(dir, ec)) {
#if !defined(_WIN32)
            // shared by all users' producers (like /tmp): world-writable with the sticky bit, so
            // everybody can add (and only remove) their own announcement
            fs::permissions(dir, fs::perms::all | fs::perms::sticky_bit, ec);
#endif
        }
        fs::path tmp = final_path;
        tmp += ".tmp";
        FILE* f = nullptr;
#if defined(_WIN32)
        if (_wfopen_s(&f, tmp.wstring().c_str(), L"wb") != 0) f = nullptr;
#else
        f = std::fopen(tmp.c_str(), "wb");
#endif
        if (!f) return;
        const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        const bool closed = std::fclose(f) == 0;
        if (!ok || !closed) {
            fs::remove(tmp, ec);
            return;
        }
        fs::rename(tmp, final_path, ec);
        if (ec) fs::remove(tmp, ec);
    } catch (...) {
    }
}

void Discovery::announce() {
    const std::vector<uint8_t> bytes = build_announcement(info_);
    uint32_t group = 0;
    net::parse_ipv4(proto::kDiscoveryGroup, group);
    if (ifaces_.empty()) {
        net::send_to(udp_.get(), bytes.data(), bytes.size(), group, proto::kDiscoveryPort);  // default route
        return;
    }
    for (uint32_t ip : ifaces_) {
        if (!net::set_multicast_interface(udp_.get(), ip)) continue;
        net::send_to(udp_.get(), bytes.data(), bytes.size(), group, proto::kDiscoveryPort);
    }
}

void Discovery::tick(uint64_t mono_ns) {
    if (!running_ || !multicast_) return;
    if (mono_ns < next_announce_ns_) return;
    next_announce_ns_ = mono_ns + 1000000000ull;
    if (mono_ns >= next_iface_refresh_ns_) {
        bool loopback_only;
        {
            std::lock_guard<std::mutex> lk(g_override_mu);
            loopback_only = g_loopback_only;
        }
        if (loopback_only) {
            ifaces_.assign(1, 0x7F000001u);
        } else {
            try {
                ifaces_ = net::multicast_interfaces();
            } catch (...) {
                ifaces_.clear();
            }
        }
        next_iface_refresh_ns_ = mono_ns + 30000000000ull;  // interfaces come and go: refresh every 30 s
    }
    announce();
}

void Discovery::stop() {
    if (!running_) return;
    running_ = false;
    udp_.close();
    std::error_code ec;
    if (!path_.empty()) fs::remove(fsu::from_utf8(path_), ec);
}

}  // namespace svkt::detail
