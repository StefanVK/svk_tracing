# svkt_reader: decoding, file I/O, live connections, discovery, trace model, Chrome export.
# No GUI dependency. Used by the viewer and the svkt CLI.
find_package(Threads REQUIRED)

add_library(svkt_reader STATIC
  src/platform.cpp
  src/decoder.cpp
  src/file.cpp
  src/clock.cpp
  src/series.cpp
  src/connection.cpp
  src/keys.cpp
  src/discovery.cpp
  src/process.cpp
  src/ssh.cpp
  src/model.cpp
  src/model_ingest.cpp
  src/model_query.cpp
  src/model_save.cpp
  src/related.cpp
  src/chrome_export.cpp
  src/wall_clock.cpp
  # Shared with svkt: authentication helpers and the vendored Monocypher objects (third_party/monocypher)
  ${PROJECT_SOURCE_DIR}/src/common/svkt/auth.cpp
  $<TARGET_OBJECTS:svkt_monocypher>
)
add_library(svkt::reader ALIAS svkt_reader)
# monocypher.h for auth.cpp (SYSTEM: its declarations are not ours to warn about)
target_include_directories(svkt_reader SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/monocypher)

target_include_directories(svkt_reader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(svkt_reader PUBLIC svkt::protocol Threads::Threads)
target_compile_features(svkt_reader PUBLIC cxx_std_20)
if(WIN32)
  target_link_libraries(svkt_reader PRIVATE ws2_32 iphlpapi advapi32 shell32)
  target_compile_definitions(svkt_reader PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
svkt_set_warnings(svkt_reader)
