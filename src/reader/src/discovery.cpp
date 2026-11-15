#include <svkt/reader/discovery.hpp>
#include <svkt/reader/platform.hpp>

#include "net.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <set>
#include <system_error>

#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace svkt::reader {

namespace fs = std::filesystem;

namespace {
fs::path utf8_path(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

// IPv4 addresses of all up, multicast-capable interfaces (best effort).
std::vector<in_addr> interface_addresses() {
    std::vector<in_addr> out;
#ifdef _WIN32
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf(size);
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG r = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    if (r == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        r = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (r != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET)
                out.push_back(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr);
        }
    }
#else
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) != 0) return out;
    for (ifaddrs* i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP)) continue;
        out.push_back(reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr);
    }
    freeifaddrs(ifs);
#endif
    return out;
}

std::string addr_to_string(const in_addr& a) {
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return buf;
}

// The file name of a registry entry as ASCII, or "" if it contains anything else. Never throws: path::string() on
// Windows converts to the ANSI code page and throws for names it cannot represent (any process may create files in
// the registry directory).
std::string ascii_filename(const fs::path& p) {
    const fs::path fname = p.filename();
    const auto& native = fname.native();
    std::string out;
    out.reserve(native.size());
    for (auto c : native) {
        if (static_cast<uint32_t>(c) == 0 || static_cast<uint32_t>(c) > 0x7F) return {};
        out.push_back(static_cast<char>(c));
    }
    return out;
}

bool is_hex16_ann(const std::string& name) {
    if (name.size() != 20 || name.compare(16, 4, ".ann") != 0) return false;
    for (size_t i = 0; i < 16; ++i) {
        char c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
}  // namespace

bool parse_announcement(std::span<const uint8_t> bytes, Announcement& out) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), proto::kAnnounceMagic, 8) != 0) return false;
    proto::Reader r(bytes.data() + 8, bytes.size() - 8);
    Announcement a;
    a.protocol_version = r.u16();
    a.tcp_port = r.u16();
    a.pid = r.u32();
    a.instance_id = r.u64();
    a.busy = r.u8() != 0;
    a.process_name = std::string(r.str());
    a.host_name = std::string(r.str());
    a.clock_domain_id = std::string(r.str());
    if (!r.ok() || a.tcp_port == 0 || a.instance_id == 0) return false;
    out = std::move(a);
    return true;
}

std::vector<uint8_t> encode_announcement(const Announcement& a) {
    std::vector<uint8_t> v;
    proto::Writer w(v);
    w.bytes(proto::kAnnounceMagic, 8);
    w.u16(a.protocol_version);
    w.u16(a.tcp_port);
    w.u32(a.pid);
    w.u64(a.instance_id);
    w.u8(a.busy ? 1 : 0);
    w.str(a.process_name, 255);
    w.str(a.host_name, 255);
    w.str(a.clock_domain_id, 255);
    return v;
}

Discovery::Discovery(DiscoveryOptions opt) : opt_(std::move(opt)) { sock_ = static_cast<uint64_t>(net::kInvalid); }

Discovery::~Discovery() { stop(); }

std::string Discovery::registry_dir() const {
    return opt_.registry_dir.empty() ? temp_directory() + "/svkt-registry" : opt_.registry_dir;
}

std::string Discovery::multicast_error() const {
    std::lock_guard lk(mu_);
    return mc_error_;
}

bool Discovery::open_multicast() {
    net_init();
    auto fail = [&](const std::string& what) {
        std::lock_guard lk(mu_);
        mc_error_ = what + ": " + net::error_string(net::last_error());
        return false;
    };
    net::socket_t s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == net::kInvalid) return fail("socket");
    int one = 1;
    // Several consumers on one machine must be able to listen at the same time.
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&one), sizeof(one));
#endif
    in_addr bind_addr{};
    if (!net::resolve_ipv4(opt_.bind_address, bind_addr)) {
        net::close_socket(s);
        std::lock_guard lk(mu_);
        mc_error_ = "bad bind address " + opt_.bind_address;
        return false;
    }
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(opt_.port);
    sa.sin_addr = bind_addr;
    if (::bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
        bool r = fail("bind");
        net::close_socket(s);
        return r;
    }
    in_addr group{};
    if (inet_pton(AF_INET, opt_.group.c_str(), &group) != 1) {
        net::close_socket(s);
        std::lock_guard lk(mu_);
        mc_error_ = "bad multicast group " + opt_.group;
        return false;
    }
    std::vector<in_addr> ifs;
    if (opt_.loopback_only) {
        in_addr lo{};
        inet_pton(AF_INET, "127.0.0.1", &lo);
        ifs.push_back(lo);
    } else {
        ifs = interface_addresses();
    }
    int joined = 0;
    for (const in_addr& ifa : ifs) {
        ip_mreq mr{};
        mr.imr_multiaddr = group;
        mr.imr_interface = ifa;
        if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mr), sizeof(mr)) == 0) ++joined;
    }
    if (joined == 0 && !opt_.loopback_only) {
        ip_mreq mr{};
        mr.imr_multiaddr = group;
        mr.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mr), sizeof(mr)) == 0) ++joined;
    }
    if (joined == 0) {
        bool r = fail("IP_ADD_MEMBERSHIP");
        net::close_socket(s);
        return r;
    }
    net::set_nonblocking(s, true);
    sock_ = static_cast<uint64_t>(s);
    return true;
}

bool Discovery::start() {
    if (thread_.joinable()) return false;
    stop_.store(false);
    bool ok = true;
    if (opt_.multicast) ok = open_multicast();
    thread_ = std::thread([this] { run(); });
    return ok;
}

void Discovery::stop() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    net::socket_t s = static_cast<net::socket_t>(sock_);
    if (s != net::kInvalid) net::close_socket(s);
    sock_ = static_cast<uint64_t>(net::kInvalid);
}

void Discovery::upsert(const Announcement& a, const std::string& address, bool via_mc, bool via_reg) {
    // caller holds mu_
    uint64_t now = monotonic_ns();
    bool is_local =
        address.rfind("127.", 0) == 0 || (!a.clock_domain_id.empty() && a.clock_domain_id == local_clock_domain_id());
    if (!is_local) {
        for (const std::string& ia : local_addrs_)
            if (ia == address) is_local = true;
    }
    auto found = index_.find(a.instance_id);
    if (found != index_.end() && found->second < list_.size() &&
        list_[found->second].ann.instance_id == a.instance_id) {
        ProducerInfo& p = list_[found->second];
        p.ann = a;
        if (is_local) {
            p.local = true;
            p.address = "127.0.0.1";  // prefer loopback for local producers
        } else if (!p.local) {
            p.address = address;
        }
        p.via_multicast |= via_mc;
        p.via_registry |= via_reg;
        p.last_seen_ns = now;
        return;
    }
    // Bounded: a flood of announcements with random instance ids (anything on the LAN can send them) must not grow
    // the list without limit. Registry entries (local directory, validated by pid) get extra room.
    if (list_.size() >= (via_reg ? 4 * kMaxProducers : kMaxProducers)) {
        ++flood_dropped_;
        return;
    }
    ProducerInfo p;
    p.ann = a;
    p.local = is_local;
    p.address = is_local ? "127.0.0.1" : address;
    p.via_multicast = via_mc;
    p.via_registry = via_reg;
    p.last_seen_ns = now;
    index_[a.instance_id] = list_.size();
    list_.push_back(std::move(p));
}

void Discovery::rebuild_index() {
    // caller holds mu_
    index_.clear();
    for (size_t i = 0; i < list_.size(); ++i) index_[list_[i].ann.instance_id] = i;
}

void Discovery::ingest_datagram(std::span<const uint8_t> bytes, const std::string& source_address) {
    Announcement a;
    if (!parse_announcement(bytes, a)) return;
    std::lock_guard lk(mu_);
    upsert(a, source_address, true, false);
}

void Discovery::scan_registry_now() {
    std::error_code ec;
    fs::path dir = utf8_path(registry_dir());
    std::set<uint64_t> seen;
    std::vector<std::pair<Announcement, bool>> found;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = ascii_filename(it->path());
        if (!is_hex16_ann(name)) continue;
        std::error_code ec2;
        uintmax_t sz = it->file_size(ec2);
        if (ec2 || sz == 0 || sz > 4096) continue;
        std::vector<uint8_t> bytes(static_cast<size_t>(sz));
        std::FILE* f = nullptr;
#ifdef _WIN32
        if (_wfopen_s(&f, it->path().c_str(), L"rb") != 0) f = nullptr;
#else
        f = std::fopen(it->path().c_str(), "rb");
#endif
        if (!f) continue;
        size_t got = std::fread(bytes.data(), 1, bytes.size(), f);
        std::fclose(f);
        bytes.resize(got);
        Announcement a;
        if (!parse_announcement(bytes, a)) continue;
        // The file name must match the instance id, otherwise ignore (never delete files we do not understand).
        char expect[17];
        std::snprintf(expect, sizeof(expect), "%016llx", static_cast<unsigned long long>(a.instance_id));
        std::string lower = name.substr(0, 16);
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](char c) { return char(c >= 'A' && c <= 'F' ? c + 32 : c); });
        if (lower != expect) continue;
        if (!process_alive(a.pid)) {
            if (opt_.prune_dead) fs::remove(it->path(), ec2);
            continue;
        }
        seen.insert(a.instance_id);
        found.emplace_back(std::move(a), true);
    }
    std::lock_guard lk(mu_);
    for (auto& [a, _] : found) upsert(a, "127.0.0.1", false, true);
    // Registry-only entries whose file disappeared are gone immediately.
    list_.erase(std::remove_if(list_.begin(), list_.end(),
                               [&](const ProducerInfo& p) {
                                   if (!p.via_registry || seen.count(p.ann.instance_id)) return false;
                                   if (p.via_multicast) return false;
                                   return true;
                               }),
                list_.end());
    rebuild_index();
    for (ProducerInfo& p : list_)
        if (p.via_registry && !seen.count(p.ann.instance_id)) p.via_registry = false;
}

void Discovery::expire() {
    std::lock_guard lk(mu_);
    uint64_t now = monotonic_ns();
    uint64_t limit = uint64_t(opt_.expire_ms) * 1000000ull;
    const size_t before = list_.size();
    list_.erase(
        std::remove_if(list_.begin(), list_.end(), [&](const ProducerInfo& p) { return now - p.last_seen_ns > limit; }),
        list_.end());
    if (list_.size() != before) rebuild_index();
}

std::vector<ProducerInfo> Discovery::producers() const {
    std::lock_guard lk(mu_);
    std::vector<ProducerInfo> v = list_;
    std::sort(v.begin(), v.end(), [](const ProducerInfo& a, const ProducerInfo& b) {
        if (a.ann.process_name != b.ann.process_name) return a.ann.process_name < b.ann.process_name;
        return a.ann.pid < b.ann.pid;
    });
    return v;
}

void Discovery::run() {
    // Nothing in the discovery thread may terminate the process (an escaping exception would call std::terminate):
    // a failed iteration is logged and retried later.
    while (!stop_.load()) {
        try {
            run_loop();
            return;
        } catch (const std::exception& e) {
            std::lock_guard lk(mu_);
            mc_error_ = std::string("discovery: ") + e.what();
        } catch (...) {
            std::lock_guard lk(mu_);
            mc_error_ = "discovery: unknown error";
        }
        for (int i = 0; i < 50 && !stop_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void Discovery::run_loop() {
    uint64_t next_scan = 0;
    std::vector<uint8_t> buf(65536);
    while (!stop_.load()) {
        uint64_t now = monotonic_ns();
        if (now >= next_scan) {
            std::vector<std::string> addrs;
            for (const in_addr& ia : interface_addresses()) addrs.push_back(addr_to_string(ia));
            {
                std::lock_guard lk(mu_);
                local_addrs_ = std::move(addrs);
            }
            if (opt_.registry) scan_registry_now();
            next_scan = now + uint64_t(opt_.scan_interval_ms) * 1000000ull;
        }
        expire();
        net::socket_t s = static_cast<net::socket_t>(sock_);
        if (s == net::kInvalid) {
            // Registry only: sleep in short slices.
            for (int i = 0; i < 10 && !stop_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        net::pollfd_t pf{};
        pf.fd = s;
        pf.events = POLLIN;
        if (net::poll_fds(&pf, 1, 100) <= 0) continue;
        // Drain a bounded number of datagrams per wakeup so a flood cannot keep this loop from seeing stop_ and
        // from running the registry scan / expiry.
        for (int k = 0; k < 256 && !stop_.load(); ++k) {
            sockaddr_in from{};
            socklen_t fl = sizeof(from);
#ifdef _WIN32
            int n = ::recvfrom(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                               reinterpret_cast<sockaddr*>(&from), &fl);
#else
            ssize_t n = ::recvfrom(s, buf.data(), buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &fl);
#endif
            if (n <= 0) break;
            ingest_datagram(std::span<const uint8_t>(buf.data(), static_cast<size_t>(n)),
                            addr_to_string(from.sin_addr));
        }
    }
}

}  // namespace svkt::reader
