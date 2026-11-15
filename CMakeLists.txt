cmake_minimum_required(VERSION 3.21)
project(svkt VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Only a standalone build picks a default build type; an embedding project
# (add_subdirectory) keeps its own.
if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Everything beyond the libraries (svkt::svkt, svkt::reader) is built by default
# only in a standalone build. Embedded via add_subdirectory these default to OFF,
# so the application's configure downloads nothing (doctest, Dear ImGui and GLFW
# are fetched only for tests / the viewer) and its solution gains no extra
# projects; set any of them ON before add_subdirectory to get that component.
option(SVKT_BUILD_VIEWER   "Build the Dear ImGui viewer" ${PROJECT_IS_TOP_LEVEL})
option(SVKT_BUILD_TOOLS    "Build the svkt CLI" ${PROJECT_IS_TOP_LEVEL})
option(SVKT_BUILD_TESTS    "Build tests" ${PROJECT_IS_TOP_LEVEL})
option(SVKT_BUILD_EXAMPLES "Build examples" ${PROJECT_IS_TOP_LEVEL})
option(SVKT_BUILD_BENCH    "Build benchmarks" ${PROJECT_IS_TOP_LEVEL})
# Opt-in harnesses, never built by default (see tests/soak/README.md, tests/stress/README.md)
option(SVKT_BUILD_SOAK     "Build the CV-application soak harness (tests/soak)" OFF)
option(SVKT_BUILD_STRESS   "Build the stress / sanitizer / throughput harnesses (tests/stress)" OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

include(FetchContent)

# Common warning settings, applied per target via svkt_set_warnings(target)
function(svkt_set_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /Zc:__cplusplus /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

# Shared protocol header (header-only)
add_library(svkt_protocol INTERFACE)
target_include_directories(svkt_protocol INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src/common)
add_library(svkt::protocol ALIAS svkt_protocol)

if(SVKT_BUILD_TESTS)
  enable_testing()
  FetchContent_Declare(doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.4.12   # >= 2.4.12: older tags declare cmake_minimum_required(3.0), rejected by CMake 4
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(doctest)
endif()

# Components. Each lives in its own directory with its own CMakeLists.txt.
# Guarded by existence so the tree builds while components are under construction.
# SVKT_ONLY: optional ;-list of component dirs to build exclusively (e.g. "src/client;tests/client").
set(SVKT_ONLY "" CACHE STRING "Restrict build to these component directories (empty = all)")
macro(svkt_add_component dir)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${dir}/CMakeLists.txt)
    if(SVKT_ONLY STREQUAL "" OR "${dir}" IN_LIST SVKT_ONLY)
      add_subdirectory(${dir})
    endif()
  endif()
endmacro()

svkt_add_component(src/client)      # target svkt (alias svkt::svkt)
svkt_add_component(src/reader)      # target svkt_reader (alias svkt::reader)

if(SVKT_BUILD_TOOLS)
  svkt_add_component(tools/cli)
endif()
if(SVKT_BUILD_VIEWER)
  svkt_add_component(viewer)
endif()
if(SVKT_BUILD_EXAMPLES)
  svkt_add_component(examples)
endif()
if(SVKT_BUILD_BENCH)
  svkt_add_component(bench)
endif()
if(SVKT_BUILD_SOAK)
  svkt_add_component(tests/soak)
endif()
if(SVKT_BUILD_STRESS)
  svkt_add_component(tests/stress)
endif()
if(SVKT_BUILD_TESTS)
  svkt_add_component(tests/client)
  svkt_add_component(tests/reader)
  svkt_add_component(tests/integration)
endif()
