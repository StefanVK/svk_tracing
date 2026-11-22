# Overhead micro-benchmarks (not run by ctest): svkt_bench [--quick] [--threads N]
add_executable(svkt_bench bench.cpp)
target_link_libraries(svkt_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_bench)

# Prototype chainable API (include/svkt/next.hpp) against the SVKT_* macros (not run by ctest): svkt_api_bench [--quick]
add_executable(svkt_api_bench api_bench.cpp)
target_link_libraries(svkt_api_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_api_bench)

# Chunk-switch latency while the pool lock holder is descheduled (not run by ctest):
# svkt_switch_latency [--writers N] [--seconds S] [--hold-ms H] [--every-ms P] [--hogs K] [--cpus C]
add_executable(svkt_switch_latency switch_latency.cpp)
target_link_libraries(svkt_switch_latency PRIVATE svkt::internal)
svkt_set_warnings(svkt_switch_latency)
