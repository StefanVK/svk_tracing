# Overhead micro-benchmarks (not run by ctest): svkt_bench [--quick] [--threads N]
add_executable(svkt_bench bench.cpp)
target_link_libraries(svkt_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_bench)

# Chunk-switch latency while the pool lock holder is descheduled (not run by ctest):
# svkt_switch_latency [--writers N] [--seconds S] [--hold-ms H] [--every-ms P] [--hogs K] [--cpus C]
add_executable(svkt_switch_latency switch_latency.cpp)
target_link_libraries(svkt_switch_latency PRIVATE svkt::internal)
svkt_set_warnings(svkt_switch_latency)

# bench_report.py (merge, report) and the tables of docs/PERFORMANCE.md generated from bench/results
if(SVKT_BUILD_TESTS)
  find_package(Python3 3.8 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME bench_report_tests
             COMMAND ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR} -p test_bench_report.py)
    set_tests_properties(bench_report_tests PROPERTIES ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endif()
endif()
