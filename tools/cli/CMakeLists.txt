# svkt command line tool: discover / capture / convert / info / gen
add_executable(svkt_cli main.cpp gen.cpp)
set_target_properties(svkt_cli PROPERTIES OUTPUT_NAME svkt)
target_link_libraries(svkt_cli PRIVATE svkt::reader)
if(WIN32)
  target_compile_definitions(svkt_cli PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
svkt_set_warnings(svkt_cli)
