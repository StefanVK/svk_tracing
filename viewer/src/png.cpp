#include "png.hpp"

#include <svkt/reader/file.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace svkt::viewer {

namespace {

const std::array<uint32_t, 256>& crc_table() {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    return table;
}

void put_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t(v >> 24));
    out.push_back(uint8_t(v >> 16));
    out.push_back(uint8_t(v >> 8));
    out.push_back(uint8_t(v));
}

void put_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, static_cast<uint32_t>(data.size()));
    const size_t crc_from = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32(out.data() + crc_from, out.size() - crc_from));
}

}  // namespace

uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc) {
    const auto& t = crc_table();
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = t[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t adler32(const uint8_t* data, size_t n, uint32_t adler) {
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (n > 0) {
        size_t k = n < 5552 ? n : 5552;  // largest block without 32-bit overflow before the modulo
        n -= k;
        while (k--) {
            a += *data++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

std::vector<uint8_t> encode_png(int width, int height, int channels, const uint8_t* pixels, bool flip_y,
                                size_t stride) {
    std::vector<uint8_t> out;
    if (width <= 0 || height <= 0 || (channels != 3 && channels != 4) || !pixels) return out;
    const size_t row_bytes = size_t(width) * size_t(channels);
    if (stride == 0) stride = row_bytes;
    // Raw scanlines: filter byte 0 (None) + pixels.
    std::vector<uint8_t> raw;
    raw.reserve((row_bytes + 1) * size_t(height));
    for (int y = 0; y < height; ++y) {
        const int sy = flip_y ? height - 1 - y : y;
        raw.push_back(0);
        const uint8_t* row = pixels + size_t(sy) * stride;
        raw.insert(raw.end(), row, row + row_bytes);
    }
    // zlib stream with stored (uncompressed) deflate blocks of at most 65535 bytes.
    std::vector<uint8_t> z;
    z.reserve(raw.size() + raw.size() / 65535 * 5 + 16);
    // CMF: deflate, 32K window; FLG: (0x7801 % 31 == 0), no dictionary, fastest. One insert, not two push_back:
    // for a push_back right after reserve() g++ 14.2 reports -Wfree-nonheap-object in std::vector at -O3.
    static const uint8_t zlib_header[2] = {0x78, 0x01};
    z.insert(z.end(), zlib_header, zlib_header + 2);
    size_t pos = 0;
    do {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool final = pos + n == raw.size();
        z.push_back(final ? 1 : 0);  // BFINAL + BTYPE=00 (stored)
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<ptrdiff_t>(pos), raw.begin() + static_cast<ptrdiff_t>(pos + n));
        pos += n;
    } while (pos < raw.size());
    put_be32(z, adler32(raw.data(), raw.size()));

    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.insert(out.end(), sig, sig + 8);
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, uint32_t(width));
    put_be32(ihdr, uint32_t(height));
    ihdr.push_back(8);                      // bit depth
    ihdr.push_back(channels == 4 ? 6 : 2);  // colour type: RGBA / RGB
    ihdr.push_back(0);                      // compression
    ihdr.push_back(0);                      // filter
    ihdr.push_back(0);                      // interlace
    put_chunk(out, "IHDR", ihdr);
    put_chunk(out, "IDAT", z);
    put_chunk(out, "IEND", {});
    return out;
}

bool write_png(const std::string& path, int width, int height, int channels, const uint8_t* pixels, bool flip_y,
               std::string* error) {
    std::vector<uint8_t> png = encode_png(width, height, channels, pixels, flip_y);
    if (png.empty()) {
        if (error) *error = "invalid image";
        return false;
    }
    std::FILE* f = reader::open_file_utf8(path, "wb");
    if (!f) {
        if (error) *error = "cannot create " + path;
        return false;
    }
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    const bool closed = std::fclose(f) == 0;
    if (!(ok && closed)) {
        if (error) *error = "write failed: " + path;
        return false;
    }
    return true;
}

}  // namespace svkt::viewer
