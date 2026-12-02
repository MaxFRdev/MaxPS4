// PNG decoding for libScePngDec: the header (IHDR, tRNS) and the image as
// 8-bit RGBA or BGRA, as shadPS4 asks libpng for it: 16-bit samples keep
// their high byte, palettes and gray expand to RGB, tRNS becomes alpha, an
// image without alpha gets the caller's alpha value, Adam7 is deinterlaced.
// The IDAT stream goes through maxps4_zlib_inflate.h; every access is bounded.
#pragma once
#include "maxps4_zlib_inflate.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace maxps4 {

enum class PngStatus { ok, bad_data, unsupported };

struct PngInfo {
    uint32_t width = 0, height = 0;
    uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    bool trns = false;
};

namespace png_detail {
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline unsigned channels(uint8_t color_type) {
    switch (color_type) { case 0: return 1; case 2: return 3; case 3: return 1; case 4: return 2; case 6: return 4; default: return 0; }
}
inline bool depth_allowed(uint8_t color_type, uint8_t depth) {
    switch (color_type) {
    case 0: return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
    case 3: return depth == 1 || depth == 2 || depth == 4 || depth == 8;
    case 2: case 4: case 6: return depth == 8 || depth == 16;
    default: return false;
    }
}
// The chunks up to IEND: IHDR first, PLTE and tRNS kept, IDAT data joined.
struct Chunks {
    PngInfo info;
    const uint8_t* palette = nullptr;
    size_t palette_entries = 0;
    const uint8_t* trns = nullptr;
    size_t trns_size = 0;
    std::vector<uint8_t> idat;
};
inline PngStatus read_chunks(const uint8_t* data, size_t size, Chunks& out, bool with_image) {
    static constexpr uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (size < 8 || std::memcmp(data, signature, 8) != 0) return PngStatus::bad_data;
    size_t at = 8;
    bool header = false, image = false;
    while (size - at >= 12) {
        const uint32_t length = be32(data + at);
        const uint8_t* type = data + at + 4;
        if (length > size - at - 12) return PngStatus::bad_data;
        const uint8_t* body = data + at + 8;
        at += 12 + size_t(length);
        if (!header) {
            if (std::memcmp(type, "IHDR", 4) != 0 || length != 13) return PngStatus::bad_data;
            PngInfo& i = out.info;
            i.width = be32(body);
            i.height = be32(body + 4);
            i.bit_depth = body[8];
            i.color_type = body[9];
            i.interlace = body[12];
            if (!i.width || !i.height || i.width > 0x7fffffffU || i.height > 0x7fffffffU) return PngStatus::bad_data;
            if (!depth_allowed(i.color_type, i.bit_depth) || body[10] != 0 || body[11] != 0 || i.interlace > 1)
                return PngStatus::bad_data;
            header = true;
            continue;
        }
        if (!std::memcmp(type, "PLTE", 4)) {
            if (length % 3 || length == 0 || length / 3 > 256) return PngStatus::bad_data;
            out.palette = body;
            out.palette_entries = length / 3;
        } else if (!std::memcmp(type, "tRNS", 4)) {
            const uint8_t c = out.info.color_type;
            // As libpng: gray 2 bytes, RGB 6, a palette's after PLTE and no longer than it.
            if ((c == 0 && length == 2) || (c == 2 && length == 6) || (c == 3 && length && length <= out.palette_entries)) {
                out.trns = body;
                out.trns_size = length;
                out.info.trns = true;
            }
        } else if (!std::memcmp(type, "IDAT", 4)) {
            image = true;
            if (!with_image) return PngStatus::ok; // the header is all before the image
            out.idat.insert(out.idat.end(), body, body + length);
        } else if (!std::memcmp(type, "IEND", 4)) {
            break;
        }
    }
    if (!header) return PngStatus::bad_data;
    if (with_image && !image) return PngStatus::bad_data;
    if (out.info.color_type == 3 && with_image && !out.palette) return PngStatus::bad_data;
    return PngStatus::ok;
}
inline uint8_t paeth(int a, int b, int c) {
    const int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    return uint8_t(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}
// Undoes a row's filter in place; prior is the row above (zeros for the first).
inline bool unfilter(uint8_t* row, const uint8_t* prior, size_t bytes, size_t bpp, uint8_t filter) {
    switch (filter) {
    case 0: return true;
    case 1: for (size_t i = bpp; i < bytes; ++i) row[i] = uint8_t(row[i] + row[i - bpp]); return true;
    case 2: for (size_t i = 0; i < bytes; ++i) row[i] = uint8_t(row[i] + prior[i]); return true;
    case 3:
        for (size_t i = 0; i < bytes; ++i) row[i] = uint8_t(row[i] + ((i >= bpp ? row[i - bpp] : 0) + prior[i]) / 2);
        return true;
    case 4:
        for (size_t i = 0; i < bytes; ++i)
            row[i] = uint8_t(row[i] + paeth(i >= bpp ? row[i - bpp] : 0, prior[i], i >= bpp ? prior[i - bpp] : 0));
        return true;
    default: return false;
    }
}
// Sample k (channel-major within the pixel) of pixel x in an unfiltered row.
inline unsigned sample(const uint8_t* row, size_t x, unsigned k, unsigned channel_count, unsigned depth) {
    if (depth == 8) return row[x * channel_count + k];
    if (depth == 16) { const uint8_t* p = row + (x * channel_count + k) * 2; return unsigned(p[0]) << 8 | p[1]; }
    const size_t bit = x * depth; // depth < 8: one channel
    return (row[bit / 8] >> (8 - depth - bit % 8)) & ((1u << depth) - 1);
}
} // namespace png_detail

// The header: signature, IHDR, and whether a tRNS chunk precedes the image.
inline PngStatus png_read_info(const uint8_t* data, size_t size, PngInfo& info) {
    png_detail::Chunks chunks;
    const PngStatus status = png_detail::read_chunks(data, size, chunks, false);
    info = chunks.info;
    return status;
}

// The image into out (pitch bytes per row, at least width * 4); bgra swaps red
// and blue; alpha fills images without an alpha channel or tRNS.
inline PngStatus png_decode(const uint8_t* data, size_t size, uint8_t* out, size_t out_size, size_t pitch,
                            bool bgra, uint8_t alpha, PngInfo& info) {
    using namespace png_detail;
    Chunks chunks;
    PngStatus status = read_chunks(data, size, chunks, true);
    info = chunks.info;
    if (status != PngStatus::ok) return status;
    const unsigned depth = info.bit_depth, count = channels(info.color_type);
    const uint64_t width = info.width, height = info.height;
    if (!pitch) pitch = size_t(width * 4); // rows packed
    if (pitch < width * 4 || (height - 1) * uint64_t(pitch) + width * 4 > out_size) return PngStatus::unsupported;
    // Adam7 passes (one pass of the whole image when not interlaced).
    static constexpr uint8_t start_x[7] = {0, 4, 0, 2, 0, 1, 0}, start_y[7] = {0, 0, 4, 0, 2, 0, 1};
    static constexpr uint8_t step_x[7] = {8, 8, 4, 4, 2, 2, 1}, step_y[7] = {8, 8, 8, 4, 4, 2, 2};
    const int passes = info.interlace ? 7 : 1;
    uint64_t total = 0;
    uint64_t pass_w[7] = {}, pass_h[7] = {};
    for (int p = 0; p < passes; ++p) {
        pass_w[p] = info.interlace ? (width > start_x[p] ? (width - start_x[p] + step_x[p] - 1) / step_x[p] : 0) : width;
        pass_h[p] = info.interlace ? (height > start_y[p] ? (height - start_y[p] + step_y[p] - 1) / step_y[p] : 0) : height;
        if (pass_w[p] && pass_h[p]) total += pass_h[p] * (1 + (pass_w[p] * count * depth + 7) / 8);
    }
    if (total > (uint64_t(1) << 31)) return PngStatus::unsupported;
    std::vector<uint8_t> raw(static_cast<size_t>(total));
    size_t written = 0;
    const InflateStatus inflated = zlib_uncompress(chunks.idat.data(), chunks.idat.size(), raw.data(), raw.size(), written);
    // Extra data past the last row is only warned about by libpng.
    if (written != raw.size() || (inflated != InflateStatus::ok && inflated != InflateStatus::no_space)) return PngStatus::bad_data;
    const size_t bpp = (count * depth + 7) / 8;
    const unsigned top = (1u << depth) - 1;
    auto to8 = [&](unsigned v) -> uint8_t { return depth == 16 ? uint8_t(v >> 8) : depth == 8 ? uint8_t(v) : uint8_t(v * 255 / top); };
    // tRNS keys at the image's own depth (libpng masks them to it).
    const unsigned mask = depth == 16 ? 0xffffu : top;
    unsigned key[3] = {~0u, ~0u, ~0u};
    if (chunks.trns && info.color_type == 0) key[0] = (unsigned(chunks.trns[0]) << 8 | chunks.trns[1]) & mask;
    if (chunks.trns && info.color_type == 2)
        for (int k = 0; k < 3; ++k) key[k] = (unsigned(chunks.trns[2 * k]) << 8 | chunks.trns[2 * k + 1]) & mask;
    uint8_t* source = raw.data();
    std::vector<uint8_t> prior;
    for (int p = 0; p < passes; ++p) {
        if (!pass_w[p] || !pass_h[p]) continue;
        const size_t row_bytes = size_t((pass_w[p] * count * depth + 7) / 8);
        prior.assign(row_bytes, 0);
        for (uint64_t py = 0; py < pass_h[p]; ++py, source += 1 + row_bytes) {
            uint8_t* row = source + 1;
            if (!unfilter(row, prior.data(), row_bytes, bpp, source[0])) return PngStatus::bad_data;
            const uint64_t y = info.interlace ? start_y[p] + py * step_y[p] : py;
            uint8_t* line = out + y * pitch;
            for (uint64_t px = 0; px < pass_w[p]; ++px) {
                const uint64_t x = info.interlace ? start_x[p] + px * step_x[p] : px;
                uint8_t r, g, b, a = alpha;
                switch (info.color_type) {
                case 0: {
                    const unsigned v = sample(row, px, 0, 1, depth);
                    r = g = b = to8(v);
                    if (chunks.trns) a = v == key[0] ? 0 : 255;
                    break;
                }
                case 2: {
                    const unsigned v0 = sample(row, px, 0, 3, depth), v1 = sample(row, px, 1, 3, depth), v2 = sample(row, px, 2, 3, depth);
                    r = to8(v0); g = to8(v1); b = to8(v2);
                    if (chunks.trns) a = v0 == key[0] && v1 == key[1] && v2 == key[2] ? 0 : 255;
                    break;
                }
                case 3: {
                    const unsigned index = sample(row, px, 0, 1, depth);
                    if (index >= chunks.palette_entries) { r = g = b = 0; } // libpng: black past the palette
                    else { r = chunks.palette[3 * index]; g = chunks.palette[3 * index + 1]; b = chunks.palette[3 * index + 2]; }
                    if (chunks.trns) a = index < chunks.trns_size ? chunks.trns[index] : 255;
                    break;
                }
                case 4:
                    r = g = b = to8(sample(row, px, 0, 2, depth));
                    a = to8(sample(row, px, 1, 2, depth));
                    break;
                default:
                    r = to8(sample(row, px, 0, 4, depth)); g = to8(sample(row, px, 1, 4, depth));
                    b = to8(sample(row, px, 2, 4, depth)); a = to8(sample(row, px, 3, 4, depth));
                    break;
                }
                uint8_t* pixel = line + x * 4;
                pixel[0] = bgra ? b : r; pixel[1] = g; pixel[2] = bgra ? r : b; pixel[3] = a;
            }
            std::memcpy(prior.data(), row, row_bytes);
        }
    }
    return PngStatus::ok;
}

} // namespace maxps4
