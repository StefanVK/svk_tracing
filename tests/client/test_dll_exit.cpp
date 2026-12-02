// Windows: the library inside a DLL (test_dll_plugin.cpp).
//
// "exit" mode: the DLL's CRT runs the library's atexit handler in DLL_PROCESS_DETACH, after ExitProcess has
// already terminated the server, save and service threads: shutdown must not wait for threads that no longer
// exist. "free" mode: svkt::shutdown() and FreeLibrary while the process keeps running.
//
// In both modes the plugin holds static svkt::Fiber objects and an open zone object whose destructors run in the
// DLL's teardown, after the library state was released: they must be inert (no access to the freed tables, which
// used to end the process with 0xC0000005).
//
// The test runs itself as a child process ("child exit" / "child free": load the plugin, start the server, record,
// return from main) and checks the child's exit code; in "exit" mode it also measures the time from the child's
// return until its process has exited.
//
// The plugin enables authentication (a token callback), so the "svkt-auth" thread exists in every mode. "exitjob"
// is "exit" with a job at that thread at the moment of exit: the callback is inside a 5 s sleep. "freejob" is "free"
// with a 1 s callback in progress at shutdown(): shutdown waits for it, so FreeLibrary unmaps no running code.
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using InitFn = int (*)();
using WorkFn = void (*)(int);
using ShutdownFn = void (*)();
using AuthJobFn = int (*)(int, const char*);

HMODULE g_plugin = nullptr;
WorkFn g_work = nullptr;

DWORD WINAPI work_thread(LPVOID) {
    for (;;) g_work(100);
}

int child(bool free_mode, bool auth_job_mode) {
    std::string path = SVKT_TEST_PLUGIN;
    for (char& c : path)
        if (c == '/') c = '\\';  // LoadLibrary wants backslashes
    g_plugin = LoadLibraryA(path.c_str());
    if (!g_plugin) return 3;
    auto init = reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(g_plugin, "svkt_test_plugin_init")));
    g_work = reinterpret_cast<WorkFn>(reinterpret_cast<void*>(GetProcAddress(g_plugin, "svkt_test_plugin_work")));
    auto shutdown =
        reinterpret_cast<ShutdownFn>(reinterpret_cast<void*>(GetProcAddress(g_plugin, "svkt_test_plugin_shutdown")));
    auto auth_job =
        reinterpret_cast<AuthJobFn>(reinterpret_cast<void*>(GetProcAddress(g_plugin, "svkt_test_plugin_auth_job")));
    const int port = init ? init() : 0;
    if (!init || !g_work || !shutdown || !auth_job || port <= 0) return 4;
    if (auth_job_mode) {
        if (auth_job(port, free_mode ? "short" : "slow") != 1) return 7;
        Sleep(100);  // the worker took the job
    }
    if (free_mode) {
        g_work(10000);
        shutdown();                            // (waits for a callback in progress, up to 3 s)
        if (!FreeLibrary(g_plugin)) return 6;  // DLL_PROCESS_DETACH: static Fibers / Zone destroyed now
        g_plugin = nullptr;
        Sleep(50);
    } else {
        // An application thread still recording when the process exits.
        HANDLE t = CreateThread(nullptr, 0, &work_thread, nullptr, 0, nullptr);
        if (!t) return 5;
        CloseHandle(t);
        Sleep(300);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::printf("%lld\n", static_cast<long long>(now.QuadPart));
    std::fflush(stdout);
    return 0;  // exit() -> ExitProcess -> DLL_PROCESS_DETACH -> the plugin CRT's atexit handlers
}

int run_child(const char* self, const char* mode) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return 10;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::string cmd = std::string("\"") + self + "\" child " + mode;
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return 11;
    CloseHandle(wr);
    char buf[64] = {};
    DWORD got = 0, total = 0;
    while (total < sizeof buf - 1 &&
           ReadFile(rd, buf + total, static_cast<DWORD>(sizeof buf - 1 - total), &got, nullptr) && got > 0) {
        total += got;
        if (std::memchr(buf, '\n', total)) break;
    }
    CloseHandle(rd);
    const DWORD w = WaitForSingleObject(pi.hProcess, 20000);
    LARGE_INTEGER end, freq;
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&freq);
    if (w != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 99);
        std::printf("FAIL (%s): the child did not exit within 20 s\n", mode);
        return 1;
    }
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (code != 0 || total == 0) {
        std::printf("FAIL (%s): child exit code 0x%08lX, output '%s'\n", mode, code, buf);
        return 1;
    }
    const long long ret = std::atoll(buf);
    const double ms = static_cast<double>(end.QuadPart - ret) * 1000.0 / static_cast<double>(freq.QuadPart);
    std::printf("%s: process exit with the library in a DLL took %.0f ms\n", mode, ms);
    // Without waiting for terminated threads this is a few hundred ms at most (the server's bounded joins alone
    // used to add 1.2 s).
    // "exitjob": the callback is inside a 5 s sleep when the process exits; ExitProcess ends that thread too.
    if ((std::strcmp(mode, "exit") == 0 || std::strcmp(mode, "exitjob") == 0) && ms > 1000.0) {
        std::printf("FAIL: exit took longer than 1000 ms\n");
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 2 && std::strcmp(argv[1], "child") == 0)
        return child(std::strncmp(argv[2], "free", 4) == 0, std::strstr(argv[2], "job") != nullptr);
    int rc = run_child(argv[0], "exit");
    if (run_child(argv[0], "free") != 0) rc = 1;
    if (run_child(argv[0], "exitjob") != 0) rc = 1;
    if (run_child(argv[0], "freejob") != 0) rc = 1;
    return rc;
}
