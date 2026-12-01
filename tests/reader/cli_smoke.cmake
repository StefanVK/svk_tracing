# CLI smoke test: svkt gen -> info -> convert (JSON and re-saved .svkt) -> info.
# Invoked as: cmake -DSVKT=<path to svkt> -DWORK=<dir> -DVERSION=<project version> -P cli_smoke.cmake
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
# gen marks some zones as errors and some instants as warnings: per-stream counts and per-track counts.
if(NOT o MATCHES "  severity: [1-9][0-9]* warnings, [1-9][0-9]* errors" OR NOT o MATCHES " warnings [0-9]+ errors [0-9]+")
  message(FATAL_ERROR "info output lacks the severity counts:\n${o}")
endif()

# --severity lists warnings / errors (a marker per line), at most --limit of them.
run_svkt(o info "${WORK}/gen.svkt" --severity error --limit 3)
if(NOT o MATCHES "errors \\(severity >= error\\): [0-9]+ \\(first 3 listed\\)")
  message(FATAL_ERROR "info --severity error lacks its header:\n${o}")
endif()
string(REGEX MATCHALL "\n  E +\\+[^\n]* zone " elines "${o}")
list(LENGTH elines n_elines)
if(NOT n_elines EQUAL 3 OR o MATCHES "\n  W ")
  message(FATAL_ERROR "info --severity error --limit 3 listed ${n_elines} error zones:\n${o}")
endif()
run_svkt(o info "${WORK}/gen.svkt" --severity warning --limit 100000)
if(NOT o MATCHES "\n  W +\\+[^\n]* instant " OR NOT o MATCHES "\n  E ")
  message(FATAL_ERROR "info --severity warning lists no warnings and errors:\n${o}")
endif()
foreach(bad info "" ERROR)
  execute_process(COMMAND "${SVKT}" info "${WORK}/gen.svkt" --severity ${bad}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 240)
  if(NOT rc EQUAL 2)
    message(FATAL_ERROR "info --severity '${bad}' exited ${rc}, expected 2:\n${out}${err}")
  endif()
endforeach()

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
# ... and the same severity counts.
string(REGEX MATCHALL "severity: [0-9]+ warnings, [0-9]+ errors" s1 "${o1}")
string(REGEX MATCHALL "severity: [0-9]+ warnings, [0-9]+ errors" s2 "${o2}")
if(NOT s1 OR NOT s1 STREQUAL s2)
  message(FATAL_ERROR "re-saved file lost severities:\n${s1}\nvs\n${s2}")
endif()
# The Chrome JSON cat carries the severity (PROTOCOL 9).
file(STRINGS "${WORK}/gen.json" err_lines REGEX "\"cat\":\"[a-z]+,error\"" LIMIT_COUNT 1)
file(STRINGS "${WORK}/gen.json" warn_lines REGEX "\"cat\":\"normal,warning\"" LIMIT_COUNT 1)
if(NOT err_lines OR NOT warn_lines)
  message(FATAL_ERROR "JSON export lacks the severity cat suffixes")
endif()
message(STATUS "cli smoke ok: ${z1}")

# A .svkt suffix in any case selects the native format (not Chrome JSON).
run_svkt(o convert "${WORK}/gen.svkt" -o "${WORK}/upper.SVKT")
# HEX: file(READ ... LIMIT n) without HEX reads line-wise and appends "\n" when the line goes on past n bytes, so the
# result depends on where the first 0x0a byte of the binary data falls (and on Windows, which reads in text mode, a
# 0x1a byte before it ends the read: the platforms gave different results for the same check).
file(READ "${WORK}/upper.SVKT" head LIMIT 8 HEX)
if(NOT head STREQUAL "53564b5446494c45")  # "SVKTFILE"
  message(FATAL_ERROR "convert -o upper.SVKT did not write a .svkt file: ${head}")
endif()
# Saving over the loaded file: the finished file source must not keep it open (Windows: deny-write).
file(COPY_FILE "${WORK}/upper.SVKT" "${WORK}/same.svkt")
run_svkt(o convert "${WORK}/same.svkt" -o "${WORK}/same.svkt")
run_svkt(o info "${WORK}/same.svkt")
# (an existing file is replaced through a temporary file next to it, which must not be left behind)
file(GLOB leftovers "${WORK}/*.tmp")
if(leftovers)
  message(FATAL_ERROR "convert left temporary files: ${leftovers}")
endif()
# A write that fails part-way (here: the file size limit, EFBIG) leaves an existing output, even the input itself,
# as it was, and removes a new one: it was truncated and left half-written before.
if(UNIX)
  file(SHA256 "${WORK}/same.svkt" same_hash)
  foreach(dst same.svkt failed.json)
    execute_process(COMMAND sh -c "trap '' XFSZ; ulimit -f 64; exec \"$0\" convert \"$1\" -o \"$2\""
                            "${SVKT}" "${WORK}/same.svkt" "${WORK}/${dst}"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 240)
    if(rc EQUAL 0)
      message(FATAL_ERROR "convert -o ${dst} under a 32 KiB file size limit succeeded:\n${out}${err}")
    endif()
  endforeach()
  file(SHA256 "${WORK}/same.svkt" same_hash2)
  if(NOT same_hash STREQUAL same_hash2)
    message(FATAL_ERROR "a failed in-place convert changed the input")
  endif()
  file(GLOB leftovers "${WORK}/*.tmp")
  if(EXISTS "${WORK}/failed.json" OR leftovers)
    message(FATAL_ERROR "a failed convert left files behind: ${WORK}/failed.json ${leftovers}")
  endif()
endif()

# Help: "svkt --help" and "svkt <command> --help" print the usage and exit 0.
foreach(args "--help" "help" "info;--help" "capture;-h" "gen;--zones;5;--help" "convert;--help")
  execute_process(COMMAND "${SVKT}" ${args} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
  if(NOT rc EQUAL 0 OR NOT out MATCHES "usage:")
    message(FATAL_ERROR "svkt ${args} exited ${rc}:\n${out}${err}")
  endif()
endforeach()
# Version: "svkt --version" and "svkt version" print the project version (CMake's project(VERSION)).
foreach(args "--version" "version")
  execute_process(COMMAND "${SVKT}" ${args} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
  string(STRIP "${out}" out)  # (\r\n on Windows)
  if(NOT rc EQUAL 0 OR NOT out STREQUAL "svkt ${VERSION}")
    message(FATAL_ERROR "svkt ${args} exited ${rc}, expected 'svkt ${VERSION}':\n${out}${err}")
  endif()
endforeach()
# Usage errors exit 2.
execute_process(COMMAND "${SVKT}" info RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET TIMEOUT 60)
if(NOT rc EQUAL 2)
  message(FATAL_ERROR "svkt info without a file exited ${rc}, expected 2")
endif()

# Whole numbers only: NaN, fractions, negative values and overflowing --queue-mb are usage errors.
foreach(args "gen;-o;${WORK}/bad.svkt;--zones;nan" "gen;-o;${WORK}/bad.svkt;--zones;1.5"
             "gen;-o;${WORK}/bad.svkt;--seed;nan" "gen;-o;${WORK}/bad.svkt;--zones;-1"
             "gen;-o;${WORK}/bad.svkt;--zones;inf")
  execute_process(COMMAND "${SVKT}" ${args} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
  if(NOT rc EQUAL 2)
    message(FATAL_ERROR "svkt ${args} exited ${rc}, expected 2:\n${out}${err}")
  endif()
endforeach()
if(EXISTS "${WORK}/bad.svkt")
  message(FATAL_ERROR "a rejected gen command wrote its output")
endif()

# capture validates its arguments before it touches the output, and keeps an existing file when it gets no data.
file(COPY_FILE "${WORK}/upper.SVKT" "${WORK}/keep.svkt")
file(SIZE "${WORK}/keep.svkt" keep_size)
foreach(args "127.0.0.1:99999;-o;${WORK}/keep.svkt" "127.0.0.1:1;-o;${WORK}/keep.svkt;--queue-mb;1e15"
             "127.0.0.1:1;-o;${WORK}/keep.svkt;--queue-mb;nan")
  execute_process(COMMAND "${SVKT}" capture ${args} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
                  TIMEOUT 60)
  if(NOT rc EQUAL 2)
    message(FATAL_ERROR "svkt capture ${args} exited ${rc}, expected 2:\n${out}${err}")
  endif()
endforeach()
# Port 1 on loopback: nobody listens, the connection is refused; the capture ends with no data.
execute_process(COMMAND "${SVKT}" capture 127.0.0.1:1 -o "${WORK}/keep.svkt" --seconds 1
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
if(rc EQUAL 0 OR NOT err MATCHES "left unchanged")
  message(FATAL_ERROR "capture without data exited ${rc}:\n${out}${err}")
endif()
file(SIZE "${WORK}/keep.svkt" keep_size2)
if(NOT keep_size EQUAL keep_size2)
  message(FATAL_ERROR "capture without data changed the existing output (${keep_size} -> ${keep_size2} bytes)")
endif()
message(STATUS "cli smoke: argument checks ok")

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
