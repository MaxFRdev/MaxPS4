// 1D micro tiling: GCNTiling.hpp (interpreter, resource scan) and the shader
// runtime's copy (GCNShaderRuntimeShared.inc) give the same offsets, each
// tile is a permutation of its 64 elements, and AddrLib's known orders hold.
#include "../Native/GCNShaderRuntime.hpp"
#include "../Native/GCNTiling.hpp"
#include <cassert>
#include <cstdio>
#include <set>
#include <vector>

using namespace maxps4::gpu;
int main() {
    // Thin and depth: Morton order x0 y0 x1 y1 x2 y2.
    assert(gcnMicroTileIndex(13, 1, 0, 4) == 1 && gcnMicroTileIndex(13, 0, 1, 4) == 2 && gcnMicroTileIndex(13, 2, 0, 4) == 4);
    assert(gcnMicroTileIndex(13, 7, 7, 16) == 63 && gcnMicroTileIndex(5, 4, 2, 4) == 0x18);
    // Display 32 bpp: x0 x1 y0 x2 y1 y2; 8 bpp: x0 x1 x2 y1 y0 y2; 128 bpp: y0 x0 x1 x2 y1 y2.
    assert(gcnMicroTileIndex(9, 0, 1, 4) == 4 && gcnMicroTileIndex(9, 4, 0, 4) == 8);
    assert(gcnMicroTileIndex(9, 0, 1, 1) == 16 && gcnMicroTileIndex(9, 0, 2, 1) == 8);
    assert(gcnMicroTileIndex(9, 0, 1, 16) == 1 && gcnMicroTileIndex(9, 1, 0, 16) == 2);
    // Tiles in rows: the second tile of the second row of a 24-wide surface.
    assert(gcnElementOffset(13, 8, 8, 24, 4) == (3 + 1) * 64 * 4);
    // Partial tiles pad to 8: a 20 x 10 surface spans 3 x 2 tiles.
    assert(gcnSurfaceBytes(13, 20, 10, 4) == 6 * 64 * 4 && gcnSurfaceBytes(8, 20, 10, 4) == 800);
    for (unsigned tiling : {5u, 8u, 9u, 13u}) for (unsigned bytes : {1u, 2u, 4u, 8u, 16u}) {
        std::set<std::uint64_t> offsets;
        for (unsigned y = 0; y < 16; ++y) for (unsigned x = 0; x < 24; ++x) {
            const auto offset = gcnElementOffset(tiling, x, y, 24, bytes);
            assert(offset == gcnrt::gcn_element_offset(tiling, x, y, 24, bytes));
            assert(offset % bytes == 0 && offset < gcnSurfaceBytes(tiling, 24, 16, bytes));
            offsets.insert(offset);
        }
        assert(offsets.size() == 24 * 16); // no two elements share bytes
        assert(gcnSurfaceBytes(tiling, 24, 16, bytes) == gcnrt::gcn_surface_bytes(tiling, 24, 16, bytes));
    }
    // 2D thin macro tiling (10, 14): shadPS4's macro tile extents per element
    // size, every element of a padded surface at its own offset inside it, and
    // the pipe interleave (256 bytes, then the next pipe).
    {
        const unsigned sizes[5] = {1, 2, 4, 8, 16}, pitches[5] = {256, 128, 128, 128, 64}, heights[5] = {128, 128, 64, 64, 64};
        for (unsigned k = 0; k < 5; ++k) {
            const GCNMacroTile m = gcnMacroTile(sizes[k]);
            assert(m.pitch == pitches[k] && m.height == heights[k]);
            for (const unsigned tiling : {10u, 14u}) {
                const unsigned pitch = 2 * m.pitch, height = 2 * m.height;
                const std::uint64_t total = gcnSurfaceBytes(tiling, pitch, height, sizes[k]);
                assert(total == std::uint64_t(pitch) * height * sizes[k]);
                std::set<std::uint64_t> seen;
                for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < pitch; ++x) {
                    const std::uint64_t at = gcnElementOffset(tiling, x, y, pitch, sizes[k]);
                    assert(at % sizes[k] == 0 && at + sizes[k] <= total && seen.insert(at).second);
                }
            }
        }
        assert(gcnElementOffset(14, 0, 0, 128, 4) == 0 && gcnElementOffset(14, 1, 0, 128, 4) == 4 && gcnElementOffset(14, 0, 1, 128, 4) == 8);
        assert(gcnElementOffset(14, 8, 0, 128, 4) == 256);       // next micro tile in x: pipe 1
        assert(gcnElementOffset(14, 8, 8, 128, 4) == 8u << 11);  // pipe x3^y3^x4 = 0; bank: y3 = 1 gives b3, bank 8
    }
    // The shader runtime's copy of the macro address agrees with GCNTiling.hpp.
    for (const unsigned bytes : {1u, 2u, 4u, 8u, 16u}) for (const unsigned tiling : {10u, 14u}) {
        const unsigned pitch = 3 * gcnMacroTile(bytes).pitch, height = 2 * gcnMacroTile(bytes).height;
        assert(gcnrt::gcn_surface_bytes(tiling, pitch, height, bytes) == gcnSurfaceBytes(tiling, pitch, height, bytes));
        for (unsigned y = 0; y < height; y += 3) for (unsigned x = 0; x < pitch; x += 5)
            assert(gcnrt::gcn_element_offset(tiling, x, y, pitch, bytes) == gcnElementOffset(tiling, x, y, pitch, bytes));
    }
    // Integer-coordinate image loads use the same tiled texels as sampling.
    // The logical width and height are smaller than the physical tile padding.
    {
        constexpr std::uint64_t base = 0x14000;
        constexpr unsigned width = 11, height = 10, pitch = 16;
        for (const unsigned tiling : {5u, 9u, 10u, 13u, 14u}) {
            std::vector<std::uint8_t> storage(gcnSurfaceBytes(tiling, pitch, height, 4));
            for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
                const auto at = gcnElementOffset(tiling, x, y, pitch, 4);
                storage[at] = std::uint8_t(x * 13);
                storage[at + 1] = std::uint8_t(y * 17);
                storage[at + 2] = 37;
                storage[at + 3] = 255;
            }
            const gcnrt::GCNMemory memory{storage.data(), base, storage.size()};
            gcnrt::GCNRes8 texture{{unsigned(base >> 8), 10u << 20, (width - 1) | ((height - 1) << 14),
                                  (9u << 28) | (tiling << 20) | 0xfacu, (pitch - 1) << 13, 0, 0, 0}};
            for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
                const auto colour = gcnrt::gcn_image_load(memory, texture, x, y);
                assert(colour[0] == float(x * 13) / 255.0f && colour[1] == float(y * 17) / 255.0f);
                assert(colour[2] == 37.0f / 255.0f && colour[3] == 1.0f);
            }
            const auto outside = gcnrt::gcn_image_load(memory, texture, width, height - 1);
            for (unsigned c = 0; c < 4; ++c) assert(outside[c] == 0.0f);
            texture.d[3] &= ~(31u << 20);
            const auto unsupported = gcnrt::gcn_image_load(memory, texture, 1, 1);
            for (unsigned c = 0; c < 4; ++c) assert(unsupported[c] == 0.0f);
        }
    }
    // 3D images: tile mode 19 (8x8x4 thick micro tiles) and the linear and
    // 2D tilings slice by slice: every element of a volume at its own offset,
    // inside gcnVolumeBytes; the thick order's known bits for 4-byte elements.
    for (const unsigned bytes : {1u, 2u, 4u, 8u, 16u}) for (const unsigned tiling : {8u, 13u, 14u, 19u}) {
        if (tiling == 14 && !gcnMacroElement(bytes)) continue;
        const unsigned pitch = tiling == 14 ? gcnMacroTile(bytes).pitch : 16, height = tiling == 14 ? gcnMacroTile(bytes).height : 16, depth = 8;
        const std::uint64_t total = gcnVolumeBytes(tiling, pitch, height, depth, bytes);
        std::set<std::uint64_t> seen;
        for (unsigned z = 0; z < depth; ++z) for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < pitch; ++x) {
            const std::uint64_t at = gcnVolumeOffset(tiling, x, y, z, pitch, height, bytes);
            assert(at % bytes == 0 && at + bytes <= total && seen.insert(at).second);
        }
    }
    assert(gcnThickIndex(1, 0, 0, 4) == 1 && gcnThickIndex(0, 1, 0, 4) == 2 && gcnThickIndex(2, 0, 0, 4) == 4 && gcnThickIndex(0, 0, 1, 4) == 8);
    assert(gcnVolumeOffset(19, 0, 0, 4, 32, 32, 4) == 16 * 256 * 4); // the second group of four slices after 4x4 thick tiles
    std::puts("PASS GCN 1D micro tiling: AddrLib element orders, tile rows, padding, shader and CPU agree");
}
