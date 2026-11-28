# ctest driver: configures tests/integration/embed (an application embedding SVKT via
# add_subdirectory) in a fresh build directory with downloads disabled, then builds and links its
# two programs against svkt::svkt (C API from C, C++ API from C++). They are not run.
# Inputs: SVKT_SOURCE_DIR, WORK_DIR, GENERATOR, [PLATFORM], [MAKE_PROGRAM], [CONFIG],
#         [C_COMPILER], [CXX_COMPILER], [C_LAUNCHER], [CXX_LAUNCHER] (those of the build running the test).
file(REMOVE_RECURSE "${WORK_DIR}")
set(_args -S "${CMAKE_CURRENT_LIST_DIR}" -B "${WORK_DIR}" -G "${GENERATOR}"
    "-DSVKT_SOURCE_DIR=${SVKT_SOURCE_DIR}" -DFETCHCONTENT_FULLY_DISCONNECTED=ON)
if(PLATFORM)
  list(APPEND _args -A "${PLATFORM}")
endif()
if(MAKE_PROGRAM)
  list(APPEND _args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()
if(NOT GENERATOR MATCHES "^Visual Studio")  # (Visual Studio picks its own compiler)
  foreach(_lang C CXX)
    if(${_lang}_COMPILER)
      list(APPEND _args "-DCMAKE_${_lang}_COMPILER=${${_lang}_COMPILER}")
    endif()
  endforeach()
endif()
foreach(_lang C CXX)
  if(${_lang}_LAUNCHER)
    list(APPEND _args "-DCMAKE_${_lang}_COMPILER_LAUNCHER=${${_lang}_LAUNCHER}")
  endif()
endforeach()
execute_process(COMMAND "${CMAKE_COMMAND}" ${_args} RESULT_VARIABLE _rc TIMEOUT 240)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "embedding configure failed (${_rc})")
endif()

# Only the two programs and what they link (the libraries), not the opted-in CLI. Two jobs: ctest
# runs this next to the other tests.
set(_build --build "${WORK_DIR}" --target embed_app embed_app_cxx --parallel 2)
if(CONFIG)
  list(APPEND _build --config "${CONFIG}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" ${_build} RESULT_VARIABLE _rc TIMEOUT 280)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "embedding build failed (${_rc})")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")  # (a library build: no need to keep it)
message(STATUS "SVKT embedding check passed")
