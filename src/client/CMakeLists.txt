# SVKT instrumentation library (static).
find_package(Threads REQUIRED)

add_library(svkt STATIC
  core.cpp
  clock.cpp
  platform.cpp
  snapshot.cpp
  encoder.cpp
  save.cpp
  net.cpp          # sockets (Winsock2 / BSD)
  streamer.cpp     # per-connection history + live streaming + recovery
  discovery.cpp    # multicast announcements + registry file
  server.cpp       # svkt-server / svkt-save threads (server_hook.hpp)
  coro.cpp         # fiber wake flows for include/svkt/coro.hpp
  metrics.cpp      # process metrics thread ("sys.*" counters)
  c_api.cpp        # include/svkt/svkt_c.h
  # Shared with svkt_reader: authentication helpers and the vendored Monocypher objects (third_party/monocypher)
  ${PROJECT_SOURCE_DIR}/src/common/svkt/auth.cpp
  $<TARGET_OBJECTS:svkt_monocypher>
)
add_library(svkt::svkt ALIAS svkt)
# monocypher.h for auth.cpp (SYSTEM: its declarations are not ours to warn about)
target_include_directories(svkt SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/monocypher)

# GCC 11's SLP vectorizer packs general-purpose values of the inlined hot path (zone begin/end,
# record header words, chunk bookkeeping) into XMM vector stores in core.cpp, which made a named
# zone with two args ~30% slower (pinned, Ryzen 5 3600: 45-51 ns -> 34 ns without it; static zones
# unchanged). GCC 12 does not do this, and there the flag costs ~3 ns on the same zone, so it is
# limited to GCC < 12. MSVC is not affected. Per file, not `#pragma GCC optimize`: the
# always_inline helpers of core.hpp must keep matching options.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
  set_source_files_properties(core.cpp PROPERTIES COMPILE_OPTIONS "-fno-tree-slp-vectorize")
endif()

target_include_directories(svkt
  PUBLIC  ${PROJECT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# svkt::protocol (src/common) is PRIVATE: no public header includes it, so it is not part of what users of
# svkt::svkt can include (include/svkt is).
target_link_libraries(svkt PRIVATE svkt::protocol PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(svkt PUBLIC ws2_32 advapi32)
  target_compile_definitions(svkt PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_compile_features(svkt PUBLIC cxx_std_20)
svkt_set_warnings(svkt)

# Internal headers (core.hpp, snapshot.hpp, encoder.hpp, server.hpp, net.hpp, ...) for tests,
# tools and benchmarks.
add_library(svkt_internal INTERFACE)
target_include_directories(svkt_internal INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(svkt_internal INTERFACE svkt svkt::protocol)  # encoder.hpp, record.hpp include protocol.hpp
add_library(svkt::internal ALIAS svkt_internal)
