# SVKT example applications (public API only).
function(svkt_example name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE svkt::svkt)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  if(WIN32)
    target_link_libraries(${name} PRIVATE ws2_32)
    target_compile_definitions(${name} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
  endif()
  svkt_set_warnings(${name})
endfunction()

svkt_example(svkt_example_minimal minimal.cpp)
svkt_example(svkt_example_cv_pipeline cv_pipeline.cpp)
svkt_example(svkt_example_coroutines coroutines.cpp)
svkt_example(svkt_example_multi_process multi_process.cpp)
svkt_example(svkt_example_quickstart quickstart.cpp)
svkt_example(svkt_example_async_pipeline async_pipeline.cpp)
svkt_example(svkt_example_commands commands.cpp)
svkt_example(svkt_example_load_gen load_gen.cpp)

# Smoke tests: short runs, loopback only, no discovery, ephemeral ports, a saved trace each.
if(SVKT_BUILD_TESTS)
  set(_out ${CMAKE_CURRENT_BINARY_DIR}/smoke)
  file(MAKE_DIRECTORY ${_out})
  set(_common --seconds 2 --port 0 --bind 127.0.0.1 --no-discovery)
  add_test(NAME svkt_example_cv_pipeline_smoke
           COMMAND svkt_example_cv_pipeline ${_common} --save ${_out}/cv_pipeline.svkt)
  add_test(NAME svkt_example_coroutines_smoke
           COMMAND svkt_example_coroutines ${_common} --save ${_out}/coroutines.json)
  add_test(NAME svkt_example_multi_process_smoke
           COMMAND svkt_example_multi_process ${_common} --children 2 --save ${_out}/multi)
  add_test(NAME svkt_example_quickstart_smoke
           COMMAND svkt_example_quickstart ${_common} --save ${_out}/quickstart.svkt)
  add_test(NAME svkt_example_async_pipeline_smoke
           COMMAND svkt_example_async_pipeline ${_common} --save ${_out}/async_pipeline.svkt)
  add_test(NAME svkt_example_commands_smoke
           COMMAND svkt_example_commands ${_common} --save ${_out}/commands.svkt)
  add_test(NAME svkt_example_load_gen_smoke
           COMMAND svkt_example_load_gen ${_common} --rate 20000 --save ${_out}/load_gen.svkt)
  set_tests_properties(svkt_example_cv_pipeline_smoke svkt_example_coroutines_smoke svkt_example_multi_process_smoke
                       svkt_example_quickstart_smoke svkt_example_async_pipeline_smoke svkt_example_commands_smoke
                       svkt_example_load_gen_smoke
                       PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION "saved ")
  # The README's first example takes no options: it listens on the default port (probing the next ones
  # when that is taken) and must leave run.svkt in its working directory.
  add_test(NAME svkt_example_minimal_smoke
           COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:svkt_example_minimal> -DDIR=${_out}/minimal
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/check_minimal.cmake)
  set_tests_properties(svkt_example_minimal_smoke PROPERTIES TIMEOUT 60)
  # Every waker flow the coroutines example begins on a fiber must end (no dangling arrows).
  find_package(Python3 3.8 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    set_tests_properties(svkt_example_coroutines_smoke PROPERTIES FIXTURES_SETUP svkt_coroutines_json)
    add_test(NAME svkt_example_coroutines_flows
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_coroutines_flows.py ${_out}/coroutines.json)
    set_tests_properties(svkt_example_coroutines_flows PROPERTIES TIMEOUT 60 FIXTURES_REQUIRED svkt_coroutines_json)
  endif()
endif()
