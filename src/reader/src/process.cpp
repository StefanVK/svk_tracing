#include "process.hpp"

#include "net.hpp"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

namespace svkt::reader::detail {

namespace {

// Appends n bytes, keeping buf at most max_bytes long (the oldest half goes first).
void append_capped(std::string& buf, const char* p, size_t n, size_t max_bytes) {
    if (max_bytes == 0) return;
    if (n >= max_bytes) {
        buf.assign(p + (n - max_bytes), max_bytes);
        return;
    }
    if (buf.size() + n > max_bytes) buf.erase(0, std::max(buf.size() / 2, buf.size() + n - max_bytes));
    buf.append(p, n);
}

// How many bytes (at most `want`) the next read may take. A buffer that keeps the latest output always takes them
// (append_capped drops its oldest); one that must lose nothing takes only what still fits below max_bytes, and the
// rest waits in the pipe.
size_t append_room(const std::string& buf, size_t want, size_t max_bytes, bool keep_latest) {
    if (keep_latest) return want;
    return buf.size() >= max_bytes ? 0 : std::min(want, max_bytes - buf.size());
}

}  // namespace

std::string windows_quote_arg(const std::string& arg) {
    // The rules of CommandLineToArgvW / the C runtime: backslashes are literal unless they precede a double quote;
    // 2n backslashes + quote = n backslashes and a delimiter, 2n+1 backslashes + quote = n backslashes and a quote.
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (const char c : arg) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') out.append(backslashes * 2 + 1, '\\');
        else out.append(backslashes, '\\');
        backslashes = 0;
        out += c;
    }
    out.append(backslashes * 2, '\\');  // those before the closing quote
    out += '"';
    return out;
}

ChildProcess::~ChildProcess() { stop(); }

#ifdef _WIN32

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool is_file(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// A name with a directory is taken as it is; any other is looked up in the directories of PATH (CreateProcess
// itself would look in the current directory first: a planted ssh.exe there must not run).
std::wstring find_program(const std::wstring& name) {
    const size_t file_at = name.find_last_of(L"\\/:");  // (a dot in a directory's name is not an extension)
    const bool has_ext = name.find(L'.', file_at == std::wstring::npos ? 0 : file_at) != std::wstring::npos;
    if (file_at != std::wstring::npos) {
        if (is_file(name)) return name;
        return !has_ext && is_file(name + L".exe") ? name + L".exe" : std::wstring();
    }
    const DWORD n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    if (n == 0) return {};
    std::wstring path(n, L'\0');
    path.resize(GetEnvironmentVariableW(L"PATH", path.data(), n));
    size_t pos = 0;
    while (pos <= path.size()) {
        size_t end = path.find(L';', pos);
        if (end == std::wstring::npos) end = path.size();
        std::wstring dir = path.substr(pos, end - pos);
        pos = end + 1;
        if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') dir = dir.substr(1, dir.size() - 2);
        if (dir.empty() || dir == L".") continue;
        if (dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
        if (!has_ext && is_file(dir + name + L".exe")) return dir + name + L".exe";
        if (is_file(dir + name)) return dir + name;
    }
    return {};
}

// False once the pipe is at its end (then closed). keep_latest: see append_room.
bool read_pipe(void*& h, std::string& buf, size_t max_bytes, bool keep_latest) {
    if (!h) return false;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) break;  // the child closed it
        if (avail == 0) return true;
        char tmp[4096];
        const size_t room = append_room(buf, sizeof tmp, max_bytes, keep_latest);
        if (room == 0) return true;  // full: the rest stays in the pipe
        DWORD got = 0;
        if (!ReadFile(h, tmp, std::min<DWORD>(avail, static_cast<DWORD>(room)), &got, nullptr) || got == 0) break;
        append_capped(buf, tmp, got, max_bytes);
    }
    CloseHandle(h);
    h = nullptr;
    return false;
}

}  // namespace

bool ChildProcess::start(const std::vector<std::string>& argv, std::string* err) {
    auto fail = [&](const std::string& what) {
        if (err) *err = what;
        return false;
    };
    if (started_ || argv.empty() || argv[0].empty()) return fail("nothing to start");
    const std::wstring app = find_program(widen(argv[0]));
    if (app.empty()) return fail("cannot run '" + argv[0] + "': not found in PATH");
    std::wstring cmd;
    for (const std::string& a : argv) {
        if (!cmd.empty()) cmd += L' ';
        cmd += widen(windows_quote_arg(a));
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    const bool pipes = nul != INVALID_HANDLE_VALUE && CreatePipe(&out_r, &out_w, &sa, 1u << 16) &&
                       CreatePipe(&err_r, &err_w, &sa, 1u << 16);
    auto close_all = [&] {
        for (HANDLE h : {nul == INVALID_HANDLE_VALUE ? nullptr : nul, out_r, out_w, err_r, err_w})
            if (h) CloseHandle(h);
    };
    if (!pipes) {
        const DWORD e = GetLastError();
        close_all();
        return fail("cannot create pipes: " + net::error_string(static_cast<int>(e)));
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    // The child inherits these three handles and no others (not this process's sockets or files).
    HANDLE inherit[3] = {nul, out_w, err_w};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr,
                                   nullptr)) {
        const DWORD e = GetLastError();
        close_all();
        return fail("cannot prepare the process start: " + net::error_string(static_cast<int>(e)));
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err_w;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    // Suspended until it is in its job, so that it cannot outlive this process from the first instruction on.
    const BOOL ok = CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                                   &si.StartupInfo, &pi);
    const DWORD create_error = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(nul);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(out_r);
        CloseHandle(err_r);
        return fail("cannot run '" + argv[0] + "': " + net::error_string(static_cast<int>(create_error)));
    }
    // A job of its own: ends with this process (the handle closes), and stop() ends what the child started too
    // (e.g. a ProxyCommand).
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info);
        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            CloseHandle(job);
            job = nullptr;
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    job_ = job;
    out_ = out_r;
    err_ = err_r;
    started_ = true;
    return true;
}

bool ChildProcess::read_output(std::string& out, std::string& err_out, size_t max_bytes) {
    const bool a = read_pipe(out_, out, max_bytes, false);
    const bool b = read_pipe(err_, err_out, max_bytes, true);
    return a || b;
}

bool ChildProcess::running(int* exit_code) {
    if (started_ && !exited_ && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(process_, &code);
        exited_ = true;
        exit_code_ = static_cast<int>(code);
    }
    if (exit_code && exited_) *exit_code = exit_code_;
    return started_ && !exited_;
}

void ChildProcess::wait_activity(int ms) {
    // Anonymous pipes cannot be waited on: wait for the end of the process in short steps instead.
    if (started_ && !exited_) WaitForSingleObject(process_, static_cast<DWORD>(std::clamp(ms, 0, 20)));
    else Sleep(static_cast<DWORD>(std::clamp(ms, 0, 20)));
}

void ChildProcess::stop() {
    if (!started_) return;
    if (running()) {
        if (job_) TerminateJobObject(job_, 1);
        TerminateProcess(process_, 1);
        WaitForSingleObject(process_, 2000);
        running();
        exited_ = true;
    }
    for (void** h : {&process_, &job_, &out_, &err_}) {
        if (*h) CloseHandle(*h);
        *h = nullptr;
    }
}

#else  // POSIX

namespace {

// A pipe whose ends are close-on-exec and not 0..2 (the child's dup2 onto 0..2 must not hit them).
bool make_pipe(int p[2]) {
    if (::pipe2(p, O_CLOEXEC) != 0) return false;
    for (int i = 0; i < 2; ++i) {
        if (p[i] > 2) continue;
        const int moved = ::fcntl(p[i], F_DUPFD_CLOEXEC, 3);
        ::close(p[i]);
        p[i] = moved;
        if (moved < 0) {
            ::close(p[1 - i]);
            p[1 - i] = -1;  // (both ends are gone: nothing for the caller to close)
            return false;
        }
    }
    return true;
}

void close_pair(int p[2]) {
    for (int i = 0; i < 2; ++i)
        if (p[i] >= 0) ::close(p[i]);
}

// False once the descriptor is at its end (then closed). keep_latest: see append_room.
bool read_fd(int& fd, std::string& buf, size_t max_bytes, bool keep_latest) {
    if (fd < 0) return false;
    for (;;) {
        char tmp[4096];
        const size_t room = append_room(buf, sizeof tmp, max_bytes, keep_latest);
        if (room == 0) return true;  // full: the rest stays in the pipe
        const ssize_t n = ::read(fd, tmp, room);
        if (n > 0) {
            append_capped(buf, tmp, static_cast<size_t>(n), max_bytes);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        break;
    }
    ::close(fd);
    fd = -1;
    return false;
}

}  // namespace

bool ChildProcess::start(const std::vector<std::string>& argv, std::string* err) {
    auto fail = [&](const std::string& what) {
        if (err) *err = what;
        return false;
    };
    if (started_ || argv.empty() || argv[0].empty()) return fail("nothing to start");
    int out_p[2] = {-1, -1}, err_p[2] = {-1, -1}, status_p[2] = {-1, -1};
    if (!make_pipe(out_p) || !make_pipe(err_p) || !make_pipe(status_p)) {
        const int e = errno;
        close_pair(out_p);
        close_pair(err_p);
        close_pair(status_p);
        return fail(std::string("cannot create pipes: ") + std::strerror(e));
    }
    std::vector<char*> cargv;
    for (const std::string& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    long max_fd = ::sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
    const pid_t parent = ::getpid();

    // vfork: the child borrows this thread's memory until it calls exec, so no page tables are copied (a fork of a
    // viewer holding gigabytes of trace would stall it). The child therefore only makes system calls, and signals
    // are blocked meanwhile so that no handler of this process runs in it (the approach of CPython's subprocess).
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    const pid_t pid = ::vfork();  // NOLINT(bugprone-unsafe-functions): see above
    if (pid == 0) {
        ::setsid();  // own session: no controlling terminal, not in the terminal's Ctrl+C group
#ifdef __linux__
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent) ::_exit(127);  // the parent died before the prctl
#endif
        const int nul = ::open("/dev/null", O_RDONLY);
        if (nul < 0 || ::dup2(nul, 0) < 0 || ::dup2(out_p[1], 1) < 0 || ::dup2(err_p[1], 2) < 0) ::_exit(127);
        // The status pipe (close-on-exec) moves to 3; everything above is closed.
        if (status_p[1] != 3) {
            if (::dup2(status_p[1], 3) < 0) ::_exit(127);
            ::fcntl(3, F_SETFD, FD_CLOEXEC);
        }
#ifdef SYS_close_range
        if (::syscall(SYS_close_range, 4u, ~0u, 0u) != 0)
#endif
            for (int fd = 4; fd < static_cast<int>(max_fd); ++fd) ::close(fd);
        // Every signal back to its default before they are unblocked: a handler of this process must not run in
        // the child (which still shares its memory), and an ignored SIGPIPE (net_init) must not be inherited.
        struct sigaction dfl;
        std::memset(&dfl, 0, sizeof dfl);
        dfl.sa_handler = SIG_DFL;
        for (int sig = 1; sig < NSIG; ++sig) ::sigaction(sig, &dfl, nullptr);  // (fails for the unchangeable ones)
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        ::execvp(cargv[0], cargv.data());
        const int e = errno;
        const ssize_t w = ::write(3, &e, sizeof e);
        (void)w;
        ::_exit(127);
    }
    const int fork_error = errno;
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    ::close(out_p[1]);
    ::close(err_p[1]);
    ::close(status_p[1]);
    if (pid < 0) {
        ::close(out_p[0]);
        ::close(err_p[0]);
        ::close(status_p[0]);
        return fail(std::string("cannot start a process: ") + std::strerror(fork_error));
    }
    // The status pipe closes at exec; an errno in it means exec failed.
    int exec_error = 0;
    ssize_t n;
    do n = ::read(status_p[0], &exec_error, sizeof exec_error);
    while (n < 0 && errno == EINTR);
    ::close(status_p[0]);
    if (n == static_cast<ssize_t>(sizeof exec_error)) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        ::close(out_p[0]);
        ::close(err_p[0]);
        return fail("cannot run '" + argv[0] + "': " + std::strerror(exec_error));
    }
    for (int fd : {out_p[0], err_p[0]}) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    pid_ = pid;
    out_ = out_p[0];
    err_ = err_p[0];
    started_ = true;
    return true;
}

bool ChildProcess::read_output(std::string& out, std::string& err_out, size_t max_bytes) {
    const bool a = read_fd(out_, out, max_bytes, false);
    const bool b = read_fd(err_, err_out, max_bytes, true);
    return a || b;
}

bool ChildProcess::running(int* exit_code) {
    if (started_ && !exited_) {
        int st = 0;
        const pid_t r = ::waitpid(pid_, &st, WNOHANG);
        if (r == pid_ || (r < 0 && errno != EINTR)) {
            exited_ = true;
            exit_code_ = r == pid_ && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        }
    }
    if (exit_code && exited_) *exit_code = exit_code_;
    return started_ && !exited_;
}

void ChildProcess::wait_activity(int ms) {
    struct pollfd pf[2];
    nfds_t n = 0;
    for (int fd : {out_, err_}) {
        if (fd < 0) continue;
        pf[n].fd = fd;
        pf[n].events = POLLIN;
        pf[n].revents = 0;
        ++n;
    }
    // Both pipes at their end: only the exit is left to wait for, in short steps.
    ::poll(pf, n, n ? std::max(ms, 0) : std::clamp(ms, 0, 20));
}

void ChildProcess::stop() {
    if (!started_) return;
    if (running()) {
        // The child leads its own process group (setsid): the group, so that what it started ends too.
        if (::kill(-pid_, SIGTERM) != 0) ::kill(pid_, SIGTERM);
        for (int i = 0; i < 100 && running(); ++i) ::poll(nullptr, 0, 10);
        if (running()) {
            if (::kill(-pid_, SIGKILL) != 0) ::kill(pid_, SIGKILL);
            int st = 0;
            while (::waitpid(pid_, &st, 0) < 0 && errno == EINTR) {
            }
            exited_ = true;
            exit_code_ = -1;
        }
    }
    for (int* fd : {&out_, &err_}) {
        if (*fd >= 0) ::close(*fd);
        *fd = -1;
    }
}

#endif

}  // namespace svkt::reader::detail
