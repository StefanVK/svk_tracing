#include "discovery.hpp"

#include "clock.hpp"
#include "fsutil.hpp"

#include <svkt/protocol.hpp>

#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <system_error>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace svkt::detail {

namespace fs = std::filesystem;

namespace {
constexpr uint64_t kRegistryRetryNs = 250000000ull;  // a failed registry file write is retried after 250 ms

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

// Creates `p` (which must not exist) and writes `b`. On POSIX the registry directory is shared by all users
// (sticky, world-writable): the file is created with O_EXCL | O_NOFOLLOW, so a name planted by another user
// (e.g. a symlink to one of our files) is never written through.
bool write_new_file(const fs::path& p, const std::vector<uint8_t>& b) {
#if defined(_WIN32)
    FILE* f = nullptr;
    // 'N': not inheritable (a child process started meanwhile would keep the file open: the rename fails)
    if (_wfopen_s(&f, p.wstring().c_str(), L"wbN") != 0 || !f) return false;
    const bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
    const bool closed = std::fclose(f) == 0;
    return ok && closed;
#else
    ::unlink(p.c_str());  // a stale temporary file of ours (a planted one can only be removed by its owner)
    const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < b.size()) {
        const ssize_t r = ::write(fd, b.data() + off, b.size() - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        off += static_cast<size_t>(r);
    }
    const bool closed = ::close(fd) == 0;
    return off == b.size() && closed;
#endif
}

// The registry directory must be a real directory (not a symlink planted in /tmp by another user).
bool registry_dir_ok(const fs::path& dir) {
#if defined(_WIN32)
    std::error_code ec;
    return fs::is_directory(dir, ec);
#else
    struct stat st;
    return ::lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

// Small files only (announcements are < 1 KiB).
bool read_small_file(const fs::path& p, std::vector<uint8_t>& out) {
    out.clear();
    FILE* f = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&f, p.wstring().c_str(), L"rbN") != 0) f = nullptr;
#else
    f = std::fopen(p.c_str(), "rbe");
#endif
    if (!f) return false;
    uint8_t buf[4096];
    const size_t n = std::fread(buf, 1, sizeof buf, f);
    std::fclose(f);
    out.assign(buf, buf + n);
    return true;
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

uint32_t announce_interface_for_bind(const std::string& bind_address) noexcept {
    if (bind_address.empty()) return 0x7F000001u;  // (refused by listen_tcp; never the network)
    uint32_t ip = 0;
    if (bind_address == "0.0.0.0" || !net::parse_ipv4(bind_address, ip) || ip == 0) return 0;
    return net::is_loopback(ip) ? 0x7F000001u : ip;
}

bool registry_for_bind(const std::string& bind_address) noexcept {
    if (bind_address.empty() || bind_address == "0.0.0.0") return true;
    uint32_t ip = 0;
    if (!net::parse_ipv4(bind_address, ip)) return true;  // (refused by listen_tcp)
    return ip == 0 || ip == 0x7F000001u;
}

bool multicast_for_bind(const std::string& bind_address) noexcept {
    uint32_t ip = 0;
    if (bind_address.empty() || !net::parse_ipv4(bind_address, ip)) return true;  // (refused by listen_tcp)
    return !net::is_loopback(ip) || ip == 0x7F000001u;
}

void Discovery::start(const AnnounceInfo& info, bool multicast, uint32_t only_iface, bool registry) {
    stop();
    info_ = info;
    only_iface_ = only_iface;
    ifaces_.clear();
    running_ = true;
    path_ = registry ? registry_file_path(info.instance_id) : std::string();
    registry_retry_ns_ = !registry || write_registry() ? 0 : clk::monotonic_ns() + kRegistryRetryNs;
    multicast_ = multicast && net::open_multicast_sender(udp_);
    next_announce_ns_ = 0;
    next_iface_refresh_ns_ = 0;
}

void Discovery::set_busy(bool busy) {
    if (!running_) return;
    if (busy != info_.busy) {
        info_.busy = busy;
        registry_retry_ns_ = 0;
        next_announce_ns_ = 0;  // announce the new state right away
    } else if (registry_retry_ns_ == 0 || clk::monotonic_ns() < registry_retry_ns_) {
        return;
    }
    if (path_.empty()) return;  // no registry file (see registry_for_bind)
    // A failed write is retried (every kRegistryRetryNs): on Windows the rename fails while a consumer
    // has the file open for reading, and the file would otherwise keep the old busy state for good.
    registry_retry_ns_ = write_registry() ? 0 : clk::monotonic_ns() + kRegistryRetryNs;
}

bool Discovery::write_registry() {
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
        if (!registry_dir_ok(dir)) return false;
        fs::path tmp = final_path;
        tmp += ".tmp";
        if (!write_new_file(tmp, bytes)) {
            fs::remove(tmp, ec);
            return false;
        }
        fs::rename(tmp, final_path, ec);  // replaces a planted final name itself, never its target
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        written_ = bytes;
        return true;
    } catch (...) {
        return false;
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
        if (only_iface_ != 0) {
            // The server listens on one interface only (Config::bind_address): announce there only, never
            // on the default route (a non-loopback address that is not up makes the send fail: no announcement).
            ifaces_.assign(1, only_iface_);
        } else if (loopback_only) {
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
    try {
        // A newer server instance (started while this one was still exiting) may have rewritten the file.
        std::vector<uint8_t> cur;
        const fs::path p = fsu::from_utf8(path_);
        if (!path_.empty() && read_small_file(p, cur) && cur == written_) {
            std::error_code ec;
            fs::remove(p, ec);
        }
    } catch (...) {
    }
    written_.clear();
}

}  // namespace svkt::detail
