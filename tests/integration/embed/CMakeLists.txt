# Configured by run_embed_check.cmake (ctest integration_embed_add_subdirectory): an application
# that embeds SVKT the documented way (add_subdirectory + svkt::svkt). Run with
# FETCHCONTENT_FULLY_DISCONNECTED=ON, so any download attempt fails the configure.
cmake_minimum_required(VERSION 3.21)
project(svkt_embed_check LANGUAGES C CXX)

if(NOT SVKT_SOURCE_DIR)
  message(FATAL_ERROR "pass -DSVKT_SOURCE_DIR=<svk_tracing checkout>")
endif()
get_property(_multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
set(_bt_before "$CACHE{CMAKE_BUILD_TYPE}")

set(SVKT_BUILD_TOOLS ON)   # a component can still be opted into (needs no download)
add_subdirectory(${SVKT_SOURCE_DIR} svkt)

set(_errors "")
foreach(t svkt::svkt svkt::reader svkt_cli)
  if(NOT TARGET ${t})
    list(APPEND _errors "missing target ${t}")
  endif()
endforeach()
foreach(t svkt_viewer svkt_viewer_imgui svkt_bench svkt_example_cv_pipeline svkt_reader_tests
          svkt_integration_check svkt_stream_bench doctest doctest::doctest glfw)
  if(TARGET ${t})
    list(APPEND _errors "target ${t} built although only the libraries were asked for")
  endif()
endforeach()
if(EXISTS ${CMAKE_BINARY_DIR}/_deps)
  list(APPEND _errors "FetchContent populated ${CMAKE_BINARY_DIR}/_deps")
endif()
if(NOT _multi AND NOT "$CACHE{CMAKE_BUILD_TYPE}" STREQUAL "${_bt_before}")
  list(APPEND _errors "CMAKE_BUILD_TYPE changed from '${_bt_before}' to '$CACHE{CMAKE_BUILD_TYPE}'")
endif()

add_executable(embed_app app.c)
target_link_libraries(embed_app PRIVATE svkt::svkt)

if(_errors)
  string(REPLACE ";" "\n  " _msg "${_errors}")
  message(FATAL_ERROR "SVKT embedding check failed:\n  ${_msg}")
endif()
message(STATUS "SVKT embedding check passed")
