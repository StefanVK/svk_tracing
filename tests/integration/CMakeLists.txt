# Cross-component integration tests (DESIGN: tests/integration). Each scenario of run_integration.py is one ctest
# test. They need Python 3 (driver, JSON validation, the Python producer) plus the CLI, the C++ examples and the
# reader-based checker; the viewer scenario additionally needs svkt_viewer (and xvfb-run on headless Linux).
# Everything binds 127.0.0.1 with ephemeral ports; discovery is disabled.

add_executable(svkt_integration_check check.cpp)
target_link_libraries(svkt_integration_check PRIVATE svkt::reader)
if(WIN32)
  target_compile_definitions(svkt_integration_check PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
svkt_set_warnings(svkt_integration_check)

# Both libraries in one program: they contain the same objects (src/common/svkt/auth.cpp, vendored Monocypher); the
# linker takes them from one archive. Once with each library first on the link line.
add_executable(svkt_link_both_client_first link_both.cpp)
target_link_libraries(svkt_link_both_client_first PRIVATE svkt::svkt svkt::reader)
add_executable(svkt_link_both_reader_first link_both.cpp)
target_link_libraries(svkt_link_both_reader_first PRIVATE svkt::reader svkt::svkt)
foreach(t svkt_link_both_client_first svkt_link_both_reader_first)
  if(WIN32)
    target_compile_definitions(${t} PRIVATE NOMINMAX)
  endif()
  svkt_set_warnings(${t})
  add_test(NAME ${t} COMMAND ${t})
  set_tests_properties(${t} PROPERTIES TIMEOUT 60 LABELS integration)
endforeach()

# Embedding (docs/USER_GUIDE.md "Using SVKT in your project"): add_subdirectory builds only the libraries, downloads
# nothing and leaves the parent's build type, output directories and compile_commands.json alone;
# a C and a C++ program then build and link against svkt::svkt (same compilers and compiler launcher
# as this build).
add_test(NAME integration_embed_add_subdirectory
         COMMAND ${CMAKE_COMMAND}
                 -DSVKT_SOURCE_DIR=${svkt_SOURCE_DIR}
                 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/embed_check
                 -DGENERATOR=${CMAKE_GENERATOR}
                 -DPLATFORM=${CMAKE_GENERATOR_PLATFORM}
                 -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
                 -DCONFIG=$<CONFIG>
                 -DC_COMPILER=${CMAKE_C_COMPILER}
                 -DCXX_COMPILER=${CMAKE_CXX_COMPILER}
                 -DC_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}
                 -DCXX_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/embed/run_embed_check.cmake)
set_tests_properties(integration_embed_add_subdirectory PROPERTIES TIMEOUT 300 LABELS integration
                     PASS_REGULAR_EXPRESSION "SVKT embedding check passed")

find_package(Python3 3.8 COMPONENTS Interpreter)
if(NOT Python3_Interpreter_FOUND)
  message(WARNING "SVKT integration tests need Python 3.8+; not registered")
  return()
endif()
foreach(t svkt_cli svkt_example_cv_pipeline svkt_example_multi_process svkt_example_coroutines)
  if(NOT TARGET ${t})
    message(WARNING "SVKT integration tests need target ${t} (tools + examples); not registered")
    return()
  endif()
endforeach()

set(_work ${CMAKE_CURRENT_BINARY_DIR}/work)
set(_fixture ${_work}/mp_capture_fixture.svkt)
set(_args
  --work ${_work}
  --svkt $<TARGET_FILE:svkt_cli>
  --check $<TARGET_FILE:svkt_integration_check>
  --cv $<TARGET_FILE:svkt_example_cv_pipeline>
  --mp $<TARGET_FILE:svkt_example_multi_process>
  --coro $<TARGET_FILE:svkt_example_coroutines>
  --python-src ${PROJECT_SOURCE_DIR}/python
  --fixture ${_fixture})
if(TARGET svkt_viewer)
  list(APPEND _args --viewer $<TARGET_FILE:svkt_viewer>)
endif()

foreach(s cpp_capture mixed_capture saves multi_process viewer)
  add_test(NAME integration_${s}
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_integration.py ${s} ${_args})
  set_tests_properties(integration_${s} PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 LABELS integration
                       ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1;PYTHONUNBUFFERED=1")
endforeach()
# Authentication scenarios (C++ / Python producers with each method, wrong credentials, fallback): every
# `def scenario_auth...(a)` of run_integration.py is registered as integration_<name>; CMake re-runs when the script
# changes, so a scenario added there is picked up by the next build.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/run_integration.py)
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/run_integration.py _auth_defs REGEX "^def scenario_auth[a-z0-9_]*\\(")
foreach(line IN LISTS _auth_defs)
  string(REGEX REPLACE "^def scenario_(auth[a-z0-9_]*)\\(.*" "\\1" s "${line}")
  add_test(NAME integration_${s}
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_integration.py ${s} ${_args})
  set_tests_properties(integration_${s} PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 LABELS integration
                       ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1;PYTHONUNBUFFERED=1")
endforeach()
# The viewer opens the capture written by the multi_process scenario.
set_tests_properties(integration_multi_process PROPERTIES FIXTURES_SETUP svkt_mp_capture)
set_tests_properties(integration_viewer PROPERTIES FIXTURES_REQUIRED svkt_mp_capture)
