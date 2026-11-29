// Bind address of the streaming server (PROTOCOL 3, 7.2): an empty address is refused, and a server
// bound to an address other than 0.0.0.0 / 127.0.0.1 writes no registry file (local consumers connect
// to 127.0.0.1:port for one, where such a server does not listen). Own process: init() runs once with
// bind_address 127.0.0.2, which stands for "one interface's address" without touching the network
// (no firewall prompt, works without a configured interface).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "discovery.hpp"
#include "net.hpp"
#include "server.hpp"
#include "test_common.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

using namespace svkt_test;
namespace fs = std::filesystem;
namespace sd = svkt::detail;

TEST_CASE("an empty bind address is refused, not taken as every interface") {
    sd::net::Socket s;
    uint16_t port = 0;
    std::string err;
    CHECK_FALSE(sd::net::listen_tcp("", 0, 1, s, &port, &err));
    CHECK_FALSE(s.valid());
    CHECK_FALSE(err.empty());
    // control: a real address still binds
    err.clear();
    CHECK(sd::net::listen_tcp("127.0.0.1", 0, 1, s, &port, &err));
    CHECK(s.valid());
    CHECK(port != 0);
    // never announced on the network either
    CHECK(sd::announce_interface_for_bind("") == 0x7F000001u);
}

TEST_CASE("registry file only for a server that local consumers reach at 127.0.0.1") {
    CHECK(sd::registry_for_bind("0.0.0.0"));
    CHECK(sd::registry_for_bind("127.0.0.1"));
    CHECK_FALSE(sd::registry_for_bind("127.0.0.2"));
    CHECK_FALSE(sd::registry_for_bind("192.0.2.17"));

    const std::string dir = temp_path("bind");
    const std::string reg = (fs::path(dir) / "registry").string();
    std::error_code ec;
    fs::remove_all(reg, ec);
    fs::create_directories(dir);
    sd::set_discovery_overrides(reg, true);
    svkt::Config c = test_config();
    c.process_name = "svkt_bind_test";
    c.enable_server = true;
    c.enable_discovery = true;
    c.bind_address = "127.0.0.2";
    c.port = 0;
    REQUIRE(svkt::init(c));
    const uint16_t port = svkt::stats().port;
    REQUIRE(port != 0);
    // The server listens there ...
    sd::net::Socket s;
    CHECK(sd::net::connect_tcp("127.0.0.2", port, s, 3000));
    s.close();
    // ... and announces nothing that points consumers at 127.0.0.1:port.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // several server passes (each would retry a write)
    CHECK(sd::server_details().registry_path.empty());
    CHECK_FALSE(fs::exists(sd::registry_file_path(svkt::instance_id())));
    size_t files = 0;
    for (fs::directory_iterator it(reg, ec), end; !ec && it != end; it.increment(ec)) ++files;
    CHECK(files == 0);
    svkt::shutdown();
    fs::remove_all(dir, ec);
}
