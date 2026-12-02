# Monocypher 4.0.2, vendored unmodified (README.md): Ed25519 with SHA-512 for the optional consumer authentication
# (src/common/svkt/auth.cpp). An OBJECT library: svkt and svkt_reader each put its objects into their own archive,
# so there is no new target to link and no new library file.
#
# Compiled as C++ with MONOCYPHER_CPP_NAMESPACE=svkt_mc: Monocypher then declares and defines everything in
# namespace svkt_mc instead of extern "C", so every symbol is C++-mangled and cannot collide with a Monocypher (of
# any version) that the application links itself. No enable_language(C): an embedding project may not have C.
# Without SVKT's warning flags (and with warnings off), so the build stays warning-clean; never reformatted or
# linted (.clang-format here; tools/cppcheck.py and tools/clang_tidy.py only look at SVKT's own directories).
add_library(svkt_monocypher OBJECT monocypher.c monocypher-ed25519.c)
set_source_files_properties(monocypher.c monocypher-ed25519.c PROPERTIES LANGUAGE CXX)
target_compile_definitions(svkt_monocypher PRIVATE MONOCYPHER_CPP_NAMESPACE=svkt_mc)
target_compile_features(svkt_monocypher PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(svkt_monocypher PRIVATE /W0)
else()
  target_compile_options(svkt_monocypher PRIVATE -w)
endif()
# POSITION_INDEPENDENT_CODE is left to the global setting (CMAKE_POSITION_INDEPENDENT_CODE), like svkt itself.

# The vendored files are byte-identical to the release: their SHA-256 values against the table in README.md.
if(SVKT_BUILD_TESTS)
  add_test(NAME svkt_third_party_hashes
           COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/check_hashes.cmake)
  set_tests_properties(svkt_third_party_hashes PROPERTIES TIMEOUT 60)
endif()
