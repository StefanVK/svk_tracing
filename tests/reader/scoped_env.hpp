// Test helper: an environment variable (UTF-8 value) set for a scope and for the child processes started in it,
// then removed.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

namespace svkt::test {

struct ScopedEnv {
    std::string name;
    ScopedEnv(const char* n, const std::string& value) : name(n) { set(&value); }
    ~ScopedEnv() { set(nullptr); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    void set(const std::string* v) const {
#ifdef _WIN32
        // Wide, so that a value outside the ANSI code page (a temp path) arrives as it is. An empty value removes it.
        const auto wide = [](const std::string& s) {
            return std::filesystem::path(std::u8string(s.begin(), s.end())).wstring();
        };
        _wputenv_s(wide(name).c_str(), v ? wide(*v).c_str() : L"");
#else
        if (v) setenv(name.c_str(), v->c_str(), 1);
        else unsetenv(name.c_str());
#endif
    }
};

}  // namespace svkt::test
