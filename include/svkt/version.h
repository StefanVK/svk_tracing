/* SVKT - library version (C and C++). Included by svkt.hpp and svkt_c.h.
 *
 *   #if SVKT_VERSION >= SVKT_VERSION_NUMBER(0, 2, 0)   ... code that needs 0.2.0 or later ... #endif
 *
 * Must agree with project(svkt VERSION ...) in the top-level CMakeLists.txt and with python/svkt's
 * __version__ (checked by tests/client/test_version.cpp and python/tests/test_version.py). Until 1.0 the
 * source API may change between minor versions (0.x); the wire and file formats are versioned on their
 * own (docs/PROTOCOL.md).
 */
#ifndef SVKT_VERSION_H
#define SVKT_VERSION_H

#define SVKT_VERSION_MAJOR 0
#define SVKT_VERSION_MINOR 1
#define SVKT_VERSION_PATCH 1

/* One comparable number: major * 1000000 + minor * 1000 + patch (minor and patch below 1000). */
#define SVKT_VERSION_NUMBER(major, minor, patch) ((major) * 1000000 + (minor) * 1000 + (patch))
#define SVKT_VERSION SVKT_VERSION_NUMBER(SVKT_VERSION_MAJOR, SVKT_VERSION_MINOR, SVKT_VERSION_PATCH)

/* "major.minor.patch", a string literal */
#define SVKT_VERSION_STR2_(x) #x
#define SVKT_VERSION_STR_(x) SVKT_VERSION_STR2_(x)
#define SVKT_VERSION_STRING               \
    SVKT_VERSION_STR_(SVKT_VERSION_MAJOR) \
    "." SVKT_VERSION_STR_(SVKT_VERSION_MINOR) "." SVKT_VERSION_STR_(SVKT_VERSION_PATCH)

#endif /* SVKT_VERSION_H */
