// Internal (not installed): a child process started without a shell, with its output captured. Used to run the
// system's ssh client (ssh.cpp, connection.cpp).
//
// The child gets the null device as stdin, pipes as stdout / stderr, and none of this process's other handles or
// file descriptors (a socket leaking into a long-lived ssh would keep a producer connection open after the viewer
// closed it). It never outlives this process: on Windows it is put into a kill-on-close job, on Linux it is sent
// SIGTERM when the thread that started it ends (PR_SET_PDEATHSIG), so start() must be called on the thread that
// owns the object for the child's whole life. It runs in its own session / without a console, so a Ctrl+C in the
// terminal reaches only this process, which then stops the child itself.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace svkt::reader::detail {

// One argument quoted for a Windows command line as the C runtime's argv parser reads it back (exposed for tests).
std::string windows_quote_arg(const std::string& arg);

class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess();  // stops a running child (stop())
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    // Starts argv[0] with the arguments argv[1..]. A name without a directory is looked up in PATH only (never in
    // the current directory). False and *err if it could not be started (e.g. no such program).
    bool start(const std::vector<std::string>& argv, std::string* err);
    // Appends what the child has written since the last call (never blocks). stdout loses nothing: `out` is filled
    // up to max_bytes and the rest stays in the pipe for the next call, so the caller empties `out` between calls.
    // stderr keeps its latest max_bytes: when `err_out` would grow beyond that, its oldest half is dropped. False
    // once both pipes are at their end.
    bool read_output(std::string& out, std::string& err_out, size_t max_bytes = 1u << 20);
    // True while the child runs. Once it has ended, *exit_code is its exit code (-1: ended by a signal).
    bool running(int* exit_code = nullptr);
    // Waits up to ms for the child to write something or to end.
    void wait_activity(int ms);
    // Ends the child (SIGTERM, then SIGKILL after 1 s; TerminateProcess on Windows) and reaps it.
    void stop();
    bool started() const { return started_; }

private:
    bool started_ = false;
    bool exited_ = false;
    int exit_code_ = 0;
#ifdef _WIN32
    void* process_ = nullptr;  // HANDLEs
    void* job_ = nullptr;
    void* out_ = nullptr;
    void* err_ = nullptr;
#else
    int pid_ = -1;
    int out_ = -1;
    int err_ = -1;
#endif
};

}  // namespace svkt::reader::detail
