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
  c_api.cpp        # include/svkt/svkt_c.h
)
add_library(svkt::svkt ALIAS svkt)

target_include_directories(svkt
  PUBLIC  ${PROJECT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(svkt PUBLIC svkt::protocol Threads::Threads)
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
target_link_libraries(svkt_internal INTERFACE svkt)
add_library(svkt::internal ALIAS svkt_internal)
