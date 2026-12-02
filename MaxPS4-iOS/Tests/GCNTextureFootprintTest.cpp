#include "../Native/GCNShaderRuntime.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
namespace rt = maxps4::gpu::gcnrt;
int main() {
    unsigned cases = 0;
    constexpr rt::ulong base = 0x100000;
    const float coordinates[] = {-1.25f, -0.01f, 0.0f, 0.37f, 0.5f, 0.75f, 0.99f, 1.25f};
    constexpr struct { unsigned format, bytes; } formats[] = {
        {1, 1}, {2, 2}, {3, 2}, {4, 4}, {5, 4}, {10, 4}, {11, 8}, {12, 8}, {13, 12}, {14, 16},
        {16, 2}, {17, 2}, {18, 2}, {19, 2}, {35, 8}, {36, 16}, {37, 16}, {38, 8}, {39, 16}
    };
    for (const auto& [format, bytes] : formats) {
        constexpr unsigned width = 3, height = 2, pitch = 5;
        const unsigned span = format >= 35 ? (((height+3)/4-1)*((pitch+3)/4)+(width+3)/4)*bytes :
                                             ((height - 1) * pitch + width) * bytes;
        for (unsigned layout = 0; layout < 5; ++layout) {
            // The truncated layout omits the last byte physically as well as logically,
            // so ASan catches an unchecked access on the fallback path.
            std::vector<unsigned char> data(32 + span - (layout == 3 ? 1 : 0));
            for (std::size_t n = 0; n < data.size(); ++n) data[n] = static_cast<unsigned char>(n * 37 + 11);
            rt::ulong ranges[6] = {base - 256, 16, 0, base, span, 32};
            rt::GCNMemory memory{data.data() + 32, base, span};
            if (layout == 1) memory = {data.data(), 0, 0, ranges, 2};
            if (layout == 2) {
                ranges[0] = base; ranges[1] = span / 2; ranges[2] = 32;
                ranges[3] = base + span / 2; ranges[4] = span - span / 2; ranges[5] = 32 + span / 2;
                memory = {data.data(), 0, 0, ranges, 2};
            }
            if (layout == 3) { ranges[4] = span - 1; memory = {data.data(), 0, 0, ranges, 2}; }
            if (layout == 4) memory = {data.data(), base + span, 0};
            for (unsigned number : {0u, 1u, 7u}) for (unsigned swizzle : {0xfacu, 0x977u, 0x249u, 0x688u}) {
                rt::GCNRes8 texture{{unsigned(base >> 8), (format << 20) | (number << 26),
                    (width - 1) | ((height - 1) << 14), (8u << 20) | swizzle, (pitch - 1) << 13, 0, 0, 0}};
                for (unsigned mode = 0; mode < 8; ++mode) for (unsigned linear : {0u, 1u}) for (bool unorm : {false, true}) {
                    rt::GCNRes4 sampler{{mode | (((mode + 1) % 8) << 3), 0, linear << 20, (mode % 3) << 30}};
                    for (float u : coordinates) for (float v : coordinates) {
                        const auto optimized = rt::gcn_sample(memory, texture, sampler, unorm, u, v);
                        const auto checked = rt::gcn_sample_at(memory, texture, sampler, unorm, u, v, false, 0);
                        for (unsigned c = 0; c < 4; ++c)
                            assert(rt::gu(optimized[c]) == rt::gu(checked[c]) || (std::isnan(optimized[c]) && std::isnan(checked[c])));
                        ++cases;
                    }
                }
                // Unsupported tiling still returns zero before any unchecked read.
                texture.d[3] &= ~(31u << 20);
                const auto tiled = rt::gcn_sample(memory, texture, rt::GCNRes4{}, false, 0, 0);
                for (unsigned c = 0; c < 4; ++c) assert(tiled[c] == 0);
            }
        }
    }
    {
        // A pitch narrower than the image cannot cover the second micro tile.
        // The last column needs checked loads even if the first tile is backed.
        unsigned char data[8 * 8 * 4] = {};
        const rt::GCNMemory memory{data, base, sizeof(data)};
        const rt::GCNRes8 texture{{unsigned(base >> 8), 10u << 20, 8u | (7u << 14),
                                  (13u << 20) | 0xfacu, 7u << 13, 0, 0, 0}};
        const auto missing = rt::gcn_sample(memory, texture, rt::GCNRes4{}, true, 8.0f, 0.0f);
        for (unsigned c = 0; c < 4; ++c) assert(missing[c] == 0.0f);
        ++cases;
    }
    {
        // gcn_slice: a 2D array's layer, clamped to BASE_ARRAY..LAST_ARRAY, one
        // level 0 surface (rounded to 256 bytes) apart; 2D T#s and layer 0 unchanged.
        rt::GCNRes8 t{{0x1000, 10u << 20, 3u | (1u << 14), (13u << 28) | (8u << 20), (4u << 13), 1u | (3u << 13), 0, 0}};
        // 4x2 8_8_8_8, pitch 5, linear: 40 bytes a layer, 256 once rounded.
        const auto layer2 = rt::gcn_slice(t, 2.2f);
        assert(layer2.d[0] == 0x1002 && layer2.d[1] == t.d[1]);
        assert(rt::gcn_slice(t, 9.0f).d[0] == 0x1003);          // clamped to LAST_ARRAY 3
        assert(rt::gcn_slice(t, -4.0f).d[0] == 0x1001);         // clamped to BASE_ARRAY 1
        rt::GCNRes8 flat = t; flat.d[3] = (9u << 28) | (8u << 20);
        assert(rt::gcn_slice(flat, 2.0f).d[0] == 0x1000);       // a 2D T# has no layers
        rt::GCNRes8 zero = t; zero.d[5] = 3u << 13;
        assert(rt::gcn_slice(zero, 0.0f).d[0] == 0x1000);       // layer 0: the T# itself
        ++cases;
    }
    std::printf("PASS texture footprint: %u exact comparisons, padded pitch, formats, filters, wrap/border, packed/split/truncated/missing ranges\n", cases);
}
