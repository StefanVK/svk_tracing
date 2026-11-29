# Reader library tests (GoogleTest) + CLI smoke test. The sources are listed in name order: GoogleTest runs the
# tests in the order they register, file by file in link order (the order doctest ran them in before).
add_executable(svkt_reader_tests
  test_cli_output.cpp
  test_clock_lod.cpp
  test_connection.cpp
  test_decoder.cpp
  test_discovery.cpp
  test_export.cpp
  test_flow_eviction.cpp
  test_hardening.cpp
  test_histogram.cpp
  test_main.cpp
  test_model.cpp
  test_model_r3.cpp
  test_model_r4.cpp
  test_model_r5.cpp
  test_related.cpp
  test_severity.cpp
  test_ssh.cpp
)

# A stand-in for the ssh client (relays a port / runs the "remote" command with the local shell), so the ssh
# tunnel and the remote listing are tested without an SSH server.
find_package(Threads REQUIRED)
add_executable(svkt_fake_ssh fake_ssh.cpp)
target_link_libraries(svkt_fake_ssh PRIVATE Threads::Threads)
target_compile_features(svkt_fake_ssh PRIVATE cxx_std_20)
if(WIN32)
  target_link_libraries(svkt_fake_ssh PRIVATE ws2_32)
  target_compile_definitions(svkt_fake_ssh PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
svkt_set_warnings(svkt_fake_ssh)
target_compile_definitions(svkt_reader_tests PRIVATE SVKT_FAKE_SSH_PATH="$<TARGET_FILE:svkt_fake_ssh>")
add_dependencies(svkt_reader_tests svkt_fake_ssh)
target_link_libraries(svkt_reader_tests PRIVATE svkt::reader GTest::gtest_main)
# builder.hpp lives here; net.hpp (internal socket helpers) is used by the mock producer.
target_include_directories(svkt_reader_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src/reader/src
                                                     ${PROJECT_SOURCE_DIR}/tests/common)
if(WIN32)
  target_link_libraries(svkt_reader_tests PRIVATE ws2_32)
  target_compile_definitions(svkt_reader_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
svkt_set_warnings(svkt_reader_tests)
add_test(NAME reader_tests COMMAND svkt_reader_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(reader_tests PROPERTIES TIMEOUT 300)
# Wall-clock gates (SVKT_PERF_EXPECT_*, ../client/perf_gate.hpp): the suites named *Perf again with the gates on,
# serial and labelled perf, as svkt_client_perf_test does for the client tests.
add_test(NAME reader_tests_perf COMMAND svkt_reader_tests --gtest_filter=*Perf.* WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(reader_tests_perf PROPERTIES TIMEOUT 300 LABELS perf RUN_SERIAL TRUE ENVIRONMENT "SVKT_PERF_GATES=1")

if(TARGET svkt_cli)
  # End-to-end CLI tests (capture against the in-test mock producer) need the svkt binary.
  target_compile_definitions(svkt_reader_tests PRIVATE SVKT_CLI_PATH="$<TARGET_FILE:svkt_cli>")
  add_dependencies(svkt_reader_tests svkt_cli)
  add_test(NAME reader_cli_smoke
    COMMAND ${CMAKE_COMMAND} -DSVKT=$<TARGET_FILE:svkt_cli> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli_smoke
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_smoke.cmake)
  set_tests_properties(reader_cli_smoke PROPERTIES TIMEOUT 300)
endif()
