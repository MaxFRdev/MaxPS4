// Runtime helpers shared verbatim by the C++ and Metal builds of translated
// GCN programs. Write only the common subset of C++ and MSL here: scalar
// types, functional casts, local arrays, no pointers, no std::, no
// preprocessor lines inside the macro. Semantics mirror GCNInterpreter.hpp.
#define GCN_BC1_SOURCE(...) GCN_SHARED_SOURCE(__VA_ARGS__)
#include "GCNBC1Shared.inc"
#undef GCN_BC1_SOURCE
GCN_SHARED_SOURCE(
GCN_FN uint gcn_f16rtz(float f) {
    uint x = gu(f); uint sign = (x >> 16) & 0x8000u; uint biased = (x >> 23) & 0xffu; uint mant = x & 0x7fffffu;
    if (biased == 0xffu) return mant != 0u ? 0x7e00u : sign | 0x7c00u; // a NaN's sign is the host's: dropped
    int e = int(biased) - 112;
    if (e >= 31) return sign | 0x7bffu;
    if (e <= 0) { if (e < -10) return sign; mant |= 0x800000u; return sign | (mant >> uint(14 - e)); }
    return sign | (uint(e) << 10) | (mant >> 13);
}
GCN_FN float gcn_f16(uint h) {
    uint sign = (h & 0x8000u) << 16; uint e = (h >> 10) & 0x1fu; uint m = h & 0x3ffu;
    if (e == 0u) { float v = gcn_ldexp(float(m), -24); return sign != 0u ? -v : v; }
    if (e == 31u) return gf(sign | 0x7f800000u | (m << 13));
    return gf(sign | ((e + 112u) << 23) | (m << 13));
}
GCN_FN uint gcn_cvt_u32(float f) {
    if (gcn_isnan(f) || f <= 0.0f) return 0u;
    if (f >= 4294967295.0f) return 0xffffffffu;
    return uint(f);
}
GCN_FN int gcn_cvt_i32(float f) {
    if (gcn_isnan(f)) return 0;
    if (f <= -2147483648.0f) return int(0x80000000u);
    if (f >= 2147483647.0f) return 2147483647;
    return int(f);
}
GCN_FN uint gcn_finish(uint r, uint omod, bool clamp) {
    float f = gf(r);
    if (omod == 1u) f = f * 2.0f; else if (omod == 2u) f = f * 4.0f; else if (omod == 3u) f = f * 0.5f;
    if (clamp) f = gcn_fmin(gcn_fmax(f, 0.0f), 1.0f);
    return gu(f);
}
GCN_FN bool gcn_cmpf(uint cond, float a, float b) {
    bool lt = a < b; bool eq = a == b; bool gt = a > b; bool un = gcn_isnan(a) || gcn_isnan(b);
    if (cond == 0u) return false;      if (cond == 1u) return lt;
    if (cond == 2u) return eq;         if (cond == 3u) return a <= b;
    if (cond == 4u) return gt;         if (cond == 5u) return lt || gt;
    if (cond == 6u) return a >= b;     if (cond == 7u) return !un;
    if (cond == 8u) return un;         if (cond == 9u) return !(a >= b);
    if (cond == 10u) return !(lt || gt); if (cond == 11u) return !gt;
    if (cond == 12u) return !(a <= b); if (cond == 13u) return !eq;
    if (cond == 14u) return !lt;
    return true;
}
// ---- 64-bit floats ----
// Apple GPUs have no double: an f64 stays its binary64 bits in a register
// pair. Conversions, compares, classes, ldexp/frexp, truncation and rounding
// work on those bits exactly; arithmetic goes through float (its precision).
// Denormal doubles read as zero, as the hardware flushes them by default.
GCN_FN bool gcn_d_nan(ulong d) { return ((d >> 52) & 0x7fful) == 0x7fful && (d & 0xffffffffffffful) != 0ul; }
// n * 2^e as binary64 bits, rounded to nearest even (zero below the normal range).
GCN_FN ulong gcn_d_make(ulong n, int e, bool negative) {
    ulong sign = negative ? 0x8000000000000000ul : 0ul;
    if (n == 0ul) return sign;
    uint high = uint(n >> 32);
    int top = high != 0u ? 63 - int(gcn_ffbh(high)) : 31 - int(gcn_ffbh(uint(n)));
    int exponent = top + e;
    ulong m = n;
    if (top > 52) {
        uint shift = uint(top - 52);
        ulong rest = n & ((1ul << shift) - 1ul), mid = 1ul << (shift - 1u);
        m = n >> shift;
        if (rest > mid || (rest == mid && (m & 1ul) != 0ul)) { m += 1ul; if (m == (1ul << 53)) { m >>= 1; exponent += 1; } }
    } else m = n << uint(52 - top);
    if (exponent > 1023) return sign | 0x7ff0000000000000ul;
    if (exponent < -1022) return sign;
    return sign | (ulong(exponent + 1023) << 52) | (m & 0xffffffffffffful);
}
GCN_FN ulong gcn_f2d(float f) {
    uint b = gu(f); bool negative = (b >> 31) != 0u; uint e = (b >> 23) & 0xffu; uint m = b & 0x7fffffu;
    if (e == 0xffu) return (negative ? 0x8000000000000000ul : 0ul) | 0x7ff0000000000000ul | (ulong(m) << 29);
    if (e == 0u) return gcn_d_make(ulong(m), -149, negative);
    return (negative ? 0x8000000000000000ul : 0ul) | (ulong(e + 896u) << 52) | (ulong(m) << 29);
}
GCN_FN float gcn_d2f(ulong d) {
    uint sign = uint(d >> 63) << 31; uint e = uint(d >> 52) & 0x7ffu; ulong m = d & 0xffffffffffffful;
    if (e == 0x7ffu) return gf(sign | 0x7f800000u | (m != 0ul ? 0x400000u | uint(m >> 29) : 0u));
    if (e == 0u) return gf(sign);
    ulong full = m | (1ul << 52);
    int fe = int(e) - 896;
    if (fe >= 255) return gf(sign | 0x7f800000u);
    uint shift = fe > 0 ? 29u : uint(30 - fe);
    if (shift > 54u) return gf(sign);
    ulong q = full >> shift, rest = full & ((1ul << shift) - 1ul), mid = 1ul << (shift - 1u);
    if (rest > mid || (rest == mid && (q & 1ul) != 0ul)) q += 1ul;
    uint bits = fe > 0 ? (uint(fe - 1) << 23) + uint(q) : uint(q);
    return gf(sign | (bits >= 0x7f800000u ? 0x7f800000u : bits));
}
GCN_FN ulong gcn_i2d(int i) { return gcn_d_make(i < 0 ? ulong(0u - uint(i)) : ulong(i), 0, i < 0); }
GCN_FN ulong gcn_u2d(uint u) { return gcn_d_make(ulong(u), 0, false); }
// The integer part's magnitude (toward zero), saturated past 2^63.
GCN_FN ulong gcn_d_whole(ulong d) {
    int e = int(uint(d >> 52) & 0x7ffu) - 1023;
    if (e < 0) return 0ul;
    if (e > 62) return 0xfffffffffffffffful;
    ulong full = (d & 0xffffffffffffful) | (1ul << 52);
    return e >= 52 ? full << uint(e - 52) : full >> uint(52 - e);
}
// v_cvt_i32_f64 / v_cvt_u32_f64: toward zero, saturated, NaN 0.
GCN_FN uint gcn_d2i(ulong d) {
    if (gcn_d_nan(d)) return 0u;
    ulong m = gcn_d_whole(d);
    if ((d >> 63) != 0ul) return m >= 0x80000000ul ? 0x80000000u : 0u - uint(m);
    return m > 0x7ffffffful ? 0x7fffffffu : uint(m);
}
GCN_FN uint gcn_d2u(ulong d) {
    if (gcn_d_nan(d) || (d >> 63) != 0ul) return 0u;
    ulong m = gcn_d_whole(d);
    return m > 0xfffffffful ? 0xffffffffu : uint(m);
}
// Rounding to an integer: 0 toward zero, 1 down, 2 up, 3 nearest even.
GCN_FN ulong gcn_d_round(ulong d, uint mode) {
    int e = int(uint(d >> 52) & 0x7ffu) - 1023;
    bool negative = (d >> 63) != 0ul;
    if (e >= 52) return d;
    if ((d & 0x7ffffffffffffffful) == 0ul) return d;
    ulong one = negative ? 0xbff0000000000000ul : 0x3ff0000000000000ul, zero = negative ? 0x8000000000000000ul : 0ul;
    if (e < 0) {
        if (mode == 1u) return negative ? one : zero;
        if (mode == 2u) return negative ? zero : one;
        if (mode == 3u) return e == -1 && (d & 0xffffffffffffful) != 0ul ? one : zero;
        return zero;
    }
    ulong full = (d & 0xffffffffffffful) | (1ul << 52);
    uint drop = uint(52 - e);
    ulong whole = full >> drop, part = full & ((1ul << drop) - 1ul), mid = 1ul << (drop - 1u);
    bool up = mode == 1u ? negative && part != 0ul : mode == 2u ? !negative && part != 0ul :
              mode == 3u ? part > mid || (part == mid && (whole & 1ul) != 0ul) : false;
    return gcn_d_make(whole + (up ? 1ul : 0ul), 0, negative);
}
// v_fract_f64: d - floor(d), exactly, below 1 (infinities give NaN).
GCN_FN ulong gcn_d_fract(ulong d) {
    int e = int(uint(d >> 52) & 0x7ffu) - 1023;
    if (e == 1024) return gcn_d_nan(d) ? d : 0x7ff8000000000000ul;
    if (e >= 52 || (d & 0x7ffffffffffffffful) == 0ul || e < -1022) return 0ul;
    bool negative = (d >> 63) != 0ul;
    ulong full = (d & 0xffffffffffffful) | (1ul << 52);
    if (e < 0) {
        if (!negative) return d;
        ulong r;
        if (e >= -11) r = gcn_d_make((1ul << uint(52 - e)) - full, e - 52, false); // 1 - |d|, one rounding
        else {
            // 1 - |d| in units of 2^-53 (its exponent is -1): 2^53 - full * 2^(e+1),
            // rounded to nearest even.
            uint shift = uint(-(e + 1));
            if (shift >= 64u) return 0x3feffffffffffffful;
            ulong n = (1ul << 53) - (full >> shift), rest = full & ((1ul << shift) - 1ul), mid = 1ul << (shift - 1u);
            ulong m = rest == 0ul || rest < mid ? n : rest > mid ? n - 1ul : ((n & 1ul) == 0ul ? n : n - 1ul);
            r = gcn_d_make(m, -53, false);
        }
        return r >= 0x3ff0000000000000ul ? 0x3feffffffffffffful : r;
    }
    uint drop = uint(52 - e);
    ulong part = full & ((1ul << drop) - 1ul);
    if (part == 0ul) return 0ul;
    return gcn_d_make(negative ? (1ul << drop) - part : part, -int(drop), false);
}
GCN_FN ulong gcn_d_ldexp(ulong d, int n) {
    ulong sign = d & 0x8000000000000000ul; uint e = uint(d >> 52) & 0x7ffu;
    if (e == 0x7ffu || (d & 0x7ffffffffffffffful) == 0ul) return d;
    if (e == 0u) return sign;
    int ne = int(e) + (n > 4096 ? 4096 : n < -4096 ? -4096 : n);
    if (ne >= 0x7ff) return sign | 0x7ff0000000000000ul;
    if (ne <= 0) return sign;
    return (d & 0x800ffffffffffffful) | (ulong(ne) << 52);
}
GCN_FN ulong gcn_d_frexp_mant(ulong d) {
    uint e = uint(d >> 52) & 0x7ffu;
    if (e == 0x7ffu || (d & 0x7ffffffffffffffful) == 0ul) return d;
    if (e == 0u) return d & 0x8000000000000000ul;
    return (d & 0x800ffffffffffffful) | (1022ul << 52);
}
GCN_FN uint gcn_d_frexp_exp(ulong d) {
    uint e = uint(d >> 52) & 0x7ffu;
    return e == 0x7ffu || e == 0u ? 0u : uint(int(e) - 1022);
}
// Compares as gcn_cmpf, on the bits (both zeros equal, NaN unordered).
GCN_FN bool gcn_cmpd(uint cond, ulong a, ulong b) {
    bool un = gcn_d_nan(a) || gcn_d_nan(b);
    ulong ka = (a & 0x7ffffffffffffffful) == 0ul ? 0x8000000000000000ul : (a >> 63) != 0ul ? ~a : a | 0x8000000000000000ul;
    ulong kb = (b & 0x7ffffffffffffffful) == 0ul ? 0x8000000000000000ul : (b >> 63) != 0ul ? ~b : b | 0x8000000000000000ul;
    bool lt = !un && ka < kb; bool eq = !un && ka == kb; bool gt = !un && ka > kb;
    if (cond == 0u) return false;       if (cond == 1u) return lt;
    if (cond == 2u) return eq;          if (cond == 3u) return lt || eq;
    if (cond == 4u) return gt;          if (cond == 5u) return lt || gt;
    if (cond == 6u) return gt || eq;    if (cond == 7u) return !un;
    if (cond == 8u) return un;          if (cond == 9u) return !(gt || eq);
    if (cond == 10u) return !(lt || gt); if (cond == 11u) return !gt;
    if (cond == 12u) return !(lt || eq); if (cond == 13u) return !eq;
    if (cond == 14u) return !lt;
    return true;
}
GCN_FN bool gcn_classd(ulong d, uint mask) {
    bool negative = (d >> 63) != 0ul; uint e = uint(d >> 52) & 0x7ffu; ulong m = d & 0xffffffffffffful; uint c;
    if (e == 0x7ffu && m != 0ul) c = (m & 0x8000000000000ul) != 0ul ? 1u : 0u;
    else if (e == 0x7ffu) c = negative ? 2u : 9u;
    else if (e == 0u && m == 0ul) c = negative ? 5u : 6u;
    else if (e == 0u) c = negative ? 4u : 7u;
    else c = negative ? 3u : 8u;
    return ((mask >> c) & 1u) != 0u;
}
GCN_FN ulong gcn_d_min(ulong a, ulong b) { if (gcn_d_nan(a)) return b; if (gcn_d_nan(b)) return a; return gcn_cmpd(1u, b, a) ? b : a; }
GCN_FN ulong gcn_d_max(ulong a, ulong b) { if (gcn_d_nan(a)) return b; if (gcn_d_nan(b)) return a; return gcn_cmpd(4u, b, a) ? b : a; }
GCN_FN bool gcn_class(float f, uint mask) {
    uint x = gu(f); bool neg = (x >> 31) != 0u; uint e = (x >> 23) & 0xffu; uint m = x & 0x7fffffu; uint c;
    if (e == 0xffu && m != 0u) c = (x & 0x400000u) != 0u ? 1u : 0u;
    else if (e == 0xffu) c = neg ? 2u : 9u;
    else if (e == 0u && m == 0u) c = neg ? 5u : 6u;
    else if (e == 0u) c = neg ? 4u : 7u;
    else c = neg ? 3u : 8u;
    return ((mask >> c) & 1u) != 0u;
}
GCN_FN uint gcn_cube(uint op, float x, float y, float z) {
    float ax = x < 0.0f ? -x : x; float ay = y < 0.0f ? -y : y; float az = z < 0.0f ? -z : z;
    float id; float sc; float tc; float ma;
    if (az >= ax && az >= ay) { id = z < 0.0f ? 5.0f : 4.0f; sc = z < 0.0f ? -x : x; tc = -y; ma = 2.0f * z; }
    else if (ay >= ax) { id = y < 0.0f ? 3.0f : 2.0f; sc = x; tc = y < 0.0f ? -z : z; ma = 2.0f * y; }
    else { id = x < 0.0f ? 1.0f : 0.0f; sc = x < 0.0f ? z : -z; tc = -y; ma = 2.0f * x; }
    return gu(op == 324u ? id : op == 325u ? sc : op == 326u ? tc : ma);
}
GCN_FN int gcn_mini(int a, int b) { return a < b ? a : b; }
GCN_FN int gcn_maxi(int a, int b) { return a > b ? a : b; }
GCN_FN uint gcn_minu(uint a, uint b) { return a < b ? a : b; }
GCN_FN uint gcn_maxu(uint a, uint b) { return a > b ? a : b; }
GCN_FN uint gcn_sel(uint sel, uint4 c, uint one) {
    if (sel >= 4u) return c[sel - 4u];
    return sel == 1u ? one : 0u;
}
GCN_FN uint gcn_convert(uint raw, uint bits, uint nfmt) {
    uint maxv = bits == 32u ? 0xffffffffu : ((1u << bits) - 1u);
    int sraw = bits == 32u ? int(raw) : (int(raw << (32u - bits)) >> (32u - bits));
    if (nfmt == 0u) return gu(bits == 32u ? float(raw) / 4294967295.0f : float(raw) / float(maxv));
    if (nfmt == 1u || nfmt == 6u) return gu(gcn_fmax(float(sraw) / float(maxv >> 1), -1.0f));
    if (nfmt == 2u) return gu(float(raw));
    if (nfmt == 3u) return gu(float(sraw));
    if (nfmt == 5u) return uint(sraw);
    if (nfmt == 7u && bits == 16u) return gu(gcn_f16(raw));
    return raw;
}
// An sRGB channel (NFMT 9) to linear, as the texture unit converts it.
GCN_FN float gcn_srgb_linear(float c) {
    return c <= 0.04045f ? c / 12.92f : gcn_exp2(2.4f * gcn_log2((c + 0.055f) / 1.055f));
}
// An unsigned 10- or 11-bit float (5 exponent bits, `mbits` mantissa bits).
GCN_FN uint gcn_ufloat(uint raw, uint mbits) {
    uint e = raw >> mbits; uint m = raw & ((1u << mbits) - 1u);
    if (e == 31u) return m != 0u ? 0x7fc00000u : 0x7f800000u;
    if (e == 0u) return gu(gcn_ldexp(float(m), -14 - int(mbits)));
    return gu(gcn_ldexp(float(m + (1u << mbits)), int(e) - 15 - int(mbits)));
}
// Packed buffer data formats, x in the low bits: 6 10_11_11 (x and y 11 bits,
// z 10), 7 11_11_10 (x 10, y and z 11), 9 2_10_10_10 (x, y, z 10, w 2).
GCN_FN uint gcn_packed_width(uint dfmt, uint c) {
    if (dfmt == 9u) return c < 3u ? 10u : c == 3u ? 2u : 0u;
    if (dfmt == 6u) return c < 2u ? 11u : c == 2u ? 10u : 0u;
    if (dfmt == 7u) return c == 0u ? 10u : c < 3u ? 11u : 0u;
    return 0u;
}
GCN_FN uint gcn_packed_component(uint word, uint dfmt, uint c, uint nfmt) {
    uint shift = 0u; for (uint k = 0u; k < c; ++k) shift += gcn_packed_width(dfmt, k);
    uint width = gcn_packed_width(dfmt, c);
    uint raw = (word >> shift) & ((1u << width) - 1u);
    if (nfmt == 7u) return width > 5u ? gcn_ufloat(raw, width - 5u) : gu(float(raw));
    return gcn_convert(raw, width, nfmt);
}
// Unpacked layouts shared by buffer formats and integer image loads.
GCN_FN void gcn_component_layout(uint dfmt, GCN_THREAD uint& channels, GCN_THREAD uint& bits) {
    channels = 0u; bits = 32u;
    if (dfmt == 1u) { channels = 1u; bits = 8u; } else if (dfmt == 2u) { channels = 1u; bits = 16u; }
    else if (dfmt == 3u) { channels = 2u; bits = 8u; } else if (dfmt == 4u) { channels = 1u; bits = 32u; }
    else if (dfmt == 5u) { channels = 2u; bits = 16u; } else if (dfmt == 10u) { channels = 4u; bits = 8u; }
    else if (dfmt == 11u) { channels = 2u; bits = 32u; } else if (dfmt == 12u) { channels = 4u; bits = 16u; }
    else if (dfmt == 13u) { channels = 3u; bits = 32u; } else if (dfmt == 14u) { channels = 4u; bits = 32u; }
}
// buffer_load_format_*: V# data/number format and DST_SEL applied.
GCN_FN uint4 gcn_buffer_format(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen) {
    uint4 out;
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32); // 44 bits, then the memory type
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint dfmt = (r.d[3] >> 15) & 15u; uint nfmt = (r.d[3] >> 12) & 7u;
    uint channels, bits;
    gcn_component_layout(dfmt, channels, bits);
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    ulong address = base + soffset + inst + ulong(idx) * stride + off;
    uint4 comp = uint4(0u, 0u, 0u, 0u);
    // Packed normals and colours (2_10_10_10, 10_11_11, 11_11_10): one dword.
    bool packed = dfmt == 6u || dfmt == 7u || dfmt == 9u;
    uint word = packed && inside ? gcn_ld32(M, address) : 0u;
    // The element's channels found in one range at once: a vertex fetch of
    // four floats searched the draw's ranges four times (the city's
    // G-buffer pass, ~2000 draws, spent 20 ms of GPU in its vertex programs).
    ulong element = 0ul;
    if (!packed && inside && channels != 0u && gcn_locate(M, address, ulong(channels) * (bits / 8u), element)) {
        for (uint c = 0u; c < channels; ++c) {
            ulong o = element + c * (bits / 8u);
            uint raw = bits == 32u ? gcn_packed32(M, o) : bits == 16u ? gcn_packed16(M, o) : gcn_packed8(M, o);
            comp[c] = gcn_convert(raw, bits, nfmt);
        }
        channels = 0u; // read
    }
    for (uint c = 0u; c < 4u; ++c) {
        uint raw = 0u;
        if (packed) { if (inside && gcn_packed_width(dfmt, c) != 0u) comp[c] = gcn_packed_component(word, dfmt, c, nfmt); }
        else if (inside && c < channels) {
            ulong at = address + c * (bits / 8u);
            raw = bits == 32u ? gcn_ld32(M, at) : bits == 16u ? gcn_ld16(M, at) : gcn_ld8(M, at);
            comp[c] = gcn_convert(raw, bits, nfmt);
        }
    }
    uint one = (nfmt == 4u || nfmt == 5u) ? 1u : 0x3f800000u;
    for (uint c = 0u; c < 4u; ++c) out[c] = gcn_sel((r.d[3] >> (3u * c)) & 7u, comp, one);
    return out;
}
GCN_FN uint gcn_buffer_dword(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen, uint n) {
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32); // 44 bits, then the memory type
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    if (!inside) return 0u;
    return gcn_ld32(M, base + soffset + inst + ulong(idx) * stride + off + 4u * n);
}
// buffer_load_ubyte / sbyte / ushort / sshort: one byte or short at the
// dword path's address, zero- or sign-extended (0 outside the buffer).
GCN_FN uint gcn_buffer_bytes(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen,
                             uint bytes, bool sign) {
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32); // 44 bits, then the memory type
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    if (!inside) return 0u;
    ulong at = base + soffset + inst + ulong(idx) * stride + off;
    uint raw = bytes == 1u ? gcn_ld8(M, at) : gcn_ld16(M, at);
    uint top = bytes == 1u ? 0x80u : 0x8000u;
    return sign && (raw & top) != 0u ? raw | ~(top * 2u - 1u) : raw;
}
// The inverse of gcn_convert: a register value as `bits` bits of format nfmt.
GCN_FN uint gcn_pack(uint value, uint bits, uint nfmt) {
    uint top = bits == 32u ? 0xffffffffu : (1u << bits) - 1u;
    float f = gf(value);
    if (nfmt == 0u) return bits == 32u ? value : uint(gcn_rint(gcn_fmin(gcn_fmax(f, 0.0f), 1.0f) * float(top))) & top;
    if (nfmt == 1u) {
        if (bits == 32u) return value;
        float scale = float(top >> 1);
        return uint(int(gcn_rint(gcn_fmin(gcn_fmax(f, -1.0f), 1.0f) * scale))) & top;
    }
    if (nfmt == 2u) return uint(gcn_fmax(f, 0.0f)) & top;
    if (nfmt == 3u) return uint(int(f)) & top;
    if (nfmt == 7u && bits == 16u) return gcn_f16rtz(f);
    return value & top;
}
GCN_FN void gcn_store_bits(GCNMemory M, ulong at, uint bits, uint raw) {
    if (bits == 32u) gcn_st32(M, at, raw); else if (bits == 16u) gcn_st16(M, at, raw); else gcn_st8(M, at, raw);
}
// buffer_store_format_*: `count` components (x, xy, xyz, xyzw) of `value`.
GCN_FN void gcn_buffer_store_format(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen,
                                    uint4 value, uint count) {
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32); // 44 bits, then the memory type
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint dfmt = (r.d[3] >> 15) & 15u; uint nfmt = (r.d[3] >> 12) & 7u;
    uint channels, bits;
    gcn_component_layout(dfmt, channels, bits);
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    if (!inside) return;
    ulong address = base + soffset + inst + ulong(idx) * stride + off;
    for (uint c = 0u; c < channels && c < count; ++c)
        gcn_store_bits(M, address + c * (bits / 8u), bits, gcn_pack(value[c], bits, nfmt));
}
GCN_FN void gcn_buffer_store_dword(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen,
                                   uint n, uint value) {
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32); // 44 bits, then the memory type
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    if (inside) gcn_st32(M, base + soffset + inst + ulong(idx) * stride + off + 4u * n, value);
}
// buffer_atomic_* on one dword, the value before it returned (0 outside the
// buffer). GCNAtomic kinds: 0 swap, 1 cmpswap (cmp = the second data
// register), 2 add, 3 sub, 4 smin, 5 umin, 6 smax, 7 umax, 8 and, 9 or,
// 10 xor, 11 inc, 12 dec, 13 fcmpswap, 14 fmin, 15 fmax.
GCN_FN uint gcn_buffer_atomic(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen,
                              uint kind, uint src, uint cmp) {
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32);
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    if (!inside) return 0u;
    return gcn_atomic32(M, base + soffset + inst + ulong(idx) * stride + off, kind, src, cmp);
}
GCN_FN void gcn_buffer_store_bytes(GCNMemory M, GCNRes4 r, uint index, uint voffset, uint soffset, uint inst, bool idxen, bool offen,
                                   uint value, uint bytes) {
    ulong base = ulong(r.d[0]) | (ulong(r.d[1] & 0xfffu) << 32); // 44 bits, then the memory type
    uint stride = (r.d[1] >> 16) & 0x3fffu; uint records = r.d[2];
    uint idx = idxen ? index : 0u; uint off = offen ? voffset : 0u;
    bool inside = stride != 0u ? idx < records : ulong(inst) + off < ulong(records);
    if (inside) gcn_store_bits(M, base + soffset + inst + ulong(idx) * stride + off, bytes * 8u, value);
}
GCN_FN float4 gcn_texture_swizzle(GCNRes8 t, float4 value) {
    uint4 c; for (uint k = 0u; k < 4u; ++k) c[k] = gu(value[k]);
    return float4(gf(gcn_sel(t.d[3] & 7u, c, 0x3f800000u)), gf(gcn_sel((t.d[3] >> 3) & 7u, c, 0x3f800000u)),
                  gf(gcn_sel((t.d[3] >> 6) & 7u, c, 0x3f800000u)), gf(gcn_sel((t.d[3] >> 9) & 7u, c, 0x3f800000u)));
}
// 1D micro tiling, as GCNTiling.hpp: tiling 5, 9 and 13, 8x8-element tiles.
GCN_FN bool gcn_micro_tiled(uint tiling) { return tiling == 5u || tiling == 9u || tiling == 13u; }
// 2D thin macro tiling (10, 14) of 1, 2, 4, 8 or 16-byte elements: GCNTiling.hpp's
// gcnMacroOffset (AddrLib, as shadPS4's tiling.comp computes it for PS4).
GCN_FN bool gcn_macro_tiled(uint tiling, uint bytes) {
    return (tiling == 10u || tiling == 14u) && (bytes == 1u || bytes == 2u || bytes == 4u || bytes == 8u || bytes == 16u);
}
GCN_FN bool gcn_tiling_readable(uint tiling, uint bytes) { return tiling == 8u || gcn_micro_tiled(tiling) || gcn_macro_tiled(tiling, bytes); }
GCN_FN uint gcn_macro_mode(uint bytes) { return bytes == 1u ? 0u : bytes == 2u ? 1u : bytes == 4u ? 2u : bytes == 8u ? 3u : 4u; }
GCN_FN uint gcn_macro_banks(uint bytes) { return gcn_macro_mode(bytes) == 4u ? 8u : 16u; }
GCN_FN uint gcn_macro_bank_height(uint bytes) { uint m = gcn_macro_mode(bytes); return m == 0u ? 4u : m == 1u ? 2u : 1u; }
GCN_FN uint gcn_macro_pitch(uint bytes) { uint m = gcn_macro_mode(bytes); return 64u * (m == 0u ? 4u : m == 4u ? 1u : 2u); }
GCN_FN uint gcn_macro_height(uint bytes) {
    uint m = gcn_macro_mode(bytes); return 8u * gcn_macro_bank_height(bytes) * gcn_macro_banks(bytes) / (m == 0u ? 4u : m == 4u ? 1u : 2u);
}
// A macro tile's bytes in one pipe and bank.
GCN_FN ulong gcn_macro_share(uint bytes) {
    return 64ul * bytes * (gcn_macro_pitch(bytes) / 8u) * (gcn_macro_height(bytes) / 8u) / (8u * gcn_macro_banks(bytes));
}
GCN_FN uint gcn_micro_index(uint tiling, uint x, uint y, uint bytes) {
    uint x0 = x & 1u; uint x1 = (x >> 1) & 1u; uint x2 = (x >> 2) & 1u;
    uint y0 = y & 1u; uint y1 = (y >> 1) & 1u; uint y2 = (y >> 2) & 1u;
    uint index = x0 | (y0 << 1) | (x1 << 2) | (y1 << 3) | (x2 << 4) | (y2 << 5);
    if (tiling == 9u || tiling == 10u) {
        if (bytes == 1u) index = x0 | (x1 << 1) | (x2 << 2) | (y1 << 3) | (y0 << 4) | (y2 << 5);
        else if (bytes == 2u) index = x0 | (x1 << 1) | (x2 << 2) | (y0 << 3) | (y1 << 4) | (y2 << 5);
        else if (bytes == 4u) index = x0 | (x1 << 1) | (y0 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
        else if (bytes == 8u) index = x0 | (y0 << 1) | (x1 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
        else index = y0 | (x0 << 1) | (x1 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
    }
    return index;
}
// Out of line: inlined at every texel read it made the software sampler 70%
// slower to compile at first draw on the CI's GPU; only macro-tiled reads call it.
GCN_OUTLINE ulong gcn_macro_offset(uint tiling, uint x, uint y, uint pitch, uint bytes) {
    uint mp = gcn_macro_pitch(bytes); uint mh = gcn_macro_height(bytes); uint banks = gcn_macro_banks(bytes); uint bh = gcn_macro_bank_height(bytes);
    ulong element = ulong(gcn_micro_index(tiling, x, y, bytes)) * bytes;
    ulong perRow = (pitch + mp - 1u) / mp;
    ulong total = (ulong(y / mh) * perRow + x / mp) * gcn_macro_share(bytes) + element + ulong((y / 8u) % bh) * 64ul * bytes;
    uint tx = x / 8u; uint ty = y / 8u;
    uint pipe = ((tx ^ ty ^ (tx >> 1)) & 1u) | ((((tx >> 1) ^ (ty >> 1)) & 1u) << 1) | ((((tx >> 2) ^ (ty >> 2)) & 1u) << 2);
    uint bx = x / 64u; uint by = y / 8u / bh;
    uint bank = 0u; uint bankBits = 4u;
    if (banks == 16u) {
        bank = (((bx) ^ (by >> 3)) & 1u) | ((((bx >> 1) ^ (by >> 2) ^ (by >> 3)) & 1u) << 1) | ((((bx >> 2) ^ (by >> 1)) & 1u) << 2) |
               ((((bx >> 3) ^ by) & 1u) << 3);
    } else {
        bank = (((bx) ^ (by >> 2)) & 1u) | ((((bx >> 1) ^ (by >> 1) ^ (by >> 2)) & 1u) << 1) | ((((bx >> 2) ^ by) & 1u) << 2);
        bankBits = 3u;
    }
    return (total & 255ul) | (ulong(pipe) << 8) | (ulong(bank) << 11) | ((total >> 8) << (11u + bankBits));
}
GCN_FN ulong gcn_element_offset(uint tiling, uint x, uint y, uint pitch, uint bytes) {
    if (gcn_macro_tiled(tiling, bytes)) return gcn_macro_offset(tiling, x, y, pitch, bytes);
    if (!gcn_micro_tiled(tiling)) return (ulong(y) * pitch + x) * bytes;
    uint x0 = x & 1u; uint x1 = (x >> 1) & 1u; uint x2 = (x >> 2) & 1u;
    uint y0 = y & 1u; uint y1 = (y >> 1) & 1u; uint y2 = (y >> 2) & 1u;
    uint index = x0 | (y0 << 1) | (x1 << 2) | (y1 << 3) | (x2 << 4) | (y2 << 5);
    if (tiling == 9u) {
        if (bytes == 1u) index = x0 | (x1 << 1) | (x2 << 2) | (y1 << 3) | (y0 << 4) | (y2 << 5);
        else if (bytes == 2u) index = x0 | (x1 << 1) | (x2 << 2) | (y0 << 3) | (y1 << 4) | (y2 << 5);
        else if (bytes == 4u) index = x0 | (x1 << 1) | (y0 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
        else if (bytes == 8u) index = x0 | (y0 << 1) | (x1 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
        else index = y0 | (x0 << 1) | (x1 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
    }
    ulong tile = ulong(y >> 3) * ((pitch + 7u) >> 3) + (x >> 3);
    return (tile * 64ul + index) * bytes;
}
GCN_FN ulong gcn_surface_bytes(uint tiling, uint pitch, uint height, uint bytes) {
    if (gcn_macro_tiled(tiling, bytes))
        return ulong((pitch + gcn_macro_pitch(bytes) - 1u) / gcn_macro_pitch(bytes)) * ((height + gcn_macro_height(bytes) - 1u) / gcn_macro_height(bytes)) *
               gcn_macro_share(bytes) * 8ul * gcn_macro_banks(bytes);
    if (!gcn_micro_tiled(tiling)) return ulong(pitch) * height * bytes;
    return ulong((pitch + 7u) >> 3) * ((height + 7u) >> 3) * 64ul * bytes;
}
// Byte size of an uncompressed texel. Block-compressed formats count blocks instead.
GCN_FN uint gcn_texel_bytes(uint dfmt) {
    if (dfmt == 1u) return 1u;
    if (dfmt == 2u || dfmt == 3u || (dfmt >= 16u && dfmt <= 19u)) return 2u;
    if (dfmt == 11u || dfmt == 12u) return 8u;
    if (dfmt == 13u) return 12u;
    if (dfmt == 14u) return 16u;
    return 4u;
}
// One slice of a 2D array or a cube (T# TYPE 13 or 11), from the instruction's
// slice coordinate (DA set), between BASE_ARRAY and LAST_ARRAY: the T# moved
// to that slice, each slice one level 0 surface rounded to 256 bytes. Slice
// 0 keeps the T# itself, so a Metal texture bound for it still matches.
GCN_FN GCNRes8 gcn_slice_at(GCNRes8 t, uint index);
GCN_FN GCNRes8 gcn_slice(GCNRes8 t, float coordinate) {
    uint type = t.d[3] >> 28;
    if (type != 11u && type != 13u) return t;
    uint first = t.d[5] & 0x1fffu; uint last = (t.d[5] >> 13) & 0x1fffu;
    if (last < first) last = first;
    float rounded = gcn_rint(coordinate);
    uint index = rounded <= float(first) ? first : rounded >= float(last) ? last : uint(rounded);
    return gcn_slice_at(t, index);
}
// The T# moved to slice `index` (of an array, cube or 3D image): each slice
// one level 0 surface rounded to 256 bytes.
GCN_FN GCNRes8 gcn_slice_at(GCNRes8 t, uint index) {
    if (index == 0u) return t;
    uint dfmt = (t.d[1] >> 20) & 0x3fu; uint pitch = ((t.d[4] >> 13) & 0x3fffu) + 1u;
    uint height = ((t.d[2] >> 14) & 0x3fffu) + 1u; uint tiling = (t.d[3] >> 20) & 0x1fu;
    ulong slice;
    if (dfmt >= 35u && dfmt <= 41u) slice = gcn_surface_bytes(tiling, (pitch + 3u) / 4u, (height + 3u) / 4u, (dfmt == 35u || dfmt == 38u) ? 8u : 16u);
    else slice = gcn_surface_bytes(tiling, pitch, height, gcn_texel_bytes(dfmt));
    slice = (slice + 255ul) & ~255ul;
    ulong base = ((ulong(t.d[0]) | (ulong(t.d[1] & 0x3fu) << 32)) << 8) + slice * ulong(index);
    GCNRes8 moved = t;
    moved.d[0] = uint(base >> 8);
    moved.d[1] = (t.d[1] & ~0x3fu) | uint((base >> 40) & 0x3ful); // MTYPE_L2 (bits 6-7) kept
    return moved;
}
// Linear 2D images (T# tiling index 8) and 1D micro-tiled ones. Other tilings read as 0.
GCN_FN float4 gcn_texel_at(GCNMemory M, GCNRes8 t, int x, int y, bool resolved, ulong offset) {
    float4 native;
    if (gcn_native_texel(M, t, x, y, native)) return gcn_texture_swizzle(t, native);
    ulong base = (ulong(t.d[0]) | (ulong(t.d[1] & 0x3fu) << 32)) << 8;
    uint dfmt = (t.d[1] >> 20) & 0x3fu; uint pitch = ((t.d[4] >> 13) & 0x3fffu) + 1u;
    uint tiling = (t.d[3] >> 20) & 0x1fu;
    if (tiling != 8u && !gcn_micro_tiled(tiling) && tiling != 10u && tiling != 14u) return float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (dfmt >= 35u && dfmt <= 39u) {
        uint number = (t.d[1] >> 26) & 15u;
        if ((number != 0u && !(dfmt >= 38u && number == 1u) && !(dfmt <= 37u && number == 9u)) || pitch < (t.d[2] & 0x3fffu) + 1u)
            return float4(0.0f, 0.0f, 0.0f, 0.0f);
        uint blockBytes = (dfmt == 35u || dfmt == 38u) ? 8u : 16u;
        ulong relative = gcn_element_offset(tiling, uint(x) / 4u, uint(y) / 4u, (pitch + 3u) / 4u, blockBytes);
        if (dfmt >= 38u) {
            uint pixel = (uint(y) & 3u) * 4u + (uint(x) & 3u);
            float4 colour = float4(0.0f, 0.0f, 0.0f, 1.0f);
            for (uint c = 0u; c < (dfmt == 38u ? 1u : 2u); ++c) {
                ulong at = relative + 8ul * c;
                uint low = resolved ? gcn_packed32(M, offset + at) : gcn_ld32(M, base + at);
                uint high = resolved ? gcn_packed32(M, offset + at + 4ul) : gcn_ld32(M, base + at + 4ul);
                colour[c] = number == 1u ? gcn_bc45_snorm(low, high, pixel) : gcn_bc23_alpha(low, high, pixel, true);
            }
            return gcn_texture_swizzle(t, colour);
        }
        uint alphaLow = 0u, alphaHigh = 0u;
        if (dfmt != 35u) {
            alphaLow = resolved ? gcn_packed32(M, offset + relative) : gcn_ld32(M, base + relative);
            alphaHigh = resolved ? gcn_packed32(M, offset + relative + 4ul) : gcn_ld32(M, base + relative + 4ul);
            relative += 8ul;
        }
        uint endpoints = resolved ? gcn_packed32(M, offset + relative) : gcn_ld32(M, base + relative);
        uint selectors = resolved ? gcn_packed32(M, offset + relative + 4ul) : gcn_ld32(M, base + relative + 4ul);
        uint pixel = (uint(y) & 3u) * 4u + (uint(x) & 3u);
        float4 colour;
        for (uint c = 0u; c < 4u; ++c) colour[c] = gcn_bc1_component(endpoints, selectors, pixel, c, dfmt != 35u);
        if (dfmt != 35u) colour[3] = gcn_bc23_alpha(alphaLow, alphaHigh, pixel, dfmt == 37u);
        if (number == 9u) for (uint c = 0u; c < 3u; ++c) colour[c] = gcn_srgb_linear(colour[c]);
        return gcn_texture_swizzle(t, colour);
    }
    uint bytes = gcn_texel_bytes(dfmt);
    ulong relative = gcn_element_offset(tiling, uint(x), uint(y), pitch, bytes);
    ulong at = base + relative;
    ulong packed = offset + relative;
    uint raw = resolved ? (bytes == 1u ? gcn_packed8(M, packed) : bytes == 2u ? gcn_packed16(M, packed) : gcn_packed32(M, packed))
        : (bytes == 1u ? gcn_ld8(M, at) : bytes == 2u ? gcn_ld16(M, at) : gcn_ld32(M, at));
    float c0 = 0.0f; float c1 = 0.0f; float c2 = 0.0f; float c3 = 1.0f;
    uint nfmt = (t.d[1] >> 26) & 15u;
    if (dfmt == 1u) c0 = float(raw & 0xffu) / 255.0f;
    else if (dfmt == 2u) c0 = nfmt == 7u ? gcn_f16(raw & 0xffffu) : float(raw & 0xffffu) / 65535.0f;
    else if (dfmt == 3u) { c0 = float(raw & 0xffu) / 255.0f; c1 = float((raw >> 8) & 0xffu) / 255.0f; }
    else if (dfmt == 4u) c0 = nfmt == 7u ? gf(raw) : float(raw);
    else if (dfmt == 10u) { c0 = float(raw & 0xffu) / 255.0f; c1 = float((raw >> 8) & 0xffu) / 255.0f;
                            c2 = float((raw >> 16) & 0xffu) / 255.0f; c3 = float((raw >> 24) & 0xffu) / 255.0f;
                            if (nfmt == 9u) { c0 = gcn_srgb_linear(c0); c1 = gcn_srgb_linear(c1); c2 = gcn_srgb_linear(c2); } }
    else if (dfmt == 16u) { c0 = float(raw & 31u) / 31.0f; c1 = float((raw >> 5) & 63u) / 63.0f; c2 = float((raw >> 11) & 31u) / 31.0f; }
    else if (dfmt == 17u) { c0 = float(raw & 1u); c1 = float((raw >> 1) & 31u) / 31.0f; c2 = float((raw >> 6) & 31u) / 31.0f; c3 = float((raw >> 11) & 31u) / 31.0f; }
    else if (dfmt == 18u) { c0 = float(raw & 31u) / 31.0f; c1 = float((raw >> 5) & 31u) / 31.0f; c2 = float((raw >> 10) & 31u) / 31.0f; c3 = float((raw >> 15) & 1u); }
    else if (dfmt == 19u) { c0 = float(raw & 15u) / 15.0f; c1 = float((raw >> 4) & 15u) / 15.0f; c2 = float((raw >> 8) & 15u) / 15.0f; c3 = float((raw >> 12) & 15u) / 15.0f; }
    else if (dfmt == 14u || dfmt == 13u) { c0 = gf(raw); c1 = gf(resolved ? gcn_packed32(M, packed + 4u) : gcn_ld32(M, at + 4u));
        c2 = gf(resolved ? gcn_packed32(M, packed + 8u) : gcn_ld32(M, at + 8u));
        if (dfmt == 14u) c3 = gf(resolved ? gcn_packed32(M, packed + 12u) : gcn_ld32(M, at + 12u)); }
    // 16_16, 16_16_16_16 (a 16-bit float scene), 32_32 and the packed formats,
    // float when NFMT says so, else unorm.
    else if (dfmt == 5u) { c0 = nfmt == 7u ? gcn_f16(raw & 0xffffu) : float(raw & 0xffffu) / 65535.0f;
                           c1 = nfmt == 7u ? gcn_f16(raw >> 16) : float(raw >> 16) / 65535.0f; }
    else if (dfmt == 12u) { uint high = resolved ? gcn_packed32(M, packed + 4u) : gcn_ld32(M, at + 4u);
        c0 = nfmt == 7u ? gcn_f16(raw & 0xffffu) : float(raw & 0xffffu) / 65535.0f;
        c1 = nfmt == 7u ? gcn_f16(raw >> 16) : float(raw >> 16) / 65535.0f;
        c2 = nfmt == 7u ? gcn_f16(high & 0xffffu) : float(high & 0xffffu) / 65535.0f;
        c3 = nfmt == 7u ? gcn_f16(high >> 16) : float(high >> 16) / 65535.0f; }
    else if (dfmt == 11u) { c0 = gf(raw); c1 = gf(resolved ? gcn_packed32(M, packed + 4u) : gcn_ld32(M, at + 4u)); }
    else if (dfmt == 6u || dfmt == 7u || dfmt == 9u) {
        uint number = nfmt == 7u ? 7u : 0u;
        c0 = gf(gcn_packed_component(raw, dfmt, 0u, number)); c1 = gf(gcn_packed_component(raw, dfmt, 1u, number));
        c2 = gf(gcn_packed_component(raw, dfmt, 2u, number));
        if (dfmt == 9u) c3 = gf(gcn_packed_component(raw, dfmt, 3u, number)); }
    return gcn_texture_swizzle(t, float4(c0, c1, c2, c3));
}
GCN_FN float4 gcn_texel(GCNMemory M, GCNRes8 t, int x, int y) { return gcn_texel_at(M, t, x, y, false, 0ul); }
GCN_FN int gcn_wrap(int x, int size, uint mode, GCN_THREAD bool& border) {
    // In-range coordinates, the common case, skip the integer division.
    if (mode == 0u) { if (x >= 0 && x < size) return x; int m = x % size; return m < 0 ? m + size : m; }
    if (mode == 1u) {
        int period = 2 * size; int m = x;
        if (m < 0 || m >= period) { m = x % period; if (m < 0) m += period; }
        return m < size ? m : period - 1 - m;
    }
    if (mode == 2u) return x < 0 ? 0 : (x >= size ? size - 1 : x);
    if (mode == 3u) { int m = x < 0 ? -x - 1 : x; return m >= size ? size - 1 : m; }
    if (x < 0 || x >= size) border = true;
    return x < 0 ? 0 : (x >= size ? size - 1 : x);
}
GCN_FN float4 gcn_border_color(GCNRes4 s) {
    uint type = s.d[3] >> 30;
    if (type == 1u) return float4(0.0f, 0.0f, 0.0f, 1.0f);
    if (type == 2u) return float4(1.0f, 1.0f, 1.0f, 1.0f);
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}
GCN_FN float4 gcn_fetch_at(GCNMemory M, GCNRes8 t, GCNRes4 s, int x, int y, bool resolved, ulong offset) {
    int w = int(t.d[2] & 0x3fffu) + 1; int h = int((t.d[2] >> 14) & 0x3fffu) + 1;
    bool border = false;
    int ax = gcn_wrap(x, w, s.d[0] & 7u, border); int ay = gcn_wrap(y, h, (s.d[0] >> 3) & 7u, border);
    if (border) return gcn_border_color(s);
    return gcn_texel_at(M, t, ax, ay, resolved, offset);
}
GCN_FN float4 gcn_fetch(GCNMemory M, GCNRes8 t, GCNRes4 s, int x, int y) { return gcn_fetch_at(M, t, s, x, y, false, 0ul); }
GCN_FN float4 gcn_sample_at(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, bool resolved, ulong offset) {
    float w = float((t.d[2] & 0x3fffu) + 1u); float h = float(((t.d[2] >> 14) & 0x3fffu) + 1u);
    bool un = unorm || ((s.d[0] >> 15) & 1u) != 0u;
    bool linear = ((s.d[2] >> 20) & 3u) == 1u || ((s.d[2] >> 22) & 3u) == 1u;
    float x = un ? u : u * w; float y = un ? v : v * h;
    float fx = linear ? x - 0.5f : x; float fy = linear ? y - 0.5f : y;
    int x0 = int(gcn_floor(fx)); int y0 = int(gcn_floor(fy));
    float ax = linear ? fx - float(x0) : 0.0f; float ay = linear ? fy - float(y0) : 0.0f;
    // Each axis wrapped once rather than per tap.
    int iw = int(w); int ih = int(h); uint mx = s.d[0] & 7u; uint my = (s.d[0] >> 3) & 7u;
    bool bx0 = false; bool bx1 = false; bool by0 = false; bool by1 = false;
    int wx0 = gcn_wrap(x0, iw, mx, bx0); int wx1 = gcn_wrap(x0 + 1, iw, mx, bx1);
    int wy0 = gcn_wrap(y0, ih, my, by0); int wy1 = gcn_wrap(y0 + 1, ih, my, by1);
    // One gcn_texel_at in a loop the compiler cannot unroll: it decodes every
    // format, and each inlined copy costs compile time and registers.
    float4 r = float4(0.0f, 0.0f, 0.0f, 0.0f);
    uint taps = linear ? 4u : 1u;
    for (uint n = 0u; n < taps; ++n) {
        bool right = (n & 1u) != 0u; bool down = (n & 2u) != 0u;
        float weight = (right ? ax : 1.0f - ax) * (down ? ay : 1.0f - ay);
        float4 c = (right ? bx1 : bx0) || (down ? by1 : by0) ? gcn_border_color(s) : gcn_texel_at(M, t, right ? wx1 : wx0, down ? wy1 : wy0, resolved, offset);
        for (uint k = 0u; k < 4u; ++k) r[k] += weight * c[k];
    }
    return r;
}
// gcn_sample without a native texture: the T# read from guest memory. Its own
// function, so that a build may keep it out of line (the texel decode is most
// of a program's code, paid once per sample when inlined).
GCN_FN float4 gcn_sample_software(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v) {
    float4 filtered;
    // One gcn_sample_at for every case, for the reason given there.
    bool resolved = false;
    ulong offset = 0ul;
    // A tiled T# reads only through a native texture (a colour target), else as 0.
    uint tiling = (t.d[3] >> 20) & 0x1fu;
    if (tiling != 8u && !gcn_micro_tiled(tiling) && tiling != 10u && tiling != 14u) {
        if (!gcn_native_texel(M, t, 0, 0, filtered)) return float4(0.0f, 0.0f, 0.0f, 0.0f);
    } else {
        ulong base = (ulong(t.d[0]) | (ulong(t.d[1] & 0x3fu) << 32)) << 8;
        uint width = (t.d[2] & 0x3fffu) + 1u, height = ((t.d[2] >> 14) & 0x3fffu) + 1u;
        uint pitch = ((t.d[4] >> 13) & 0x3fffu) + 1u, dfmt = (t.d[1] >> 20) & 0x3fu;
        uint bytes = gcn_texel_bytes(dfmt);
        // Address modes in gcn_fetch_at constrain every texel to [0,width)x[0,height).
        // Resolve that complete footprint once, not once per tap/channel. Sparse or
        // truncated resources retain the original checked-load path and zero reads.
        bool blocks = dfmt >= 35u && dfmt <= 39u;
        uint blockBytes = (dfmt == 35u || dfmt == 38u) ? 8u : 16u;
        ulong footprint = (gcn_micro_tiled(tiling) || tiling == 10u || tiling == 14u)
            ? (blocks ? gcn_surface_bytes(tiling, (pitch + 3u) / 4u, (height + 3u) / 4u, blockBytes) : gcn_surface_bytes(tiling, pitch, height, bytes))
            : blocks
            ? (ulong((height + 3u) / 4u - 1u) * ((pitch + 3u) / 4u) + (width + 3u) / 4u) * ulong(blockBytes)
            : ((ulong(height) - 1ul) * pitch + width) * bytes;
        resolved = pitch >= width && gcn_locate(M, base, footprint, offset);
        if (!resolved) offset = 0ul;
    }
    return gcn_sample_at(M, t, s, unorm, u, v, resolved, offset);
}
// A scalar load's words read from guest memory (the draw's table did not hold
// them): the span found once, else word by word, a word past `lim` bytes (from
// offset `o`) read as 0. One function for every load of a program, so that a
// build may keep it out of line: its search, inlined at each load, is what made
// the first draw of CoD's and MK1's programs take seconds.
GCN_FN void gcn_scalar_words(GCNMemory M, ulong a, ulong o, ulong lim, uint n, GCN_THREAD uint& hint, GCN_THREAD uint* w) {
    ulong at = 0ul;
    if (o + 4ul * n <= lim && gcn_locate_hint(M, a, 4ul * n, at, hint)) {
        for (uint k = 0u; k < n; ++k) w[k] = gcn_packed32(M, at + 4ul * k);
        return;
    }
    for (uint k = 0u; k < n; ++k) w[k] = (o + 4ul * k + 4ul <= lim) ? gcn_ld32(M, a + 4ul * k) : 0u;
}
GCN_FN uint gcn_scalar_word(GCNMemory M, ulong a, ulong o, ulong lim, GCN_THREAD uint& hint) {
    uint w[1]; gcn_scalar_words(M, a, o, lim, 1u, hint, w); return w[0];
}
// MIMG _O packs a signed six-bit texel offset in each byte of a VGPR.
GCN_FN int gcn_image_offset(uint packed) { return int((packed & 63u) ^ 32u) - 32; }
GCN_FN float gcn_offset_coordinate(float coordinate, uint extent, bool unorm, uint packed) {
    const float offset = float(gcn_image_offset(packed));
    return coordinate + (unorm ? offset : offset / float(extent));
}
GCN_FN float4 gcn_sample(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v) {
    float4 filtered;
    if (gcn_native_sample(M, t, s, unorm, u, v, filtered)) return gcn_texture_swizzle(t, filtered);
    return gcn_sample_software(M, t, s, unorm, u, v);
}
// image_atomic_* on texel (x, y) of a 2D image of 32-bit texels (formats 4,
// 32 bits one channel), stored linearly like gcn_image_store; 0 outside it
// or in another format.
GCN_FN uint gcn_image_atomic(GCNMemory M, GCNRes8 t, uint x, uint y, uint kind, uint src, uint cmp) {
    uint w = (t.d[2] & 0x3fffu) + 1u; uint h = ((t.d[2] >> 14) & 0x3fffu) + 1u;
    if (x >= w || y >= h || ((t.d[1] >> 20) & 0x3fu) != 4u) return 0u;
    ulong base = (ulong(t.d[0]) | (ulong(t.d[1] & 0x3fu) << 32)) << 8;
    uint pitch = ((t.d[4] >> 13) & 0x3fffu) + 1u;
    return gcn_atomic32(M, base + (ulong(y) * pitch + x) * 4ul, kind, src, cmp);
}
// gcn_sample with the third coordinate: a 3D image (T# TYPE 10, colour
// grading tables) natively as gcn_native_sample3; in software it samples its two
// nearest depth slices in 2D and blends them (by the S#'s xy filter), clamped
// to its depth. Other types as gcn_sample. The native check runs once, on the
// T# itself, and one gcn_sample_software sits in the slice loop: a whole
// gcn_sample per slice (its eight-way native choice on a moved T#) made the
// first draw of MK1's PS 1800 seven times slower on the CI's GPU.
GCN_FN float4 gcn_sample(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, float w) {
    float4 filtered;
    // A 3D image natively as its slices side by side, any other as gcn_native_sample (gcn_native_sample3).
    if (gcn_native_sample3(M, t, s, unorm, u, v, w, filtered)) return gcn_texture_swizzle(t, filtered);
    uint depth = (t.d[3] >> 28) == 10u ? (t.d[4] & 0x1fffu) + 1u : 1u;
    bool un = unorm || ((s.d[0] >> 15) & 1u) != 0u;
    bool linear = ((s.d[2] >> 20) & 3u) == 1u || ((s.d[2] >> 22) & 3u) == 1u;
    float z = depth == 1u ? 0.0f : (un ? w : w * float(depth)) - (linear ? 0.5f : 0.0f);
    float k = gcn_floor(z);
    float blend = depth > 1u && linear ? z - k : 0.0f;
    int first = int(k);
    float4 r = float4(0.0f, 0.0f, 0.0f, 0.0f);
    uint taps = blend > 0.0f ? 2u : 1u;
    for (uint n = 0u; n < taps; ++n) {
        int slice = first + int(n);
        uint at = slice <= 0 ? 0u : uint(slice) >= depth ? depth - 1u : uint(slice);
        float weight = taps == 1u ? 1.0f : n == 0u ? 1.0f - blend : blend;
        float4 c = gcn_sample_software(M, gcn_slice_at(t, at), s, unorm, u, v);
        for (uint q = 0u; q < 4u; ++q) r[q] += weight * c[q];
    }
    return r;
}
// image_store to a 2D image: components in channel order, those outside
// `dmask` stored as 0. Every tile mode is stored linearly (rows of `pitch`
// texels): the renderer holds a tiled image the kernel stores as a colour
// target, copied linearly in and out of the kernel's memory. Other formats: none.
GCN_FN void gcn_image_store(GCNMemory M, GCNRes8 t, uint x, uint y, uint4 value, uint dmask) {
    uint w = (t.d[2] & 0x3fffu) + 1u; uint h = ((t.d[2] >> 14) & 0x3fffu) + 1u;
    if (x >= w || y >= h) return;
    ulong base = (ulong(t.d[0]) | (ulong(t.d[1] & 0x3fu) << 32)) << 8;
    uint dfmt = (t.d[1] >> 20) & 0x3fu; uint nfmt = (t.d[1] >> 26) & 15u; uint pitch = ((t.d[4] >> 13) & 0x3fffu) + 1u;
    uint channels = 0u; uint bits = 32u;
    if (dfmt == 1u) { channels = 1u; bits = 8u; } else if (dfmt == 2u) { channels = 1u; bits = 16u; }
    else if (dfmt == 3u) { channels = 2u; bits = 8u; } else if (dfmt == 4u) { channels = 1u; bits = 32u; }
    else if (dfmt == 5u) { channels = 2u; bits = 16u; } else if (dfmt == 10u) { channels = 4u; bits = 8u; }
    else if (dfmt == 11u) { channels = 2u; bits = 32u; } else if (dfmt == 12u) { channels = 4u; bits = 16u; }
    else if (dfmt == 14u) { channels = 4u; bits = 32u; }
    if (channels == 0u) return;
    ulong at = base + (ulong(y) * pitch + x) * ulong(channels * bits / 8u);
    for (uint c = 0u; c < channels; ++c)
        gcn_store_bits(M, at + c * (bits / 8u), bits, ((dmask >> c) & 1u) != 0u ? gcn_pack(value[c], bits, nfmt) : 0u);
}
// image_get_resinfo: width, height, depth (3D) or slices, and mip levels
// of T# `t` at mip level `lod`, as integers.
GCN_FN uint4 gcn_image_resinfo(GCNRes8 t, uint lod) {
    uint w = (t.d[2] & 0x3fffu) + 1u; uint h = ((t.d[2] >> 14) & 0x3fffu) + 1u; uint d = (t.d[4] & 0x1fffu) + 1u;
    uint base = (t.d[3] >> 12) & 15u; uint last = (t.d[3] >> 16) & 15u; uint type = t.d[3] >> 28;
    uint shift = lod > 31u ? 31u : lod;
    w = w >> shift; h = h >> shift;
    if (type == 10u) d = d >> shift;
    return uint4(w > 0u ? w : 1u, h > 0u ? h : 1u, d > 0u ? d : 1u, last >= base ? last - base + 1u : 1u);
}
GCN_FN float4 gcn_image_load(GCNMemory M, GCNRes8 t, uint x, uint y) {
    uint w = (t.d[2] & 0x3fffu) + 1u; uint h = ((t.d[2] >> 14) & 0x3fffu) + 1u;
    if (x >= w || y >= h) return float4(0.0f, 0.0f, 0.0f, 0.0f);
    // As with sampling, try the bound native texture first, then guest tiling.
    return gcn_texel(M, t, int(x), int(y));
}
// In compute, macro-tiled colour targets are linearized during the blit into
// the kernel's buffer (see gcn_image_store); 1D micro tiling is read as-is.
GCN_FN float4 gcn_image_load_linear(GCNMemory M, GCNRes8 t, uint x, uint y) {
    uint tiling = (t.d[3] >> 20) & 0x1fu;
    if (tiling != 8u && !gcn_micro_tiled(tiling)) t.d[3] = (t.d[3] & ~(0x1fu << 20)) | (8u << 20);
    return gcn_image_load(M, t, x, y);
}
// A compute program's sample or gather of a macro-tiled T#: read linear, as
// gcn_image_load_linear. The colour targets a kernel reads are copied into its
// buffer linear (and its stores land linear): through the tiled address,
// Sleeping Dogs' lighting kernels read their inputs as zero and the city
// stayed black.
GCN_FN GCNRes8 gcn_compute_linear(GCNRes8 t) {
    uint tiling = (t.d[3] >> 20) & 0x1fu;
    if (tiling != 8u && !gcn_micro_tiled(tiling)) t.d[3] = (t.d[3] & ~(0x1fu << 20)) | (8u << 20);
    return t;
}
// A GCN image load writes register words; integer texels must not pass
// through float, even as a bit cast (e.g. 0xffffffff is a NaN bit pattern).
GCN_OUTLINE uint4 gcn_image_load_words(GCNMemory M, GCNRes8 t, uint x, uint y, bool compute) {
    const uint dfmt = (t.d[1] >> 20) & 63u, nfmt = (t.d[1] >> 26) & 15u;
    uint channels = 0u, bits = 0u;
    if (nfmt == 4u || nfmt == 5u) gcn_component_layout(dfmt, channels, bits);
    if (channels == 0u) {
        const float4 value = compute ? gcn_image_load_linear(M, t, x, y) : gcn_image_load(M, t, x, y);
        return uint4(gu(value[0]), gu(value[1]), gu(value[2]), gu(value[3]));
    }
    const uint width = (t.d[2] & 0x3fffu) + 1u, height = ((t.d[2] >> 14) & 0x3fffu) + 1u;
    const uint pitch = ((t.d[4] >> 13) & 0x3fffu) + 1u;
    uint tiling = (t.d[3] >> 20) & 31u;
    if (compute && !gcn_micro_tiled(tiling)) tiling = 8u;
    const uint componentBytes = bits / 8u, bytes = channels * componentBytes;
    if (x >= width || y >= height || !gcn_tiling_readable(tiling, bytes))
        return uint4(0u, 0u, 0u, 0u);
    const ulong base = (ulong(t.d[0]) | (ulong(t.d[1] & 0x3fu) << 32)) << 8;
    const ulong address = base + gcn_element_offset(tiling, x, y, pitch, bytes);
    uint4 components = uint4(0u, 0u, 0u, 1u);
    for (uint c = 0u; c < channels; ++c) {
        const ulong at = address + c * componentBytes;
        const uint raw = bits == 32u ? gcn_ld32(M, at) : bits == 16u ? gcn_ld16(M, at) : gcn_ld8(M, at);
        components[c] = gcn_convert(raw, bits, nfmt);
    }
    return uint4(gcn_sel(t.d[3] & 7u, components, 1u), gcn_sel((t.d[3] >> 3) & 7u, components, 1u),
                 gcn_sel((t.d[3] >> 6) & 7u, components, 1u), gcn_sel((t.d[3] >> 9) & 7u, components, 1u));
}
// A depth-compare sample: the reference against the fetched depth by the
// S# DEPTH_COMPARE_FUNC (0 never ... 7 always), 1.0 where it passes.
GCN_FN float gcn_compare_depth(float z, float q, uint f) {
    bool p = f == 7u || (f == 1u && q < z) || (f == 2u && q == z) || (f == 3u && q <= z) ||
             (f == 4u && q > z) || (f == 5u && q != z) || (f == 6u && q >= z);
    return p ? 1.0f : 0.0f;
}
// Filter the per-texel comparison results (PCF) for a depth sample.
GCN_OUTLINE float4 gcn_sample_compare(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, float reference) {
    const bool un = unorm || ((s.d[0] >> 15) & 1u) != 0u;
    const bool linear = ((s.d[2] >> 20) & 3u) == 1u || ((s.d[2] >> 22) & 3u) == 1u;
    const float width = float((t.d[2] & 0x3fffu) + 1u), height = float(((t.d[2] >> 14) & 0x3fffu) + 1u);
    const float x = (un ? u : u * width) - (linear ? 0.5f : 0.0f);
    const float y = (un ? v : v * height) - (linear ? 0.5f : 0.0f);
    const float left = gcn_floor(x), top = gcn_floor(y);
    const float ax = x - left, ay = y - top;
    const uint func = (s.d[0] >> 12) & 7u;
    float result = 0.0f;
    const uint taps = linear ? 4u : 1u;
    for (uint n = 0u; n < taps; ++n) {
        const bool right = (n & 1u) != 0u, down = (n & 2u) != 0u;
        const float4 texel = gcn_fetch(M, t, s, int(left) + int(right), int(top) + int(down));
        const float weight = linear ? (right ? ax : 1.0f - ax) * (down ? ay : 1.0f - ay) : 1.0f;
        result += weight * gcn_compare_depth(texel[0], reference, func);
    }
    return float4(result, result, result, result);
}
// Gather returns the four point samples around the bilinear footprint, in
// GCN order: lower left, lower right, upper right, upper left.
GCN_OUTLINE float4 gcn_gather4(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v,
                               uint offset, uint component, bool compare, float reference) {
    float4 gathered;
    if (!compare && gcn_native_gather(M, t, s, unorm, u, v, offset, component, gathered)) return gathered;
    const bool un = unorm || ((s.d[0] >> 15) & 1u) != 0u;
    const float width = float((t.d[2] & 0x3fffu) + 1u), height = float(((t.d[2] >> 14) & 0x3fffu) + 1u);
    const int dx = gcn_image_offset(offset);
    const int dy = gcn_image_offset(offset >> 8);
    const int x = int(gcn_floor((un ? u : u * width) - 0.5f)) + dx;
    const int y = int(gcn_floor((un ? v : v * height) - 0.5f)) + dy;
    float4 result;
    for (uint n = 0u; n < 4u; ++n) {
        const float4 texel = gcn_fetch(M, t, s, x + int(n == 1u || n == 2u), y + int(n < 2u));
        const float value = texel[component];
        result[n] = compare ? gcn_compare_depth(value, reference, (s.d[0] >> 12) & 7u) : value;
    }
    return result;
}
// Byte and half-word sums of absolute differences, byte averages (v_sad_*, v_lerp_u8).
GCN_FN uint gcn_sad_u8(uint a, uint b) {
    uint r = 0u;
    for (uint k = 0u; k < 32u; k += 8u) { uint x = (a >> k) & 0xffu, y = (b >> k) & 0xffu; r += x > y ? x - y : y - x; }
    return r;
}
GCN_FN uint gcn_sad_u16(uint a, uint b) {
    uint r = 0u;
    for (uint k = 0u; k < 32u; k += 16u) { uint x = (a >> k) & 0xffffu, y = (b >> k) & 0xffffu; r += x > y ? x - y : y - x; }
    return r;
}
GCN_FN uint gcn_lerp_u8(uint a, uint b, uint c) {
    uint r = 0u;
    for (uint k = 0u; k < 32u; k += 8u) r |= ((((a >> k) & 0xffu) + ((b >> k) & 0xffu) + ((c >> k) & 1u)) >> 1) << k;
    return r;
}
// v_frexp_exp_i32_f32 / v_frexp_mant_f32: f = mant * 2^exp, mant in [0.5, 1);
// zero, infinities and NaN give exponent 0 and themselves as mantissa
// (denormals are read as zero, like the rest of the float arithmetic here).
GCN_FN uint gcn_frexp_exp(float f) {
    uint u = gu(f), e = (u >> 23) & 0xffu;
    return e == 0u || e == 255u ? 0u : uint(int(e) - 126);
}
GCN_FN float gcn_frexp_mant(float f) {
    uint u = gu(f), e = (u >> 23) & 0xffu;
    return e == 0u ? gf(u & 0x80000000u) : e == 255u ? f : gf((u & 0x807fffffu) | (126u << 23));
}
// v_cvt_pknorm_*: two floats as 16-bit normalized integers, the first in the low half.
GCN_FN uint gcn_pknorm(float x, float y, bool sign) {
    float lo = sign ? -1.0f : 0.0f, scale = sign ? 32767.0f : 65535.0f;
    uint p = uint(int(gcn_rint(gcn_fmin(gcn_fmax(x, lo), 1.0f) * scale))) & 0xffffu;
    uint q = uint(int(gcn_rint(gcn_fmin(gcn_fmax(y, lo), 1.0f) * scale))) & 0xffffu;
    return p | (q << 16);
}
)
