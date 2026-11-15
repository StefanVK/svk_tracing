// Synthetic trace generator for `svkt gen` (viewer / reader performance testing).
#pragma once

#include <cstdint>
#include <string>

namespace svkt::cli {

struct GenOptions {
    std::string output;
    uint64_t zones = 1000000;  // total zones across all streams (approximate, +- one tree)
    uint32_t streams = 3;
    uint32_t threads = 8;      // OS threads per stream
    uint32_t fibers = 4;       // fiber tracks per stream
    uint64_t seed = 1;
    bool foreign_domain = true;  // put every third stream into a different clock domain
    bool quiet = false;
};

struct GenResult {
    uint64_t zones = 0, events = 0, bytes = 0;
    double seconds = 0;
    std::string error;
};

GenResult generate(const GenOptions& opt);

}  // namespace svkt::cli
