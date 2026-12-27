#pragma once
// PNG with stored (uncompressed) deflate blocks: RGBA8 rows, no dependency.
// Used by the host tools that save frames (ps4-boot-probe, pm4-metal-replay).
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace maxps4::png {
inline uint32_t crc(const uint8_t* p, size_t n, uint32_t c = 0xffffffffU) {
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U)));
    }
    return c;
}
inline void be32(std::vector<uint8_t>& out, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) out.push_back(uint8_t(v >> s));
}
inline void chunk(std::ofstream& f, const char* type, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> head;
    be32(head, uint32_t(data.size()));
    head.insert(head.end(), type, type + 4);
    uint32_t c = crc(head.data() + 4, 4);
    c = crc(data.data(), data.size(), c) ^ 0xffffffffU;
    std::vector<uint8_t> tail;
    be32(tail, c);
    f.write((const char*)head.data(), std::streamsize(head.size()));
    f.write((const char*)data.data(), std::streamsize(data.size()));
    f.write((const char*)tail.data(), std::streamsize(tail.size()));
}
// `rgba`: width * height pixels, 4 bytes each (R, G, B, A), rows top first.
inline bool write(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
    if (!w || !h || rgba.size() < size_t(w) * h * 4) return false;
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (w * 4 + 1));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0); // Filter: none.
        const uint8_t* row = rgba.data() + size_t(y) * w * 4;
        raw.insert(raw.end(), row, row + size_t(w) * 4);
    }
    std::vector<uint8_t> z{0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (size_t at = 0; at < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + std::ptrdiff_t(at), raw.begin() + std::ptrdiff_t(at + n));
        at += n;
    }
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    be32(z, (b << 16) | a);
    std::vector<uint8_t> ihdr;
    be32(ihdr, w); be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    std::ofstream f(path, std::ios::binary);
    static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    f.write((const char*)signature, 8);
    chunk(f, "IHDR", ihdr);
    chunk(f, "IDAT", z);
    chunk(f, "IEND", {});
    return bool(f);
}
} // namespace maxps4::png
