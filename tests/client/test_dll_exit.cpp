// Windows: process exit with the library inside a DLL (test_dll_plugin.cpp). The DLL's CRT runs the library's
// atexit handler in DLL_PROCESS_DETACH, after ExitProcess has already terminated the server, save and service
// threads: shutdown must not wait for threads that no longer exist.
//
// The test runs itself as a child process ("child": load the plugin, start the server, keep a thread recording,
// return from main) and measures the time from the child's return until its process has exited.
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using InitFn = int (*)();
using WorkFn = void (*)(int);

HMODULE g_plugin = nullptr;
WorkFn g_work = nullptr;

DWORD WINAPI work_thread(LPVOID) {
    for (;;) g_work(100);
}

int child() {
    std::string path = SVKT_TEST_PLUGIN;
    for (char& c : path)
        if (c == '/') c = '\\';  // LoadLibrary wants backslashes
    g_plugin = LoadLibraryA(path.c_str());
    if (!g_plugin) return 3;
    auto init = reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(g_plugin, "svkt_test_plugin_init")));
    g_work = reinterpret_cast<WorkFn>(reinterpret_cast<void*>(GetProcAddress(g_plugin, "svkt_test_plugin_work")));
    if (!init || !g_work || init() <= 0) return 4;
    // An application thread still recording when the process exits.
    HANDLE t = CreateThread(nullptr, 0, &work_thread, nullptr, 0, nullptr);
    if (!t) return 5;
    CloseHandle(t);
    Sleep(300);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::printf("%lld\n", static_cast<long long>(now.QuadPart));
    std::fflush(stdout);
    return 0;  // exit() -> ExitProcess -> DLL_PROCESS_DETACH -> the plugin CRT's atexit handlers
}

int parent(const char* self) {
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
    std::string cmd = std::string("\"") + self + "\" child";
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return 11;
    CloseHandle(wr);
    char buf[64] = {};
    DWORD got = 0, total = 0;
    while (total < sizeof buf - 1 && ReadFile(rd, buf + total, static_cast<DWORD>(sizeof buf - 1 - total), &got, nullptr) &&
           got > 0) {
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
        std::printf("FAIL: the child did not exit within 20 s\n");
        return 1;
    }
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (code != 0 || total == 0) {
        std::printf("FAIL: child exit code %lu, output '%s'\n", code, buf);
        return 1;
    }
    const long long ret = std::atoll(buf);
    const double ms = static_cast<double>(end.QuadPart - ret) * 1000.0 / static_cast<double>(freq.QuadPart);
    std::printf("process exit with the library in a DLL took %.0f ms\n", ms);
    // Without waiting for terminated threads this is a few hundred ms at most (the server's bounded joins alone
    // used to add 1.2 s).
    if (ms > 1000.0) {
        std::printf("FAIL: exit took longer than 1000 ms\n");
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "child") == 0) return child();
    return parent(argv[0]);
}
