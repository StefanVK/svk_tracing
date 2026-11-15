# Tests of the instrumentation library (doctest). Each executable initializes the library at
# most once with its own configuration (the library state is process-global).

function(svkt_client_test name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE svkt::internal doctest::doctest)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  svkt_set_warnings(${name})
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

svkt_client_test(svkt_client_unit_tests test_unit.cpp)
svkt_client_test(svkt_client_api_tests test_api.cpp test_compile_levels.cpp test_disabled.cpp)
set_source_files_properties(test_compile_levels.cpp PROPERTIES COMPILE_DEFINITIONS "SVKT_MIN_COMPILE_LEVEL=2")
set_source_files_properties(test_disabled.cpp PROPERTIES COMPILE_DEFINITIONS "SVKT_ENABLED=0")
svkt_client_test(svkt_client_tier_tests test_tiers.cpp)
svkt_client_test(svkt_client_noalloc_tests test_noalloc.cpp)
svkt_client_test(svkt_client_server_tests test_server.cpp)
set_tests_properties(svkt_client_server_tests PROPERTIES TIMEOUT 600)
svkt_client_test(svkt_client_coro_tests test_coro.cpp)
# C API: the scenario is compiled as C (test_c_api.c); the C++ driver decodes its output.
svkt_client_test(svkt_client_c_api_tests test_c_api_main.cpp test_c_api.c)
if(MSVC)
  set_source_files_properties(test_c_api.c PROPERTIES COMPILE_OPTIONS "/W4")
else()
  set_source_files_properties(test_c_api.c PROPERTIES COMPILE_OPTIONS "-std=c99")
endif()

# Streaming throughput / overhead benchmark with a live consumer (not run by ctest).
add_executable(svkt_stream_bench stream_bench.cpp)
target_link_libraries(svkt_stream_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_stream_bench)
