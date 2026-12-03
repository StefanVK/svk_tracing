# Tests of the instrumentation library (GoogleTest). Each executable initializes the library at
# most once with its own configuration (the library state is process-global).

function(svkt_client_test name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE svkt::internal GTest::gtest_main)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tests/common)
  svkt_set_warnings(${name})
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

# Wall-clock performance gates (SVKT_PERF_EXPECT_* in perf_gate.hpp) only fail with SVKT_PERF_GATES=1.
# <name>_perf reruns the binary's tests in the suites named *Perf (TEST(PoolPerf, ...)) with the gates on:
# label perf, never alongside another test (RUN_SERIAL), so `ctest -j N -LE perf` is the fast parallel run
# and `ctest -L perf` the opt-in performance check (after a change to hot-path or timing code). The entry
# fails when the filter selects no test (a renamed suite would otherwise drop its gates silently).
function(svkt_client_perf_test name)
  add_test(NAME ${name}_perf COMMAND ${name} --gtest_filter=*Perf.* --gtest_fail_if_no_test_selected)
  set_tests_properties(${name}_perf PROPERTIES TIMEOUT 300 LABELS perf RUN_SERIAL TRUE ENVIRONMENT "SVKT_PERF_GATES=1")
endfunction()

svkt_client_test(svkt_client_unit_tests test_unit.cpp)
svkt_client_test(svkt_client_api_tests test_api.cpp test_compile_levels.cpp test_disabled.cpp test_macro_patterns.cpp)
set_source_files_properties(test_compile_levels.cpp PROPERTIES COMPILE_DEFINITIONS "SVKT_MIN_COMPILE_LEVEL=2")
set_source_files_properties(test_disabled.cpp PROPERTIES COMPILE_DEFINITIONS "SVKT_ENABLED=0")
svkt_client_perf_test(svkt_client_unit_tests)
# Options, chained calls and compile-time payload sizes of the macros
svkt_client_test(svkt_client_chain_tests test_chain.cpp test_chain_levels.cpp test_chain_disabled.cpp)
set_source_files_properties(test_chain_levels.cpp PROPERTIES COMPILE_DEFINITIONS "SVKT_MIN_COMPILE_LEVEL=2")
set_source_files_properties(test_chain_disabled.cpp PROPERTIES COMPILE_DEFINITIONS "SVKT_ENABLED=0")
svkt_client_test(svkt_client_tier_tests test_tiers.cpp)
# Record and payload size limits with 1 MiB chunks
svkt_client_test(svkt_client_record_size_tests test_record_size.cpp)
svkt_client_test(svkt_client_pool_tests test_pool.cpp)
svkt_client_perf_test(svkt_client_pool_tests)
svkt_client_test(svkt_client_fibermeta_tests test_fibermeta.cpp)
svkt_client_perf_test(svkt_client_fibermeta_tests)
svkt_client_test(svkt_client_noalloc_tests test_noalloc.cpp)
svkt_client_test(svkt_client_server_tests test_server.cpp)
set_tests_properties(svkt_client_server_tests PROPERTIES TIMEOUT 600)
# Server bound to an address other than 0.0.0.0 / 127.0.0.1 (no registry file); empty bind address
svkt_client_test(svkt_client_bind_tests test_bind.cpp)
svkt_client_test(svkt_client_coro_tests test_coro.cpp)
svkt_client_test(svkt_client_metrics_tests test_metrics.cpp)
svkt_client_perf_test(svkt_client_metrics_tests)
# include/svkt/version.h against project(VERSION) and the version strings in saves / exports
svkt_client_test(svkt_client_version_tests test_version.cpp)
target_compile_definitions(svkt_client_version_tests PRIVATE SVKT_TEST_PROJECT_VERSION="${PROJECT_VERSION}")
# C API: the scenario is compiled as C (test_c_api.c); the C++ driver decodes its output.
svkt_client_test(svkt_client_c_api_tests test_c_api_main.cpp test_c_api.c)
if(MSVC)
  set_source_files_properties(test_c_api.c PROPERTIES COMPILE_OPTIONS "/W4")
else()
  set_source_files_properties(test_c_api.c PROPERTIES COMPILE_OPTIONS "-std=c99")
endif()

# Optional consumer authentication. Shared helpers (src/common/svkt/auth.cpp, vendored Monocypher) against the edge
# vectors that python/tests/test_ed25519.py reads too; no server.
svkt_client_test(svkt_client_auth_crypto_tests test_auth_crypto.cpp)
target_compile_definitions(svkt_client_auth_crypto_tests PRIVATE
  SVKT_TEST_ED25519_VECTORS="${PROJECT_SOURCE_DIR}/tests/common/ed25519_vectors.txt")
# The producer tests, one process per configuration (init() runs once per process): registered once their source
# exists (re-run CMake after adding one).
foreach(t auth auth_callback auth_config auth_setup)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_${t}.cpp)
    svkt_client_test(svkt_client_${t}_tests test_${t}.cpp)
  endif()
endforeach()
# AuthPerf: a non-member key attempt against a large keys file costs no curve operation per line
if(TARGET svkt_client_auth_tests)
  svkt_client_perf_test(svkt_client_auth_tests)
endif()

# Streaming throughput / overhead benchmark with a live consumer (not run by ctest).
add_executable(svkt_stream_bench stream_bench.cpp)
target_link_libraries(svkt_stream_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_stream_bench)

# Windows: process exit with the library linked into a DLL (atexit runs in DLL_PROCESS_DETACH, after the other
# threads were terminated). The test host runs itself as the child process that loads the plugin.
if(WIN32)
  add_library(svkt_test_dll_plugin SHARED test_dll_plugin.cpp)
  target_link_libraries(svkt_test_dll_plugin PRIVATE svkt::svkt)
  svkt_set_warnings(svkt_test_dll_plugin)
  add_executable(svkt_client_dll_exit_tests test_dll_exit.cpp)
  svkt_set_warnings(svkt_client_dll_exit_tests)
  add_dependencies(svkt_client_dll_exit_tests svkt_test_dll_plugin)
  target_compile_definitions(svkt_client_dll_exit_tests PRIVATE
    SVKT_TEST_PLUGIN="$<TARGET_FILE:svkt_test_dll_plugin>")
  add_test(NAME svkt_client_dll_exit_tests COMMAND svkt_client_dll_exit_tests)
  set_tests_properties(svkt_client_dll_exit_tests PROPERTIES TIMEOUT 120)
endif()
