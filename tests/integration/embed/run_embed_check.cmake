# ctest driver: configures tests/integration/embed (an application embedding SVKT via
# add_subdirectory) in a fresh build directory with downloads disabled.
# Inputs: SVKT_SOURCE_DIR, WORK_DIR, GENERATOR, [PLATFORM], [MAKE_PROGRAM].
file(REMOVE_RECURSE "${WORK_DIR}")
set(_args -S "${CMAKE_CURRENT_LIST_DIR}" -B "${WORK_DIR}" -G "${GENERATOR}"
    "-DSVKT_SOURCE_DIR=${SVKT_SOURCE_DIR}" -DFETCHCONTENT_FULLY_DISCONNECTED=ON)
if(PLATFORM)
  list(APPEND _args -A "${PLATFORM}")
endif()
if(MAKE_PROGRAM)
  list(APPEND _args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" ${_args} RESULT_VARIABLE _rc TIMEOUT 240)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "embedding configure failed (${_rc})")
endif()
