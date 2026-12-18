#pragma once
// Pixels of colour and depth targets as the software renderer stores them:
// CB_COLOR_INFO FORMAT, NUMBER_TYPE and COMP_SWAP to and from four floats
// (or four integers, NUMBER_TYPE 4 and 5). The formats are the Metal
// renderer's (PM4MetalRenderer::targetFormat).
#include "GCNInterpreter.hpp"
#include <cmath>
#include <cstdint>
#include <cstring>

namespace maxps4::gpu {
struct PM4SurfaceFormat {
    unsigned bytes = 0;                 // per pixel; 0: not supported
    unsigned channels = 0;
    unsigned bits[4] = {}, shift[4] = {}; // in memory, for R, G, B, A (after COMP_SWAP)
    unsigned number = 0;

    static PM4SurfaceFormat make(unsigned format, unsigned number, unsigned swap) {
        static const struct { unsigned format, channels, bits[4]; } table[] = {
            {1, 1, {8}}, {2, 1, {16}}, {3, 2, {8, 8}}, {4, 1, {32}}, {5, 2, {16, 16}}, {6, 3, {11, 11, 10}},
            {9, 4, {10, 10, 10, 2}}, {10, 4, {8, 8, 8, 8}}, {11, 2, {32, 32}}, {12, 4, {16, 16, 16, 16}}, {14, 4, {32, 32, 32, 32}}};
        PM4SurfaceFormat f;
        for (const auto& row : table) {
            if (row.format != format) continue;
            const bool integer = number == 4 || number == 5, small = row.bits[0] < 16, wide = row.bits[0] == 32;
            const bool known = number == 7 ? (!small || format == 6) : number == 6 ? format == 10 :
                integer ? format != 6 && format != 9 : number <= 1 ? !wide && format != 6 && !(format == 9 && number) : false;
            if (!known || swap > 3 || (swap && !(format == 9 && swap == 1) && format != 10)) return f;
            // Memory positions of R, G, B, A for COMP_SWAP STD, ALT, STD_REV, ALT_REV.
            static const unsigned order[4][4] = {{0, 1, 2, 3}, {2, 1, 0, 3}, {3, 2, 1, 0}, {1, 2, 3, 0}};
            unsigned at[4] = {}, total = 0;
            for (unsigned k = 0; k < row.channels; ++k) { at[k] = total; total += row.bits[k]; }
            for (unsigned k = 0; k < row.channels; ++k) { f.shift[k] = at[order[swap][k]]; f.bits[k] = row.bits[order[swap][k]]; }
            f.channels = row.channels; f.number = number; f.bytes = total / 8;
            return f;
        }
        return f;
    }
    bool integer() const { return number == 4 || number == 5; }
    bool normalized() const { return number == 0 || number == 6; }

    // Integer formats: the raw bits (sign-extended) in `raw`, `c` left at 0.
    void load(const std::uint8_t* p, float c[4], std::uint32_t raw[4]) const {
        for (unsigned k = 0; k < 4; ++k) { c[k] = k == 3 ? 1.0f : 0.0f; raw[k] = k == 3; }
        for (unsigned k = 0; k < channels; ++k) {
            const std::uint32_t v = get(p, shift[k], bits[k]);
            const std::int32_t s = std::int32_t(v << (32 - bits[k])) >> (32 - bits[k]);
            raw[k] = number == 5 ? std::uint32_t(s) : v;
            if (integer()) { c[k] = 0; continue; }
            if (number == 7) c[k] = bits[k] == 32 ? gcn_detail::f32(v) : expand(v, bits[k] == 16 ? 10 : bits[k] - 5, bits[k] == 16);
            else if (number == 1) c[k] = std::fmax(float(s) / float((1u << (bits[k] - 1)) - 1), -1.0f);
            else {
                c[k] = float(v) / float((1u << bits[k]) - 1);
                if (number == 6 && k < 3) c[k] = gcn_detail::srgbLinear(c[k]);
            }
        }
    }
    // Only the channels of `mask` change.
    void store(std::uint8_t* p, const float c[4], const std::uint32_t raw[4], unsigned mask) const {
        for (unsigned k = 0; k < channels; ++k) {
            if (!((mask >> k) & 1)) continue;
            std::uint32_t v;
            if (integer()) v = raw[k];
            else if (number == 7) v = bits[k] == 32 ? gcn_detail::u32(c[k]) : pack(c[k], bits[k] == 16 ? 10 : bits[k] - 5, bits[k] == 16);
            else {
                float x = std::isnan(c[k]) ? 0.0f : std::fmin(std::fmax(c[k], number == 1 ? -1.0f : 0.0f), 1.0f);
                if (number == 6 && k < 3) x = x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1 / 2.4f) - 0.055f;
                v = std::uint32_t(std::lround(x * float((1u << (bits[k] - (number == 1))) - 1)));
            }
            put(p, shift[k], bits[k], v);
        }
    }

private:
    static std::uint32_t maskOf(unsigned bits) { return bits == 32 ? ~0u : (1u << bits) - 1; }
    // Channels of 8, 16 and 32 bits are byte aligned; the packed ones share one 32-bit word.
    static std::uint32_t get(const std::uint8_t* p, unsigned shift, unsigned bits) {
        std::uint32_t v = 0;
        if (bits % 8 == 0 && shift % 8 == 0) { std::memcpy(&v, p + shift / 8, bits / 8); return v; }
        std::memcpy(&v, p, 4);
        return (v >> shift) & maskOf(bits);
    }
    static void put(std::uint8_t* p, unsigned shift, unsigned bits, std::uint32_t v) {
        if (bits % 8 == 0 && shift % 8 == 0) { std::memcpy(p + shift / 8, &v, bits / 8); return; }
        std::uint32_t word;
        std::memcpy(&word, p, 4);
        word = (word & ~(maskOf(bits) << shift)) | (v & maskOf(bits)) << shift;
        std::memcpy(p, &word, 4);
    }
    // Floats with a 5-bit exponent: 16-bit (signed), 11 and 10-bit (unsigned, negatives become 0).
    static float expand(std::uint32_t v, unsigned mantissa, bool sign) {
        const std::uint32_t e = (v >> mantissa) & 31, m = v & ((1u << mantissa) - 1);
        float x = e == 31 ? (m ? std::nanf("") : INFINITY) :
            e ? std::ldexp(float(m + (1u << mantissa)), int(e) - 15 - int(mantissa)) : std::ldexp(float(m), -14 - int(mantissa));
        return sign && (v >> (mantissa + 5)) & 1 ? -x : x;
    }
    static std::uint32_t pack(float x, unsigned mantissa, bool sign) {
        const std::uint32_t infinity = 31u << mantissa, negative = sign && std::signbit(x) ? 1u << (mantissa + 5) : 0;
        if (std::isnan(x)) return infinity | 1;
        if (!sign && x < 0) return 0;
        const float a = std::fabs(x);
        if (a >= 65536.0f) return negative | infinity;
        if (a < std::ldexp(1.0f, -14)) return negative | std::uint32_t(std::lrint(std::ldexp(a, 14 + int(mantissa))));
        const int e = std::ilogb(a);
        const std::uint32_t m = std::uint32_t(std::lrint(std::ldexp(a, int(mantissa) - e))); // may carry into the exponent
        return negative | std::min((std::uint32_t(e + 14) << mantissa) + m, infinity);
    }
};
} // namespace maxps4::gpu
