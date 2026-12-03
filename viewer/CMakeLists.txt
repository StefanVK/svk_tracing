# svkt_viewer: Dear ImGui + GLFW + OpenGL3 trace viewer (DESIGN section 4).
#
# Targets:
#   svkt_viewer_imgui  - Dear ImGui core (no backend; usable headless in tests)
#   svkt_viewer_lib    - all viewer logic and UI (timeline, panels, jobs, synthetic data, PNG writer); no GL / GLFW
#   svkt_viewer        - the executable (GLFW window, OpenGL3 backend, offscreen capture, --selftest/--screenshot)
#   svkt_viewer_tests  - GoogleTest unit tests + headless UI frames (registered with ctest)
include(FetchContent)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)  # extracted files get the extraction time (CMake >= 3.24)
endif()

# ---- third party (pinned) ----------------------------------------------------------------------------------------
FetchContent_Declare(imgui
  URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.5.tar.gz
  URL_HASH SHA256=2aa2d169c569368439e5d5667e0796d09ca5cc6432965ce082e516937d7db254)
FetchContent_Declare(glfw
  URL https://github.com/glfw/glfw/releases/download/3.4/glfw-3.4.zip
  URL_HASH SHA256=b5ec004b2712fd08e8861dc271428f048775200a2df719ccf575143ba749a3e9)

set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)  # X11 only on Linux (works under xvfb and XWayland)
FetchContent_MakeAvailable(imgui glfw)  # imgui has no CMakeLists: it is only populated

# ---- Dear ImGui core ---------------------------------------------------------------------------------------------
add_library(svkt_viewer_imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp)
target_include_directories(svkt_viewer_imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR})
# 32-bit draw indices: a dense timeline can exceed 64K vertices in one draw list, and the GL 3.0 fallback context
# has no glDrawElementsBaseVertex (vertex offsets) to split it.
target_compile_definitions(svkt_viewer_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS "ImDrawIdx=unsigned int")
target_compile_features(svkt_viewer_imgui PUBLIC cxx_std_20)

# ---- embedded UI font (Roboto Medium, Apache 2.0, shipped with Dear ImGui) ------------------------------------------
set(SVKT_FONT_SRC ${imgui_SOURCE_DIR}/misc/fonts/Roboto-Medium.ttf)
set(SVKT_FONT_CPP ${CMAKE_CURRENT_BINARY_DIR}/generated/font_roboto.cpp)
if(NOT EXISTS ${SVKT_FONT_CPP} OR ${SVKT_FONT_SRC} IS_NEWER_THAN ${SVKT_FONT_CPP})
  file(READ ${SVKT_FONT_SRC} _hex HEX)
  string(LENGTH "${_hex}" _len)
  math(EXPR _nbytes "${_len} / 2")
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _arr "${_hex}")
  string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){24})" "\\1\n" _arr "${_arr}")
  file(WRITE ${SVKT_FONT_CPP}
    "// Generated from Roboto-Medium.ttf (Apache License 2.0). Do not edit.\n"
    "#include <cstddef>\n"
    "namespace svkt::viewer {\n"
    "extern const unsigned char kFontRoboto[];\nextern const size_t kFontRobotoSize;\n"
    "const unsigned char kFontRoboto[] = {\n${_arr}\n};\n"
    "const size_t kFontRobotoSize = ${_nbytes};\n"
    "}  // namespace svkt::viewer\n")
endif()

# ---- viewer logic (no GL) ----------------------------------------------------------------------------------------
add_library(svkt_viewer_lib STATIC
  src/app.cpp
  src/app_panels.cpp
  src/app_sources.cpp
  src/auth_prompt.cpp
  src/file_dialog.cpp
  src/format.cpp
  src/histogram_plot.cpp
  src/jobs.cpp
  src/png.cpp
  src/prefs.cpp
  src/severity.cpp
  src/synth.cpp
  src/timeline.cpp
  src/timeline_draw.cpp
  ${SVKT_FONT_CPP})
target_include_directories(svkt_viewer_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(svkt_viewer_lib PUBLIC svkt::reader svkt_viewer_imgui)
if(WIN32)
  target_compile_definitions(svkt_viewer_lib PUBLIC NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
svkt_set_warnings(svkt_viewer_lib)

# ---- executable --------------------------------------------------------------------------------------------------
add_executable(svkt_viewer
  src/main.cpp
  src/gl_util.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
target_include_directories(svkt_viewer PRIVATE ${imgui_SOURCE_DIR}/backends)
target_link_libraries(svkt_viewer PRIVATE svkt_viewer_lib glfw)
if(WIN32)
  # GLFW and the ImGui GL loader load opengl32.dll dynamically; link it anyway for glFinish & friends via GetProcAddress.
  target_link_libraries(svkt_viewer PRIVATE opengl32)
  # No console window when started from Explorer (Windows 11 24H2 and later; see the file). CMake hands .manifest
  # sources to the MSVC linker, which merges them with its default manifest.
  if(MSVC)
    target_sources(svkt_viewer PRIVATE src/svkt_viewer.manifest)
  endif()
else()
  target_link_libraries(svkt_viewer PRIVATE ${CMAKE_DL_LIBS})
endif()
svkt_set_warnings(svkt_viewer)
# The backend sources are third-party code: keep them out of our warning flags.
set_source_files_properties(
  ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
  PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")

# ---- tests -------------------------------------------------------------------------------------------------------
if(SVKT_BUILD_TESTS AND TARGET GTest::gtest_main)
  add_executable(svkt_viewer_tests tests/test_viewer.cpp tests/test_ui.cpp)
  target_link_libraries(svkt_viewer_tests PRIVATE svkt_viewer_lib GTest::gtest_main)
  target_include_directories(svkt_viewer_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/common)
  svkt_set_warnings(svkt_viewer_tests)
  add_test(NAME viewer_tests COMMAND svkt_viewer_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(viewer_tests PROPERTIES TIMEOUT 600)

  # --version needs no display: it is the viewer executable's one check on the Windows runner.
  add_test(NAME viewer_version COMMAND svkt_viewer --version)
  string(REPLACE "." "[.]" _version_re "${PROJECT_VERSION}")
  # (Anything but a digit or a dot after the version: the line end, \r\n on Windows.)
  set_tests_properties(viewer_version PROPERTIES TIMEOUT 60
                       PASS_REGULAR_EXPRESSION "^svkt_viewer ${_version_re}[^.0-9]*$")

  # The real executable's --selftest needs a GL context: on Linux it runs under xvfb-run when no display is set
  # (reported as skipped when neither is available).
  add_test(NAME viewer_selftest
    COMMAND ${CMAKE_COMMAND} -DVIEWER=$<TARGET_FILE:svkt_viewer> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/selftest
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_selftest.cmake)
  set_tests_properties(viewer_selftest PROPERTIES TIMEOUT 600 SKIP_REGULAR_EXPRESSION "SVKT_SELFTEST_SKIPPED")
endif()
