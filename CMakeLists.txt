cmake_minimum_required(VERSION 3.21)
# The libraries are C++ only; C is enabled below just for the tests that compile the C API as C.
project(svkt VERSION 0.1.0
  DESCRIPTION "Instrumentation tracing for C++ and Python applications, with reader, CLI and viewer"
  HOMEPAGE_URL "https://github.com/StefanVK/svk_tracing"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Global settings only in a standalone build; an embedding project (add_subdirectory) keeps its own
# build type, output directories and compile_commands.json choice.
if(PROJECT_IS_TOP_LEVEL)
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
  endif()
  if(NOT DEFINED CMAKE_EXPORT_COMPILE_COMMANDS)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  endif()
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
endif()

# Everything beyond the libraries (svkt::svkt, svkt::reader) is built by default
# only in a standalone build. Embedded via add_subdirectory these default to OFF,
# so the application's configure downloads nothing (GoogleTest, Dear ImGui and GLFW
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

include(FetchContent)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)  # extracted files get the extraction time (CMake >= 3.24)
endif()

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
  enable_language(C)  # tests/client/test_c_api.c compiles the C API as C
  # GoogleTest, pinned like the viewer's dependencies (1.17 and later need C++17). Only gtest and gtest_main:
  # no gMock, and `cmake --install` installs none of it (CMP0077: a normal variable wins over its options).
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/releases/download/v1.18.0/googletest-1.18.0.tar.gz
    URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5)
  set(BUILD_GMOCK OFF)
  set(INSTALL_GTEST OFF)
  set(gtest_force_shared_crt ON)  # MSVC: the DLL runtime (/MD), as every other target here uses
  FetchContent_MakeAvailable(googletest)
  # Its headers are system headers for the tests: warnings inside gtest's templates (a signed/unsigned
  # comparison in EXPECT_EQ(size, 1)) are not the tests' own. FetchContent's SYSTEM option needs CMake 3.25.
  foreach(svkt_gtest_target gtest gtest_main)
    get_target_property(svkt_gtest_inc ${svkt_gtest_target} INTERFACE_INCLUDE_DIRECTORIES)
    set_target_properties(${svkt_gtest_target} PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${svkt_gtest_inc}")
  endforeach()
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
