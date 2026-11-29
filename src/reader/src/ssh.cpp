#include <svkt/reader/ssh.hpp>
#include <svkt/reader/platform.hpp>

#include "process.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <utility>

namespace svkt::reader {

namespace {

constexpr std::string_view kScheme = "ssh://";
constexpr const char* kStalledText =
    "the listing command stopped answering on that machine (a file in its registry directory may block reading)";

bool name_ok(std::string_view s) {
    if (s.empty() || s.size() > 255 || s.front() == '-') return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
               c == '-';
    });
}

// 1..65535, digits only.
bool parse_port(std::string_view s, uint16_t& out) {
    if (s.empty() || s.size() > 5) return false;
    unsigned v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + unsigned(c - '0');
    }
    if (v == 0 || v > 65535) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

// Words separated by spaces; double quotes group (and are removed).
std::vector<std::string> split_words(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false, have = false;
    for (const char c : s) {
        if (c == '"') {
            quoted = !quoted;
            have = true;
        } else if ((c == ' ' || c == '\t') && !quoted) {
            if (have) out.push_back(std::move(cur));
            cur.clear();
            have = false;
        } else {
            cur += c;
            have = true;
        }
    }
    if (have) out.push_back(std::move(cur));
    return out;
}

// One word for a POSIX shell.
std::string single_quoted(std::string_view s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += '\'';
    return out;
}

// The registry of a Linux machine, list_rounds times. Read with the shell's own commands plus `od` and `uname`, so
// nothing has to be installed there. The text is free of the characters cmd.exe gives a meaning to outside quotes
// (& | < > ^ %): a Windows machine's shell, which gets this command first while its system is unknown, then only
// fails to find "sh" and changes nothing there (with the default directory; a registry_dir may hold anything).
// At most 4097 bytes of a file are printed: the directory is writable by every user of that machine, and what is
// longer than an announcement can be (a planted huge file, a link to one) is cut there and dropped by the parser.
std::string posix_list_command(const SshOptions& opt) {
    std::string dir;
    for (const char c : opt.registry_dir.empty() ? std::string("/tmp/svkt-registry") : opt.registry_dir) {
        if (c == '\\' || c == '"' || c == '$' || c == '`') dir += '\\';  // inside double quotes
        dir += c;
    }
    const std::string rounds = std::to_string(std::max(opt.list_rounds, 1));
    const std::string script =
        "i=0; while [ $i -lt " + rounds + " ]; do echo SVKT-REGISTRY-1 $(uname -s); for f in \"" + dir +
        "\"/*.ann; do if [ -f \"$f\" ]; then echo ANN; od -An -v -tx1 -N 4097 \"$f\"; fi; done; "
        "echo PIDS; echo /proc/[0-9]*; echo SVKT-END; i=$((i+1)); if [ $i -lt " +
        rounds + " ]; then sleep " + std::to_string(std::max(opt.list_interval_s, 1)) + "; fi; done";
    return "sh -c " + single_quoted(script);
}

std::string base64(const std::vector<uint8_t>& in) {
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < in.size(); i += 3) {
        const uint32_t n = (uint32_t(in[i]) << 16) | (i + 1 < in.size() ? uint32_t(in[i + 1]) << 8 : 0) |
                           (i + 2 < in.size() ? uint32_t(in[i + 2]) : 0);
        out += kDigits[(n >> 18) & 63];
        out += kDigits[(n >> 12) & 63];
        out += i + 1 < in.size() ? kDigits[(n >> 6) & 63] : '=';
        out += i + 2 < in.size() ? kDigits[n & 63] : '=';
    }
    return out;
}

// UTF-8 to UTF-16LE bytes (what PowerShell's -EncodedCommand takes); malformed input becomes '?'.
std::vector<uint8_t> utf16le(std::string_view s) {
    std::vector<uint8_t> out;
    auto put = [&](uint32_t u) {
        out.push_back(static_cast<uint8_t>(u & 0xff));
        out.push_back(static_cast<uint8_t>(u >> 8));
    };
    for (size_t i = 0; i < s.size();) {
        const auto b = static_cast<uint8_t>(s[i]);
        const size_t len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
        uint32_t cp = len == 1 ? b : len == 2 ? b & 0x1fu : len == 3 ? b & 0x0fu : b & 0x07u;
        bool ok = len != 0 && i + len <= s.size();
        for (size_t k = 1; ok && k < len; ++k) {
            const auto c = static_cast<uint8_t>(s[i + k]);
            ok = (c & 0xc0) == 0x80;
            cp = (cp << 6) | (c & 0x3fu);
        }
        if (!ok || cp > 0x10ffff || (cp >= 0xd800 && cp < 0xe000)) {
            put('?');
            ++i;
            continue;
        }
        i += len;
        if (cp < 0x10000) {
            put(cp);
        } else {
            cp -= 0x10000;
            put(0xd800 + (cp >> 10));
            put(0xdc00 + (cp & 0x3ff));
        }
    }
    return out;
}

// The same for a Windows machine, in PowerShell. Passed as -EncodedCommand, so that it reads the same whether the
// login shell there is cmd.exe or PowerShell. A process that is gone is left out there (Get-Process), so there is
// no PIDS part.
std::string windows_list_command(const SshOptions& opt) {
    std::string dir = "(Join-Path $env:TEMP 'svkt-registry')";
    if (!opt.registry_dir.empty()) {
        // As character codes, not as a quoted string: PowerShell takes several characters for a quote.
        const std::vector<uint8_t> units = utf16le(opt.registry_dir);
        dir = "(-join [char[]](";
        for (size_t i = 0; i + 1 < units.size(); i += 2)
            dir += (i ? "," : "") + std::to_string(units[i] | (units[i + 1] << 8));
        dir += "))";
    }
    const std::string rounds = std::to_string(std::max(opt.list_rounds, 1));
    const std::string script =
        "$ErrorActionPreference='Stop';$d=" + dir + ";for($i=0;$i -lt " + rounds +
        ";$i++){[Console]::Out.WriteLine('SVKT-REGISTRY-1 Windows');"
        "foreach($f in @(Get-ChildItem -LiteralPath $d -Filter *.ann -ErrorAction SilentlyContinue)){"
        "$b=$null;try{$b=[IO.File]::ReadAllBytes($f.FullName)}catch{};"
        "if($b -and $b.Length -ge 16 -and $b.Length -le 4096){"
        "if(Get-Process -Id ([BitConverter]::ToUInt32($b,12)) -ErrorAction SilentlyContinue){"
        "[Console]::Out.WriteLine('ANN');[Console]::Out.WriteLine([BitConverter]::ToString($b))}}};"
        "[Console]::Out.WriteLine('SVKT-END');[Console]::Out.Flush();"
        "if($i -lt " +
        rounds + "-1){Start-Sleep -Seconds " + std::to_string(std::max(opt.list_interval_s, 1)) + "}}";
    return "powershell -NoProfile -NonInteractive -EncodedCommand " + base64(utf16le(script));
}

// ssh's own arguments, common to the tunnel and the listing.
std::vector<std::string> ssh_common_argv(const SshOptions& opt) {
    std::vector<std::string> a = ssh_command_words(opt);
    // -T: no terminal on the other side. BatchMode: never ask (there is no terminal to ask on). ControlPath=none:
    // a login of its own even where ~/.ssh/config shares connections (ControlMaster), because a forwarding added to
    // a shared connection would stay behind when this process ends. The alive messages end a login whose network
    // went away (45 s).
    for (const char* s : {"-T", "-o", "BatchMode=yes", "-o", "ControlPath=none", "-o", "ServerAliveInterval=15", "-o",
                          "ServerAliveCountMax=3"})
        a.emplace_back(s);
    a.emplace_back("-o");
    a.push_back("ConnectTimeout=" + std::to_string(std::clamp(opt.connect_timeout_s, 1, 600)));
    return a;
}

int hex_digit(char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
}

// The result of one ssh login that lists the registry.
struct ListAttempt {
    bool listed = false;        // at least one listing of the expected system arrived
    bool wrong_system = false;  // the command ran, on another system than it is written for
    bool spawn_failed = false;
    bool timed_out = false;  // cut by the deadline
    bool stalled = false;    // cut because it fell silent after its first listing header
    std::string system;
    int exit_code = -1;    // ssh's, once it ended by itself
    std::string err_text;  // ssh's stderr (since the first listing, once there was one), or why it did not start
};

// Runs the listing command until ssh ends, should_stop() says so, deadline_ns (consumer monotonic; 0: none) passes,
// the command has written nothing for silence_ns (0: no limit; counted from the first listing header, so the login's
// own time is not) or, with one_shot, the first listing arrived. Must run on the thread that owns the login
// (process.hpp).
ListAttempt run_listing(const SshTarget& target, const SshOptions& opt, bool windows, bool one_shot,
                        uint64_t deadline_ns, uint64_t silence_ns, const std::function<bool()>& should_stop,
                        const std::function<void(const RemoteListing&)>& on_listing) {
    ListAttempt a;
    detail::ChildProcess child;
    if (!child.start(ssh_list_argv(target, opt, windows), &a.err_text)) {
        a.spawn_failed = true;
        return a;
    }
    RegistryDumpParser parser;
    std::string out;
    bool seen_header = false;
    uint64_t last_output_ns = 0;
    for (;;) {
        child.wait_activity(100);
        int code = -1;
        const bool running = child.running(&code);  // (asked before reading: what it wrote last is still read)
        child.read_output(out, a.err_text, 64u << 10);
        const bool got = !out.empty();
        if (got) {
            last_output_ns = monotonic_ns();
            const bool complete = parser.feed(out);
            out.clear();
            if (!seen_header && parser.seen_header()) {
                // The login is through: what ssh said until now (a banner, warnings) is not the cause of a later end.
                seen_header = true;
                a.err_text.clear();
            }
            if (complete) {
                const RemoteListing& l = parser.listing();
                if (l.system != (windows ? "Windows" : "Linux")) {
                    a.wrong_system = true;
                    a.system = l.system;
                    break;
                }
                a.listed = true;
                on_listing(l);
                if (one_shot) break;
            }
        }
        if (should_stop()) break;
        if (deadline_ns && monotonic_ns() > deadline_ns) {
            a.timed_out = true;
            break;
        }
        // A command that hangs there (a FIFO planted in the registry blocks `od` for good) would otherwise leave
        // the last listing standing as if it were current.
        if (silence_ns && seen_header && running && monotonic_ns() - last_output_ns > silence_ns) {
            a.stalled = true;
            break;
        }
        // ssh has ended and nothing more came: done, also when something it started still holds the pipes open.
        if (!running && !got) {
            a.exit_code = code;
            break;
        }
    }
    child.stop();
    return a;
}

// A POSIX layer on a Windows machine (Git's sh, MSYS, Cygwin on its PATH): its /tmp and /proc are not the
// system's, so the Windows command is the one to use there.
bool is_windows_posix_layer(std::string_view system) {
    return system.starts_with("MINGW") || system.starts_with("MSYS") || system.starts_with("CYGWIN");
}

std::string attempt_error(const ListAttempt& a) {
    if (a.spawn_failed) return a.err_text;
    if (a.wrong_system)
        return "unsupported system '" + a.system + "' on that machine (producers run on Linux and Windows)";
    const std::string_view said = ssh_last_message(a.err_text);
    if (a.timed_out)
        return "no answer in time" + (said.empty() ? std::string() : " (" + ssh_error_text(said, -1) + ")");
    if (a.stalled) return kStalledText;
    // ssh's own failures end with 255; any other code is the listing command's, which ran there and failed.
    if (said.empty() && a.exit_code >= 0 && a.exit_code != 255)
        return "the listing command failed on that machine (exit code " + std::to_string(a.exit_code) + ")";
    return ssh_error_text(a.err_text, a.exit_code);
}

// One listing attempt with the command for a POSIX machine and, when that did not run there, the one for Windows.
// *windows: which one to start with, and which one worked.
ListAttempt list_either(const SshTarget& target, const SshOptions& opt, bool& windows, bool know_system, bool one_shot,
                        uint64_t deadline_ns, uint64_t silence_ns, const std::function<bool()>& should_stop,
                        const std::function<void(const RemoteListing&)>& on_listing) {
    ListAttempt a = run_listing(target, opt, windows, one_shot, deadline_ns, silence_ns, should_stop, on_listing);
    if (a.listed || windows || know_system || should_stop()) return a;
    // 255 is ssh's own failure (no login). Anything else: the command was not understood there (cmd.exe and
    // PowerShell do not know "sh"), or it ran in a POSIX layer on Windows.
    if (a.spawn_failed || a.timed_out || a.stalled || (!a.wrong_system && a.exit_code == 255)) return a;
    if (a.wrong_system && !is_windows_posix_layer(a.system)) return a;
    ListAttempt w = run_listing(target, opt, true, one_shot, deadline_ns, silence_ns, should_stop, on_listing);
    if (w.listed) {
        windows = true;
        return w;
    }
    // Which failure to report: the Windows attempt's when it says something of its own (no login, PowerShell's
    // error), else the first one's ("sh" failing on a POSIX machine is the more likely story than cmd.exe's reply).
    const bool w_tells =
        a.wrong_system || w.timed_out || w.stalled || w.exit_code == 255 || !ssh_last_message(w.err_text).empty();
    return w_tells ? w : a;
}

}  // namespace

bool is_ssh_endpoint(std::string_view s) { return s.starts_with(kScheme); }

bool parse_ssh_endpoint(std::string_view s, SshTarget& target, uint16_t& producer_port, std::string* err) {
    auto fail = [&](const char* what) {
        if (err) *err = what;
        return false;
    };
    static constexpr const char* kForm = "expected ssh://[user@]host[:port], port being the producer's on that machine";
    s = trim(s);
    if (!is_ssh_endpoint(s)) return fail(kForm);
    s.remove_prefix(kScheme.size());
    if (s.find('/') != std::string_view::npos) return fail(kForm);
    SshTarget t;
    uint16_t pport = 0;
    if (const size_t at = s.find('@'); at != std::string_view::npos) {
        t.user = std::string(s.substr(0, at));
        if (!name_ok(t.user)) return fail("the user name may contain letters, digits, '.', '_' and '-' only");
        s = s.substr(at + 1);
    }
    if (const size_t colon = s.rfind(':'); colon != std::string_view::npos) {
        // The producer's port, as in "host:port". (The ssh port is not given here: ~/.ssh/config has it.)
        if (!parse_port(s.substr(colon + 1), pport)) return fail("the port after ':' must be 1..65535");
        s = s.substr(0, colon);
    }
    t.host = std::string(s);
    if (!name_ok(t.host))
        return fail(s.empty() ? kForm
                              : "the host may contain letters, digits, '.', '_' and '-' only (an IPv4 address, a name "
                                "or a Host of ~/.ssh/config)");
    target = std::move(t);
    producer_port = pport;
    return true;
}

std::vector<std::string> ssh_command_words(const SshOptions& opt) {
    if (!opt.command.empty()) return opt.command;
    std::string env;
#ifdef _WIN32
    // (Wide, then UTF-8: the narrow environment is in the ANSI code page, which a path may not fit in.)
    if (const wchar_t* w = _wgetenv(L"SVKT_SSH_COMMAND"); w && *w) {
        const std::u8string u = std::filesystem::path(w).u8string();
        env.assign(u.begin(), u.end());
    }
#else
    if (const char* e = std::getenv("SVKT_SSH_COMMAND")) env = e;
#endif
    std::vector<std::string> words = split_words(env);
    if (!words.empty()) return words;
    return {"ssh"};
}

std::vector<std::string> ssh_tunnel_argv(const SshTarget& t, const SshOptions& opt, uint16_t local_port,
                                         uint16_t remote_port) {
    std::vector<std::string> a = ssh_common_argv(opt);
    // -N: no command there, the forwarding only. The login fails if the local port cannot be taken.
    for (const char* s : {"-N", "-o", "ExitOnForwardFailure=yes", "-L"}) a.emplace_back(s);
    a.push_back("127.0.0.1:" + std::to_string(local_port) + ":127.0.0.1:" + std::to_string(remote_port));
    a.emplace_back("--");  // what follows is the destination, whatever it looks like
    a.push_back(t.destination());
    return a;
}

std::vector<std::string> ssh_list_argv(const SshTarget& t, const SshOptions& opt, bool windows) {
    std::vector<std::string> a = ssh_common_argv(opt);
    a.emplace_back("--");
    a.push_back(t.destination());
    a.push_back(windows ? windows_list_command(opt) : posix_list_command(opt));
    return a;
}

std::string_view ssh_last_message(std::string_view stderr_text) {
    // ssh reports the cause last. Its notes are not a cause: "Warning: Permanently added ...", the "** ..." lines of
    // the post-quantum key exchange warning, debug output.
    std::string_view last;
    for (size_t pos = 0; pos < stderr_text.size();) {
        size_t nl = stderr_text.find('\n', pos);
        if (nl == std::string_view::npos) nl = stderr_text.size();
        const std::string_view l = trim(stderr_text.substr(pos, nl - pos));
        pos = nl + 1;
        if (l.empty() || l.starts_with("Warning:") || l.starts_with("**") || l.starts_with("debug")) continue;
        last = l;
    }
    return last;
}

std::string ssh_error_text(std::string_view stderr_text, int exit_code) {
    // Only the line reported decides the hint: other lines (a server's banner) may say anything.
    const std::string_view last = ssh_last_message(stderr_text);
    std::string msg(last.substr(0, 300));
    for (char& c : msg)
        if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    if (msg.empty()) {
        if (exit_code == 255 || exit_code < 0) return "ssh failed without a message";
        return "ssh ended without a message (exit code " + std::to_string(exit_code) + ")";
    }
    if (last.find("open failed") != std::string_view::npos)
        return "nothing is listening on that port of the machine (ssh: " + msg + ")";
    if (!msg.starts_with("ssh:")) msg = "ssh: " + msg;  // (some of its messages carry the prefix already)
    if (last.find("Permission denied") != std::string_view::npos)
        msg +=
            " (ssh runs without a terminal here and cannot ask for a password or passphrase: use a key that is "
            "loaded in ssh-agent)";
    else if (last.find("Host key verification failed") != std::string_view::npos)
        msg += " (run ssh to that host once in a terminal to accept its key)";
    return msg;
}

// ---------------------------------------------------------------------------------------------------------------
bool RegistryDumpParser::feed(std::string_view text) {
    bool completed = false;
    for (size_t pos = 0; pos < text.size();) {
        const size_t nl = text.find('\n', pos);
        const std::string_view piece = text.substr(pos, nl == std::string_view::npos ? nl : nl - pos);
        if (!overlong_) {
            if (partial_.size() + piece.size() > kMaxLine) {
                overlong_ = true;
                partial_.clear();
            } else {
                partial_.append(piece);
            }
        }
        if (nl == std::string_view::npos) break;
        if (overlong_) {
            // A line too long to keep: the file or the pid list it belongs to is not usable.
            overlong_ = false;
            if (in_file_) file_bad_ = true;
            if (in_pids_) have_pids_ = false;
        } else if (line(partial_)) {
            completed = true;
        }
        partial_.clear();
        pos = nl + 1;
    }
    return completed;
}

void RegistryDumpParser::finish_file() {
    if (in_file_ && !file_bad_ && anns_.size() < kMaxProducers) {
        Announcement a;
        if (parse_announcement(file_, a)) anns_.push_back(std::move(a));
    }
    in_file_ = false;
    file_.clear();
}

bool RegistryDumpParser::line(std::string_view l) {
    l = trim(l);
    static constexpr std::string_view kHeader = "SVKT-REGISTRY-1";
    if (l.starts_with(kHeader) && (l.size() == kHeader.size() || l[kHeader.size()] == ' ')) {
        in_listing_ = true;
        seen_header_ = true;
        in_file_ = in_pids_ = have_pids_ = file_bad_ = false;
        system_ = std::string(trim(l.substr(kHeader.size())).substr(0, 64));
        for (char& c : system_)  // (shown to the user: plain printable text only)
            if (c < 0x20 || c > 0x7e) c = '?';
        file_.clear();
        anns_.clear();
        pids_.clear();
        return false;
    }
    if (!in_listing_) return false;
    if (l == "ANN") {
        finish_file();
        in_file_ = true;
        in_pids_ = file_bad_ = false;
        return false;
    }
    if (l == "PIDS") {
        finish_file();
        in_pids_ = have_pids_ = true;
        pids_.clear();
        return false;
    }
    if (l == "SVKT-END") {
        finish_file();
        in_listing_ = in_pids_ = false;
        done_.system = system_;
        done_.producers.clear();
        std::sort(pids_.begin(), pids_.end());
        for (Announcement& a : anns_)
            if (!have_pids_ || std::binary_search(pids_.begin(), pids_.end(), a.pid))
                done_.producers.push_back(std::move(a));
        anns_.clear();
        std::sort(done_.producers.begin(), done_.producers.end(), [](const Announcement& a, const Announcement& b) {
            return a.process_name != b.process_name ? a.process_name < b.process_name : a.pid < b.pid;
        });
        return true;
    }
    if (in_file_) {
        // Bytes as hex pairs, separated by spaces (od) or dashes (BitConverter).
        for (size_t i = 0; i < l.size() && !file_bad_;) {
            if (l[i] == ' ' || l[i] == '\t' || l[i] == '-') {
                ++i;
                continue;
            }
            const int hi = hex_digit(l[i]), lo = i + 1 < l.size() ? hex_digit(l[i + 1]) : -1;
            const bool ends = i + 2 >= l.size() || l[i + 2] == ' ' || l[i + 2] == '\t' || l[i + 2] == '-';
            if (hi < 0 || lo < 0 || !ends || file_.size() >= kMaxAnnouncementBytes) file_bad_ = true;
            else file_.push_back(static_cast<uint8_t>(hi * 16 + lo));
            i += 2;
        }
        return false;
    }
    if (in_pids_) {
        // "/proc/1 /proc/27 ..." (the shell's expansion of /proc/[0-9]*); anything else is skipped.
        static constexpr std::string_view kProc = "/proc/";
        for (size_t i = 0; i < l.size();) {
            size_t end = l.find(' ', i);
            if (end == std::string_view::npos) end = l.size();
            std::string_view w = l.substr(i, end - i);
            i = end + 1;
            if (!w.starts_with(kProc) || w.size() == kProc.size() || w.size() > kProc.size() + 10) continue;
            w.remove_prefix(kProc.size());
            uint64_t v = 0;
            bool digits = true;
            for (const char c : w) {
                digits = digits && c >= '0' && c <= '9';
                v = v * 10 + uint64_t(c - '0');
            }
            if (digits && v <= 0xffffffffull && pids_.size() < (1u << 20)) pids_.push_back(static_cast<uint32_t>(v));
        }
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
SshDiscovery::SshDiscovery(SshTarget target, SshOptions opt) : target_(std::move(target)), opt_(std::move(opt)) {}

SshDiscovery::~SshDiscovery() { stop(); }

void SshDiscovery::start() {
    if (thread_.joinable()) return;
    stop_.store(false);
    thread_ = std::thread([this] { run(); });
}

void SshDiscovery::stop() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
}

SshDiscovery::Status SshDiscovery::status() const {
    std::lock_guard lk(mu_);
    return status_;
}

std::vector<Announcement> SshDiscovery::producers() const {
    std::lock_guard lk(mu_);
    return producers_;
}

std::string SshDiscovery::endpoint(const Announcement& a) const {
    return target_.url() + ":" + std::to_string(a.tcp_port);
}

void SshDiscovery::run() {
    bool windows = false, know_system = false;
    int pause_s = 0;
    const auto should_stop = [this] { return stop_.load(); };
    const auto on_listing = [this](const RemoteListing& l) {
        std::lock_guard lk(mu_);
        producers_ = l.producers;
        status_.state = State::Listing;
        status_.error.clear();
        status_.system = l.system;
        status_.updated_ns = monotonic_ns();
        ++status_.listings;
    };
    // Between two rounds the command is silent for list_interval_s; a round itself prints at once.
    const uint64_t silence_ns = std::max<uint64_t>(15, 3 * uint64_t(std::max(opt_.list_interval_s, 1))) * 1000000000ull;
    while (!stop_.load()) {
        const ListAttempt a =
            list_either(target_, opt_, windows, know_system, false, 0, silence_ns, should_stop, on_listing);
        if (stop_.load()) break;
        if (a.listed) know_system = true;
        // The rounds of a login that listed are over: the next one follows in the listing's rhythm (the list stays
        // as it is meanwhile). Anything else is a failure, retried with a growing pause.
        const bool rounds_over = a.listed && a.exit_code == 0;
        if (rounds_over) {
            pause_s = 0;
        } else {
            std::lock_guard lk(mu_);
            status_.state = State::Failed;
            status_.error = a.listed && !a.stalled ? "the ssh login ended: " + ssh_error_text(a.err_text, a.exit_code)
                                                   : attempt_error(a);
            producers_.clear();
            pause_s = pause_s ? std::min(pause_s * 2, 30) : 5;
        }
        const int wait_s = rounds_over ? std::max(opt_.list_interval_s, 1) : pause_s;
        const uint64_t until = monotonic_ns() + uint64_t(wait_s) * 1000000000ull;
        while (!stop_.load() && monotonic_ns() < until) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!rounds_over && !stop_.load()) {
            std::lock_guard lk(mu_);
            status_.state = State::Connecting;
        }
    }
}

bool SshDiscovery::list_once(const SshTarget& target, SshOptions opt, RemoteListing& out, std::string* err,
                             int timeout_ms) {
    opt.list_rounds = 1;
    bool windows = false;
    const uint64_t deadline = monotonic_ns() + uint64_t(std::max(timeout_ms, 1)) * 1000000ull;
    const ListAttempt a = list_either(
        target, opt, windows, false, true, deadline, 0, [] { return false; },
        [&out](const RemoteListing& l) { out = l; });
    if (a.listed) return true;
    if (err) *err = attempt_error(a);
    return false;
}

}  // namespace svkt::reader
