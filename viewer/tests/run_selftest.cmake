# Runs `svkt_viewer --selftest` with a small data set. Needs an OpenGL context:
#   * Windows / macOS: the desktop session.
#   * Linux: $DISPLAY if set, otherwise xvfb-run (software GL). Without either the test is reported as skipped.
# Usage: cmake -DVIEWER=<path> -DWORK=<dir> -P run_selftest.cmake
if(NOT VIEWER)
  message(FATAL_ERROR "VIEWER not set")
endif()
file(MAKE_DIRECTORY ${WORK})
set(args --selftest --zones 300000 --frames 200)
set(cmd ${VIEWER} ${args})
if(UNIX AND NOT APPLE AND "$ENV{DISPLAY}" STREQUAL "")
  find_program(XVFB_RUN xvfb-run)
  if(NOT XVFB_RUN)
    message("SVKT_SELFTEST_SKIPPED: no DISPLAY and no xvfb-run")
    return()
  endif()
  set(cmd ${XVFB_RUN} -a -s "-screen 0 1920x1080x24" ${VIEWER} ${args})
endif()
# Under AddressSanitizer: no leak check for this process. The GL driver (Mesa, dlclose'd at exit) and X11 leak at
# exit and LeakSanitizer cannot attribute those allocations ("<unknown module>"), so suppressions cannot target
# them. SVKT's own code (App, Timeline, model) is leak-checked by viewer_tests, which runs it headless. Every other
# ASan check stays on, and the caller's ASAN_OPTIONS are kept (the last occurrence of a flag wins).
set(ENV{ASAN_OPTIONS} "$ENV{ASAN_OPTIONS}:detect_leaks=0")
execute_process(COMMAND ${cmd} WORKING_DIRECTORY ${WORK} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 500)
message("${out}")
if(err)
  message("${err}")
endif()
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "svkt_viewer --selftest failed (${rc})")
endif()
if(NOT out MATCHES "selftest: PASS")
  message(FATAL_ERROR "selftest did not report PASS")
endif()
