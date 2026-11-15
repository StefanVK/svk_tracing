// UTF-8 <-> std::filesystem::path conversions. On Windows path(std::string) / path::string()
// use the ANSI code page; the library's strings (config, protocol) are UTF-8.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace svkt::detail::fsu {

inline std::filesystem::path from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

inline std::string to_utf8(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

}  // namespace svkt::detail::fsu
