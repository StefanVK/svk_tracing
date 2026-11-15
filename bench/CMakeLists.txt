# Overhead micro-benchmarks (not run by ctest): svkt_bench [--quick] [--threads N]
add_executable(svkt_bench bench.cpp)
target_link_libraries(svkt_bench PRIVATE svkt::internal)
svkt_set_warnings(svkt_bench)
