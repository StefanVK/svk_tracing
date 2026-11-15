# CLI smoke test: svkt gen -> info -> convert (JSON and re-saved .svkt) -> info.
# Invoked as: cmake -DSVKT=<path to svkt> -DWORK=<dir> -P cli_smoke.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run_svkt out_var)
  execute_process(COMMAND "${SVKT}" ${ARGN}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 240)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "svkt ${ARGN} failed (${rc}):\n${out}\n${err}")
  endif()
  set(${out_var} "${out}${err}" PARENT_SCOPE)
endfunction()

run_svkt(o gen -o "${WORK}/gen.svkt" --zones 200000 --streams 3 --threads 4 --fibers 2 --quiet)
if(NOT o MATCHES "wrote .*gen.svkt")
  message(FATAL_ERROR "unexpected gen output: ${o}")
endif()

run_svkt(o info "${WORK}/gen.svkt" --tracks)
foreach(expect "stream 0: camera_pipeline" "stream 1: inference_server" "stream 2: recorder"
               "alignment: " "flow points:" "fiber" "duplicates 0" "malformed 0")
  string(FIND "${o}" "${expect}" pos)
  if(pos EQUAL -1)
    message(FATAL_ERROR "info output lacks '${expect}':\n${o}")
  endif()
endforeach()
string(REGEX MATCH "([0-9]+) zones\n" m "${o}")

# --budget-mb: fractional MiB are a budget (not silently 0 = none); values whose byte count does not fit size_t are
# rejected instead of wrapping to a tiny budget.
run_svkt(o info "${WORK}/gen.svkt" --budget-mb 0.5)
if(NOT o MATCHES "after eviction to the 0.5 MiB budget")
  message(FATAL_ERROR "info --budget-mb 0.5 did not apply the budget:\n${o}")
endif()
foreach(bad 17592186044416 1e300 -1 nan 1e-9)
  execute_process(COMMAND "${SVKT}" info "${WORK}/gen.svkt" --budget-mb ${bad}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 240)
  if(rc EQUAL 0)
    message(FATAL_ERROR "info --budget-mb ${bad} was accepted:\n${out}${err}")
  endif()
endforeach()

run_svkt(o convert "${WORK}/gen.svkt" -o "${WORK}/gen.json")
file(SIZE "${WORK}/gen.json" json_size)
if(json_size LESS 1000000)
  message(FATAL_ERROR "JSON export suspiciously small: ${json_size}")
endif()
file(READ "${WORK}/gen.json" head LIMIT 32)
if(NOT head MATCHES "^{\"traceEvents\":\\[")  # \\[ : the regex must see \[ (CMake 4 rejects a bare [)
  message(FATAL_ERROR "JSON export does not start with traceEvents: ${head}")
endif()

run_svkt(o convert "${WORK}/gen.svkt" -o "${WORK}/resaved.svkt")
run_svkt(o2 info "${WORK}/resaved.svkt")
run_svkt(o1 info "${WORK}/gen.svkt")
# The re-saved file must describe the same data (zone totals per stream).
string(REGEX MATCHALL "zones [0-9]+, overflow [0-9]+" z1 "${o1}")
string(REGEX MATCHALL "zones [0-9]+, overflow [0-9]+" z2 "${o2}")
if(NOT z1 STREQUAL z2)
  message(FATAL_ERROR "re-saved file differs:\n${z1}\nvs\n${z2}")
endif()
message(STATUS "cli smoke ok: ${z1}")

# Non-ASCII paths (Windows: arguments must reach open_file_utf8 as UTF-8, not in the ANSI code page).
set(u8dir "${WORK}/Prüfstand Ж中")
file(MAKE_DIRECTORY "${u8dir}")
run_svkt(o gen -o "${u8dir}/Übung.svkt" --zones 2000 --streams 1 --threads 1 --quiet)
if(NOT EXISTS "${u8dir}/Übung.svkt")
  message(FATAL_ERROR "gen did not create the non-ASCII path: ${o}")
endif()
run_svkt(o info "${u8dir}/Übung.svkt")
run_svkt(o convert "${u8dir}/Übung.svkt" -o "${u8dir}/Ausgabe.json")
if(NOT EXISTS "${u8dir}/Ausgabe.json")
  message(FATAL_ERROR "convert did not write to the non-ASCII directory: ${o}")
endif()
message(STATUS "cli smoke: non-ASCII paths ok")
