// svkt CLI: producer-supplied text (announcements in the registry directory, names and strings in a file) reaches the
// terminal without control bytes (DESIGN section 3).
#include "builder.hpp"
#include "temp_path.hpp"

#include <doctest/doctest.h>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/platform.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef SVKT_CLI_PATH
namespace {

using svkt::test::Builder;
namespace P = svkt::proto;

// Runs the CLI with `args` (UTF-8), stdout+stderr to `out_file`; returns the exit code.
int run_cli(const std::string& args, const svkt::test::TempPath& out_file) {
    std::string cmd = std::string("\"") + SVKT_CLI_PATH + "\" " + args + " > \"" + out_file.str() + "\" 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips one outer pair of quotes
#endif
    return svkt::test::run_utf8(cmd);
}

// No C0 control byte other than the line ends of the output itself, no DEL, no UTF-8 encoded C1 control.
bool terminal_safe(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == '\n' || c == '\r') continue;
        if (c < 0x20 || c == 0x7f) return false;
        if (c == 0xc2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) >= 0x80 &&
            static_cast<unsigned char>(s[i + 1]) <= 0x9f)
            return false;
    }
    return true;
}

constexpr uint16_t kWarn = P::severity_to_flags(P::Severity::Warning);

}  // namespace

TEST_CASE("cli: discover prints announcement names without control bytes") {
    namespace fs = std::filesystem;
    const svkt::test::TempPath tmp_dir("test_cli_ctl_registry"), tmp_log("test_cli_ctl_registry.log");
    fs::create_directories(tmp_dir.path());
    svkt::reader::Announcement a;
    a.protocol_version = 1;
    a.tcp_port = 45680;
    a.pid = svkt::reader::current_pid();
    a.instance_id = 0xC0FFF0;
    a.process_name = "ev\x1b]0;owned\x07il\x7f";  // OSC "set window title", BEL, DEL
    a.host_name =
        "ho\x1b[2J\xc2\x9b"
        "31mst\t\xc3\xa4";  // "clear screen", C1 CSI, tab; a real UTF-8 letter stays
    {
        const auto bytes = svkt::reader::encode_announcement(a);
        std::ofstream f(tmp_dir.path() / "0000000000c0fff0.ann", std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    const int rc = run_cli("discover --seconds 1 --no-multicast --registry-dir \"" + tmp_dir.str() + "\"", tmp_log);
    const std::string text = svkt::test::read_file(tmp_log.path());
    INFO(text);
    CHECK(rc == 0);
    CHECK(terminal_safe(text));
    CHECK(text.find("ev?]0;owned?il?") != std::string::npos);
    CHECK(text.find("ho?[2J?31mst \xc3\xa4") != std::string::npos);
    CHECK(text.find("127.0.0.1:45680") != std::string::npos);
}

TEST_CASE("cli: info prints names and strings of a file without control bytes") {
    Builder b;
    b.hello(7, 1.0, "dom\x1b[1m", 4321, "proc\x1b[31m\nname");
    b.system_info({{"cpu\x1b", "fast\r\x1b[Kcpu"}});
    b.clock(1000, 1000, 1700000000000000000ull);
    b.str(1, "zo\x1b[5mne");
    b.loc(1, 1);
    b.track(100, P::TrackKind::Thread, "thr\x1b[0m\x07", 1);
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 10000, 20000, {}, {}, kWarn);
    b.message(15000, "msg\x1b[2J\nline2", 0, 1, kWarn);
    b.end_events();
    const std::vector<uint8_t> image = b.file_image();
    const svkt::test::TempPath tmp_file("test_cli_ctl.svkt"), tmp_log("test_cli_ctl.log");
    {
        std::ofstream f(tmp_file.path(), std::ios::binary);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    const int rc = run_cli("info \"" + tmp_file.str() + "\" --tracks --severity warning", tmp_log);
    const std::string text = svkt::test::read_file(tmp_log.path());
    INFO(text);
    CHECK(rc == 0);
    CHECK(terminal_safe(text));
    CHECK(text.find("proc?[31m name") != std::string::npos);  // process name (stream line)
    CHECK(text.find("dom?[1m") != std::string::npos);         // clock domain
    CHECK(text.find("cpu?: fast ?[Kcpu") != std::string::npos);
    CHECK(text.find("thr?[0m?") != std::string::npos);  // track listing and severity listing
    CHECK(text.find("zo?[5mne") != std::string::npos);
    CHECK(text.find("msg?[2J line2") != std::string::npos);
}
#endif
