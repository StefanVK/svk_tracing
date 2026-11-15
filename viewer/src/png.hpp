// SVKT viewer: minimal PNG encoder (zlib "stored" deflate blocks, no compression library needed).
// Used by --screenshot. Output is a valid PNG readable by any decoder; files are uncompressed-sized.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace svkt::viewer {

uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc = 0);
uint32_t adler32(const uint8_t* data, size_t n, uint32_t adler = 1);

// Encodes 8-bit RGB (channels = 3) or RGBA (channels = 4) pixels, rows top to bottom (or bottom to top when
// flip_y, as returned by glReadPixels). stride = bytes per source row (0 = width * channels).
std::vector<uint8_t> encode_png(int width, int height, int channels, const uint8_t* pixels, bool flip_y,
                                size_t stride = 0);
bool write_png(const std::string& path, int width, int height, int channels, const uint8_t* pixels, bool flip_y,
               std::string* error = nullptr);

}  // namespace svkt::viewer
