# Overhead micro-benchmarks (not run by ctest): svkt_bench [--quick] [--threads N]
add_executable(svkt_bench bench.cpp)
target_link_libraries(svkt_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_bench)

# Chunk-switch latency while the pool lock holder is descheduled (not run by ctest):
# svkt_switch_latency [--writers N] [--seconds S] [--hold-ms H] [--every-ms P] [--hogs K] [--cpus C]
add_executable(svkt_switch_latency switch_latency.cpp)
target_link_libraries(svkt_switch_latency PRIVATE svkt::internal)
svkt_set_warnings(svkt_switch_latency)
