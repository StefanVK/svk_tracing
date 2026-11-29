// Stands in for the ssh client in the reader tests (SshOptions::command), so that tunnels and remote listings are
// tested without an SSH server. It understands the two forms the reader uses:
//   ... -L 127.0.0.1:<local>:127.0.0.1:<remote> -- <destination>     forward
//   ... -- <destination> <command>                                   run a command "there"
// The environment variable SVKT_FAKE_SSH chooses what it does:
//   unset / "ok"   forward: listens on <local> and relays each connection to 127.0.0.1:<remote>;
//                  command: runs it with this machine's shell, as sshd does there (`sh -c` / `cmd /c`)
//   "denied"       says "Permission denied (publickey)" and exits with 255, as a failed login does
//   "hang"         forward: a login that never completes (the local port is never opened)
//   "refused"      forward: accepts, reports that nothing listens there and closes (ssh keeps running)
//   "banner"       as "ok", after the notes a login may print to stderr (a server's banner, ssh's own warnings)
//   "stall"        command: prints one empty Linux listing, then nothing more while it keeps running (a listing
//                  command that hangs there)
// SVKT_FAKE_SSH_ARGS=<file>: its arguments are written to that file, one per line.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using sock_t = SOCKET;
#define CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
using sock_t = int;
#define CLOSESOCK ::close
#endif

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

bool valid(sock_t s) {
#ifdef _WIN32
    return s != INVALID_SOCKET;
#else
    return s >= 0;
#endif
}

sockaddr_in loopback(int port) {
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<unsigned short>(port));
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    return sa;
}

// Copies from one socket to the other until the source ends, then ends the other's direction.
void pump(sock_t from, sock_t to) {
    char buf[1 << 16];
    for (;;) {
        const auto n = ::recv(from, buf, sizeof buf, 0);
        if (n <= 0) break;
        long long off = 0;
        while (off < n) {
            const auto w = ::send(to, buf + off, static_cast<int>(n - off), 0);
            if (w <= 0) return;
            off += w;
        }
    }
    ::shutdown(to, 1);  // SD_SEND / SHUT_WR
}

int forward(int local, int remote, const std::string& mode) {
    if (mode == "hang") {
        std::this_thread::sleep_for(std::chrono::hours(1));
        return 255;
    }
    const sock_t ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa = loopback(local);
    if (!valid(ls) || ::bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(ls, 8) != 0) {
        std::fprintf(stderr, "bind [127.0.0.1]:%d: Address already in use\n", local);
        return 255;
    }
    for (;;) {
        const sock_t c = ::accept(ls, nullptr, nullptr);
        if (!valid(c)) return 255;
        if (mode == "refused") {
            std::fprintf(stderr, "channel 2: open failed: connect failed: Connection refused\n");
            std::fflush(stderr);
            CLOSESOCK(c);
            continue;
        }
        std::thread([c, remote] {
            const sock_t r = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in ra = loopback(remote);
            if (!valid(r) || ::connect(r, reinterpret_cast<sockaddr*>(&ra), sizeof ra) != 0) {
                std::fprintf(stderr, "channel 2: open failed: connect failed: Connection refused\n");
                std::fflush(stderr);
                if (valid(r)) CLOSESOCK(r);
                CLOSESOCK(c);
                return;
            }
            std::thread up([c, r] { pump(c, r); });
            pump(r, c);
            up.join();
            CLOSESOCK(r);
            CLOSESOCK(c);
        }).detach();
    }
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    std::signal(SIGPIPE, SIG_IGN);  // a relay whose reader has gone ends by its send failing
#endif
#ifdef _WIN32
    const wchar_t* args_file = _wgetenv(L"SVKT_FAKE_SSH_ARGS");  // (wide: the path may be outside the ANSI code page)
    std::FILE* args_out = args_file && *args_file ? _wfopen(args_file, L"wb") : nullptr;
#else
    const char* args_file = std::getenv("SVKT_FAKE_SSH_ARGS");
    std::FILE* args_out = args_file && *args_file ? std::fopen(args_file, "wb") : nullptr;
#endif
    if (args_out) {
        for (int i = 1; i < argc; ++i) std::fprintf(args_out, "%s\n", argv[i]);
        std::fclose(args_out);
    }
    const char* m = std::getenv("SVKT_FAKE_SSH");
    std::string mode = m && *m ? m : "ok";
    if (mode == "banner") {
        std::fprintf(stderr,
                     "Authorised users only. Permission denied to everybody else.\n"
                     "** WARNING: connection is not using a post-quantum key exchange algorithm.\n"
                     "** The server may need to be upgraded. See https://openssh.com/pq.html\n");
        std::fflush(stderr);
        mode = "ok";
    }
    if (mode == "denied") {
        std::fprintf(stderr,
                     "Warning: Permanently added 'somewhere' (ED25519) to the list of known hosts.\n"
                     "user@somewhere: Permission denied (publickey).\n");
        return 255;
    }
    std::string spec;
    std::vector<std::string> rest;  // what follows "--": the destination and, perhaps, a command
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-L" && i + 1 < argc) {
            spec = argv[++i];
        } else if (a == "--") {
            for (int k = i + 1; k < argc; ++k) rest.emplace_back(argv[k]);
            break;
        }
    }
    if (rest.empty()) {
        std::fprintf(stderr, "fake ssh: no destination\n");
        return 255;
    }
    if (!spec.empty()) {
        int local = 0, remote = 0;
        if (std::sscanf(spec.c_str(), "127.0.0.1:%d:127.0.0.1:%d", &local, &remote) != 2) {
            std::fprintf(stderr, "fake ssh: bad -L %s\n", spec.c_str());
            return 255;
        }
        return forward(local, remote, mode);
    }
    if (rest.size() < 2) {
        std::fprintf(stderr, "fake ssh: no command\n");
        return 255;
    }
    if (mode == "stall") {
        std::printf("SVKT-REGISTRY-1 Linux\nPIDS\n/proc/1\nSVKT-END\n");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::hours(1));
        return 0;
    }
    // As ssh does: the words after the destination, joined by spaces, are one command line for the shell there.
    std::string command;
    for (size_t i = 1; i < rest.size(); ++i) command += (i > 1 ? " " : "") + rest[i];
    std::fflush(stdout);
    const int st = std::system(command.c_str());  // NOLINT(bugprone-command-processor): it stands in for ssh
#ifdef _WIN32
    return st;
#else
    return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
#endif
}
