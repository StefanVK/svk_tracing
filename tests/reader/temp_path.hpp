// Test helper: a scratch file or directory path in the system temp directory, unique per process, removed when the
// scope ends. A failed ASSERT_* returns from the test (SVKT_THROW_ON_FAILURE in a helper unwinds with an exception),
// so a failing test does not leave its files behind, and a manual run from the repo root does not write into the
// working directory.
//
// The name always contains non-ASCII characters, so every machine exercises what a %TEMP% under a user profile with a
// non-ASCII name does: str() is UTF-8 and goes only to APIs that take UTF-8 (the reader, the CLI through run_utf8());
// everything else uses path(), never a narrow CRT call (std::remove, std::ifstream(string), std::system), which would
// read the bytes in the ANSI code page on Windows.
#pragma once

#include <svkt/reader/platform.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>

namespace svkt::test {

// UTF-8 std::string -> std::filesystem::path (wide on Windows).
inline std::filesystem::path u8path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

// Runs a UTF-8 command line through the shell and returns std::system's result (_wsystem on Windows).
inline int run_utf8(const std::string& cmd) {
#ifdef _WIN32
    return _wsystem(u8path(cmd).c_str());
#else
    return std::system(cmd.c_str());  // NOLINT(bugprone-command-processor): tests run CLI command lines
#endif
}

inline std::string read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

class TempPath {
public:
    explicit TempPath(const std::string& name) {
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
        if (ec) dir = std::filesystem::current_path();
        path_ = dir / (std::filesystem::path(u8"svkt_reader_test_\u00e4\u0416_") +=
                       u8path(std::to_string(svkt::reader::current_pid()) + "_" + name));
        std::filesystem::remove_all(path_, ec);  // a leftover of a crashed run with a recycled pid
        const std::u8string u = path_.u8string();
        str_.assign(reinterpret_cast<const char*>(u.data()), u.size());  // the reader takes UTF-8 paths
    }
    ~TempPath() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempPath(const TempPath&) = delete;
    TempPath& operator=(const TempPath&) = delete;

    const std::string& str() const { return str_; }  // UTF-8: for the reader API and run_utf8() only
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
    std::string str_;
};

}  // namespace svkt::test
