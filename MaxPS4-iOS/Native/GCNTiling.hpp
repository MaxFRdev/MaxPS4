#pragma once
// GCN 1D micro tiling (T# TILING_INDEX 5 Depth_1dThin, 9 Display_1dThin,
// 13 Thin_1dThin): elements (pixels, or 4x4 blocks for BC) in 8x8 tiles laid
// row by row; inside a tile, AddrLib's ComputePixelIndexWithinMicroTile order.
// Index 8 is linear. 2D thin macro tiling (10 Display_2dThin, 14 Thin_2dThin),
// one sample, slice 0, no bank swizzle: AddrLib's macro address as shadPS4's
// tiling.comp (GPL-2.0) computes it for PS4 (pipe config P8_32x32_16x16).
// GCNShaderRuntimeShared.inc carries the same arithmetic for shaders.
#include <cstdint>

namespace maxps4::gpu {
inline bool gcnMicroTiled(unsigned tiling) { return tiling == 5 || tiling == 9 || tiling == 13; }
inline bool gcnMacroTiled(unsigned tiling) { return tiling == 10 || tiling == 14; }
inline bool gcnTilingReadable(unsigned tiling) { return tiling == 8 || gcnMicroTiled(tiling); }

// The element's index in its 8x8 tile. `bytes`: element size (Display_1dThin
// orders its bits by it).
inline unsigned gcnMicroTileIndex(unsigned tiling, unsigned x, unsigned y, unsigned bytes) {
    const unsigned x0 = x & 1, x1 = (x >> 1) & 1, x2 = (x >> 2) & 1, y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1;
    if (tiling == 9) switch (bytes) {
        case 1: return x0 | x1 << 1 | x2 << 2 | y1 << 3 | y0 << 4 | y2 << 5;
        case 2: return x0 | x1 << 1 | x2 << 2 | y0 << 3 | y1 << 4 | y2 << 5;
        case 4: return x0 | x1 << 1 | y0 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
        case 8: return x0 | y0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
        default: return y0 | x0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    }
    return x0 | y0 << 1 | x1 << 2 | y1 << 3 | x2 << 4 | y2 << 5;
}
// A 2D thin macro tile for `bytes`-byte elements (1, 2, 4, 8 or 16): macro
// tile mode 1x4_16, 1x2_16, 1x1_16, 1x1_16 or 1x1_8 (no tile split at one
// sample), 8 pipes, bank width 1.
// `bytes`: a macro tile's share in one pipe and bank (AddrLib's macroTileBytes).
struct GCNMacroTile { unsigned pitch, height, banks, bankHeight; std::uint64_t microBytes, bytes; };
inline bool gcnMacroElement(unsigned bytes) { return bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8 || bytes == 16; }
inline GCNMacroTile gcnMacroTile(unsigned bytes) {
    const unsigned mode = bytes == 1 ? 0 : bytes == 2 ? 1 : bytes == 4 ? 2 : bytes == 8 ? 3 : 4;
    static const unsigned bankHeights[5] = {4, 2, 1, 1, 1}, bankCounts[5] = {16, 16, 16, 16, 8}, aspects[5] = {4, 2, 2, 2, 1};
    GCNMacroTile m;
    m.banks = bankCounts[mode]; m.bankHeight = bankHeights[mode];
    m.pitch = 8 * 8 * aspects[mode];                           // MICRO_TILE_WIDTH * BANK_WIDTH * NUM_PIPES * aspect
    m.height = 8 * m.bankHeight * m.banks / aspects[mode];      // MICRO_TILE_HEIGHT * BANK_HEIGHT * NUM_BANKS / aspect
    m.microBytes = 64ull * bytes;
    m.bytes = m.microBytes * (m.pitch / 8) * (m.height / 8) / (8 * m.banks);
    return m;
}
inline std::uint64_t gcnMacroOffset(unsigned tiling, unsigned x, unsigned y, unsigned pitch, unsigned bytes) {
    const GCNMacroTile m = gcnMacroTile(bytes);
    const std::uint64_t element = std::uint64_t(gcnMicroTileIndex(tiling == 10 ? 9 : 13, x, y, bytes)) * bytes;
    const std::uint64_t perRow = (pitch + m.pitch - 1) / m.pitch;
    const std::uint64_t macro = (std::uint64_t(y / m.height) * perRow + x / m.pitch) * m.bytes;
    const std::uint64_t total = macro + element + std::uint64_t((y / 8) % m.bankHeight) * m.microBytes;
    // Pipe (P8_32x32_16x16) and bank from the micro tile's coordinates.
    const unsigned tx = x / 8, ty = y / 8;
    const unsigned pipe = ((tx ^ ty ^ (tx >> 1)) & 1) | ((((tx >> 1) ^ (ty >> 1)) & 1) << 1) | ((((tx >> 2) ^ (ty >> 2)) & 1) << 2);
    const unsigned bx = x / 64, by = y / 8 / m.bankHeight;
    auto bit = [](unsigned v, unsigned n) { return (v >> n) & 1u; };
    unsigned bank, bankBits;
    if (m.banks == 16) {
        bank = (bit(bx, 0) ^ bit(by, 3)) | (bit(bx, 1) ^ bit(by, 2) ^ bit(by, 3)) << 1 | (bit(bx, 2) ^ bit(by, 1)) << 2 | (bit(bx, 3) ^ bit(by, 0)) << 3;
        bankBits = 4;
    } else {
        bank = (bit(bx, 0) ^ bit(by, 2)) | (bit(bx, 1) ^ bit(by, 1) ^ bit(by, 2)) << 1 | (bit(bx, 2) ^ bit(by, 0)) << 2;
        bankBits = 3;
    }
    return (total & 255) | std::uint64_t(pipe) << 8 | std::uint64_t(bank) << 11 | (total >> 8) << (11 + bankBits);
}
// Byte offset of element (x, y) in a surface `pitch` elements wide.
inline std::uint64_t gcnElementOffset(unsigned tiling, unsigned x, unsigned y, unsigned pitch, unsigned bytes) {
    if (gcnMacroTiled(tiling) && gcnMacroElement(bytes)) return gcnMacroOffset(tiling, x, y, pitch, bytes);
    if (!gcnMicroTiled(tiling)) return (std::uint64_t(y) * pitch + x) * bytes;
    const std::uint64_t tile = std::uint64_t(y >> 3) * ((pitch + 7) >> 3) + (x >> 3);
    return (tile * 64 + gcnMicroTileIndex(tiling, x, y, bytes)) * bytes;
}
// Bytes a surface of `pitch` x `height` elements spans.
inline std::uint64_t gcnSurfaceBytes(unsigned tiling, unsigned pitch, unsigned height, unsigned bytes) {
    if (gcnMacroTiled(tiling) && gcnMacroElement(bytes)) {
        const GCNMacroTile m = gcnMacroTile(bytes);
        return ((pitch + m.pitch - 1) / m.pitch) * std::uint64_t((height + m.height - 1) / m.height) * m.bytes * 8 * m.banks;
    }
    if (!gcnMicroTiled(tiling)) return std::uint64_t(pitch) * height * bytes;
    return std::uint64_t((pitch + 7) >> 3) * ((height + 7) >> 3) * 64 * bytes;
}
// 3D images (T# TYPE 10): element (x, y, z). Tile mode 19 (Thick_1dThick):
// 8x8x4 micro tiles (shadPS4's tiling.comp, thick branch), four slices to a
// tile row; other tilings: each slice a 2D surface rounded to 256 bytes.
inline unsigned gcnThickIndex(unsigned x, unsigned y, unsigned z, unsigned bytes) {
    const unsigned x0 = x & 1, x1 = (x >> 1) & 1, x2 = (x >> 2) & 1, y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1, z0 = z & 1, z1 = (z >> 1) & 1;
    unsigned low;
    if (bytes <= 2) low = x0 | y0 << 1 | x1 << 2 | y1 << 3 | z0 << 4 | z1 << 5;
    else if (bytes == 4) low = x0 | y0 << 1 | x1 << 2 | z0 << 3 | y1 << 4 | z1 << 5;
    else low = x0 | y0 << 1 | z0 << 2 | x1 << 3 | y1 << 4 | z1 << 5;
    return low | x2 << 6 | y2 << 7;
}
inline std::uint64_t gcnSliceBytes(unsigned tiling, unsigned pitch, unsigned height, unsigned bytes) {
    return (gcnSurfaceBytes(tiling, pitch, height, bytes) + 255) & ~std::uint64_t(255);
}
inline std::uint64_t gcnVolumeOffset(unsigned tiling, unsigned x, unsigned y, unsigned z, unsigned pitch, unsigned height, unsigned bytes) {
    if (tiling != 19) return z * gcnSliceBytes(tiling, pitch, height, bytes) + gcnElementOffset(tiling, x, y, pitch, bytes);
    const std::uint64_t tilesWide = (pitch + 7) / 8, tilesHigh = (height + 7) / 8, microBytes = 256ull * bytes;
    return std::uint64_t(z / 4) * tilesWide * tilesHigh * microBytes + (std::uint64_t(y / 8) * tilesWide + x / 8) * microBytes +
           std::uint64_t(gcnThickIndex(x, y, z, bytes)) * bytes;
}
inline std::uint64_t gcnVolumeBytes(unsigned tiling, unsigned pitch, unsigned height, unsigned depth, unsigned bytes) {
    if (tiling != 19) return depth * gcnSliceBytes(tiling, pitch, height, bytes);
    return std::uint64_t((depth + 3) / 4) * ((pitch + 7) / 8) * ((height + 7) / 8) * 256ull * bytes;
}
} // namespace maxps4::gpu
