// The version header (include/svkt/version.h) against the CMake project version, and the version strings
// the library writes into a save (Hello.client_library) and a Chrome export (otherData.producer).
#include <gtest/gtest.h>

#include "json_check.hpp"
#include "test_common.hpp"

#include <svkt/svkt.hpp>
#include <svkt/svkt_c.h>
#include <svkt/version.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#ifndef SVKT_TEST_PROJECT_VERSION
#error "tests/client/CMakeLists.txt passes SVKT_TEST_PROJECT_VERSION (PROJECT_VERSION)"
#endif

using namespace svkt_test;

// (the macros expand to the same expression: that is what this checks)
// NOLINTNEXTLINE(misc-redundant-expression)
static_assert(SVKT_VERSION == SVKT_VERSION_NUMBER(SVKT_VERSION_MAJOR, SVKT_VERSION_MINOR, SVKT_VERSION_PATCH));
static_assert(SVKT_VERSION_NUMBER(0, 2, 0) > SVKT_VERSION_NUMBER(0, 1, 999));
static_assert(SVKT_VERSION_NUMBER(1, 0, 0) > SVKT_VERSION_NUMBER(0, 999, 999));
static_assert(SVKT_VERSION_MINOR < 1000 && SVKT_VERSION_PATCH < 1000);

// version.h agrees with the CMake project version
TEST(Version, VersionHAgreesWithTheCMakeProjectVersion) {
    const std::string header = SVKT_VERSION_STRING;
    const std::string project = SVKT_TEST_PROJECT_VERSION;
    SCOPED_TRACE(::testing::Message() << "include/svkt/version.h says " << header << ", CMakeLists.txt project() says "
                                      << project);
    EXPECT_EQ(header, project);
    const std::string parts = std::to_string(SVKT_VERSION_MAJOR) + "." + std::to_string(SVKT_VERSION_MINOR) + "." +
                              std::to_string(SVKT_VERSION_PATCH);
    EXPECT_EQ(parts, header);
}

// the library writes its version into saves and Chrome exports
TEST(Version, TheLibraryWritesItsVersionIntoSavesAndChromeExports) {
    svkt::Config c = test_config();
    c.process_name = "svkt_version_test";
    c.tiers = {{4ull << 20, svkt::Level::Detail}};
    ASSERT_TRUE(svkt::init(c));
    {
        SVKT_ZONE("version_zone");
    }

    const std::string expected = std::string("svkt-cpp ") + SVKT_VERSION_STRING;
    File f = save_and_load("version.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    ASSERT_TRUE(f.has_hello);
    EXPECT_EQ(f.hello.lib, expected);

    const std::string json_path = temp_path("version.json");
    ASSERT_TRUE(svkt::export_chrome_json(json_path.c_str()));
    const std::vector<uint8_t> bytes = read_file(json_path);
    const std::string text(bytes.begin(), bytes.end());
    json::Value v;
    std::string err;
    ASSERT_TRUE(json::parse(text, v, err)) << err;
    const json::Value* other = v.get("otherData");
    ASSERT_TRUE(other);
    EXPECT_EQ(other->s("producer"), expected);
    std::error_code ec;
    std::filesystem::remove(json_path, ec);

    EXPECT_EQ(svkt_c_api_version(), SVKT_C_API_VERSION);
    EXPECT_EQ(SVKT_C_API_VERSION, 5);  // 5: authentication of consumers (svkt_config.auth_*)
    svkt::shutdown();
}
