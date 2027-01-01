#pragma once
// C++ build of the runtime that translated GCN programs (GCNTranslator.hpp)
// call. The Metal build is gcnMetalPrelude() in GCNTranslator.hpp; both
// expose the same names so one generated source compiles as C++ (tests,
// against the GCN interpreter) and as MSL (the device). Semantics follow
// GCNInterpreter.hpp; the differential tests hold the three together.
//
// A translated program runs one lane per call. Scalar registers are local
// per-lane copies; lane masks (EXEC, VCC, compare results) keep this lane's
// bit in bit 0. Wave-level decisions (branches on VCC/EXEC, WQM, SCC of mask
// operations) are made per 2x2 quad through gcn_quad_any, so the four lanes
// of a quad always take the same path, as derivatives require.
#include <cmath>
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>

#define GCN_THREAD
#define GCN_FN inline
#define GCN_OUTLINE inline

namespace maxps4::gpu::gcnrt {
typedef std::uint32_t uint;
typedef std::uint64_t ulong;
struct float4 {
    float c[4] = {0, 0, 0, 0};
    float4() = default;
    float4(float x, float y, float z, float w) : c{x, y, z, w} {}
    float& operator[](unsigned i) { return c[i]; }
    float operator[](unsigned i) const { return c[i]; }
};
struct uint4 {
    uint c[4] = {0, 0, 0, 0};
    uint4() = default;
    uint4(uint x, uint y, uint z, uint w) : c{x, y, z, w} {}
    uint& operator[](unsigned i) { return c[i]; }
    uint operator[](unsigned i) const { return c[i]; }
};
struct GCNRes8 { uint d[8]; };
struct GCNRes4 { uint d[4]; };
// Guest memory as seen by translated code: one window or a table of ranges
// (see gcn_locate).
struct GCNMemory { const unsigned char* p; ulong base; ulong size; const ulong* ranges = nullptr; uint count = 0; };
struct GCNPlane { float p0, p10, p20; };
struct GCNLane {
    uint user[20] = {};    // user SGPRs, then (pixel) the primitive mask or (compute) group ids
    uint vinit[24] = {};   // initial VGPRs (vertex ids; pixel input layout)
    bool exec = true;      // this lane starts active (not a helper lane)
    uint quadLane = 0;     // 0-3: (x & 1) + 2 * (y & 1)
    GCNPlane plane[32][4] = {};
    float4 pos, param[32], color[8];
    uint colorWritten = 0; // MRT bits
    bool killed = false;
};
// Lockstep exchange among the four lanes of a quad, each on its own thread.
struct GCNQuad {
    std::mutex m;
    std::condition_variable cv;
    unsigned arrived = 0, generation = 0;
    uint in[4] = {}, out[4] = {};
    void exchange(unsigned lane, uint value, uint result[4]) {
        std::unique_lock<std::mutex> lock(m);
        const unsigned gen = generation;
        in[lane] = value;
        if (++arrived == 4) { std::memcpy(out, in, sizeof out); arrived = 0; ++generation; cv.notify_all(); }
        else cv.wait(lock, [&] { return generation != gen; });
        std::memcpy(result, out, sizeof out);
    }
};

GCN_FN float gf(uint x) { float f; std::memcpy(&f, &x, 4); return f; }
GCN_FN uint gu(float f) { uint x; std::memcpy(&x, &f, 4); return x; }
GCN_FN ulong gcn_u64(uint lo, uint hi) { return ulong(lo) | ulong(hi) << 32; }
GCN_FN ulong gcn_mul_i64(uint a, uint b) { return ulong(std::int64_t(std::int32_t(a)) * std::int32_t(b)); }
GCN_FN float gcn_floor(float x) { return std::floor(x); }
GCN_FN float gcn_ceil(float x) { return std::ceil(x); }
GCN_FN float gcn_trunc(float x) { return std::trunc(x); }
GCN_FN float gcn_rint(float x) { return std::nearbyint(x); }
GCN_FN float gcn_exp2(float x) { return std::exp2(x); }
GCN_FN float gcn_log2(float x) { return std::log2(x); }
GCN_FN float gcn_sqrt(float x) { return std::sqrt(x); }
GCN_FN float gcn_sin(float x) { return std::sin(x); }
GCN_FN float gcn_cos(float x) { return std::cos(x); }
// -0 below +0, as the ISA and the interpreter (std::fmin leaves the sign of
// equal zeros open). Metal's fmin is left to the GPU.
GCN_FN float gcn_fmin(float a, float b) { return a == b ? gf(gu(a) | gu(b)) : std::fmin(a, b); }
GCN_FN float gcn_fmax(float a, float b) { return a == b ? gf(gu(a) & gu(b)) : std::fmax(a, b); }
GCN_FN float gcn_fma(float a, float b, float c) { return std::fma(a, b, c); }
GCN_FN float gcn_ldexp(float a, int e) { return std::ldexp(a, e); }
GCN_FN bool gcn_isnan(float a) { return std::isnan(a); }
GCN_FN float gcn_med3(float a, float b, float c) { return gcn_fmax(gcn_fmin(a, b), gcn_fmin(gcn_fmax(a, b), c)); }
GCN_FN uint gcn_popcount(uint v) { uint n = 0; for (; v; v &= v - 1) ++n; return n; }
GCN_FN uint gcn_bfrev(uint a) { uint r = 0; for (uint b = 0; b < 32; ++b) r |= ((a >> b) & 1u) << (31 - b); return r; }
GCN_FN uint gcn_ffbh(uint a) { if (!a) return 0xffffffffu; uint n = 0; while (!((a << n) & 0x80000000u)) ++n; return n; }
GCN_FN uint gcn_ffbl(uint a) { if (!a) return 0xffffffffu; uint n = 0; while (!((a >> n) & 1u)) ++n; return n; }
GCN_FN uint gcn_ffbh_i32(uint a) { return gcn_ffbh(int(a) < 0 ? ~a : a); }
// Guest address `a`, `n` bytes long, as an offset into M.p: either the one
// window [base, base + size) at p[0], or one of `count` ranges given as
// (guest start, length, offset in p) triples.
GCN_FN bool gcn_locate(GCNMemory M, ulong a, ulong n, ulong& offset) {
    if (M.count == 0) {
        if (a < M.base || a - M.base > M.size || M.size - (a - M.base) < n) return false;
        offset = a - M.base; return true;
    }
    for (uint k = 0; k < M.count; ++k) {
        const ulong start = M.ranges[3 * k], length = M.ranges[3 * k + 1];
        if (a >= start && a - start <= length && length - (a - start) >= n) { offset = M.ranges[3 * k + 2] + (a - start); return true; }
    }
    return false;
}
GCN_FN bool gcn_locate_hint(GCNMemory M, ulong a, ulong n, ulong& offset, uint&) { return gcn_locate(M, a, n, offset); }
GCN_FN uint gcn_ld32(GCNMemory M, ulong a) { ulong o; if (!gcn_locate(M, a, 4, o)) return 0; uint v; std::memcpy(&v, M.p + o, 4); return v; }
GCN_FN uint gcn_ld32_hint(GCNMemory M, ulong a, uint&) { return gcn_ld32(M, a); }
GCN_FN bool gcn_site_hit(GCNMemory, uint, ulong) { return false; } // No table of scalar values here.
GCN_FN uint gcn_site_word(GCNMemory, uint, uint) { return 0; }
GCN_FN uint gcn_ld16(GCNMemory M, ulong a) { ulong o; if (!gcn_locate(M, a, 2, o)) return 0; std::uint16_t v; std::memcpy(&v, M.p + o, 2); return v; }
GCN_FN uint gcn_ld8(GCNMemory M, ulong a) { ulong o; if (!gcn_locate(M, a, 1, o)) return 0; return M.p[o]; }
// Offsets below are used only after a complete image span was validated.
GCN_FN uint gcn_packed32(GCNMemory M, ulong o) { uint v; std::memcpy(&v, M.p + o, 4); return v; }
GCN_FN uint gcn_packed16(GCNMemory M, ulong o) { std::uint16_t v; std::memcpy(&v, M.p + o, 2); return v; }
GCN_FN uint gcn_packed8(GCNMemory M, ulong o) { return M.p[o]; }
// Stores (compute programs): the memory they are given is writable.
GCN_FN void gcn_st32(GCNMemory M, ulong a, uint v) { ulong o; if (gcn_locate(M, a, 4, o)) std::memcpy(const_cast<unsigned char*>(M.p) + o, &v, 4); }
// gcn_atomic32 of the Metal runtime, one lane at a time.
GCN_FN uint gcn_atomic32(GCNMemory M, ulong a, uint kind, uint src, uint cmp) {
    ulong o;
    if ((a & 3u) != 0u || !gcn_locate(M, a, 4, o)) return 0u;
    unsigned char* p = const_cast<unsigned char*>(M.p) + o;
    uint old; std::memcpy(&old, p, 4);
    float fo, fs, fc; std::memcpy(&fo, &old, 4); std::memcpy(&fs, &src, 4); std::memcpy(&fc, &cmp, 4);
    uint next = old;
    switch (kind) {
    case 0u: next = src; break;
    case 1u: if (old == cmp) next = src; break;
    case 2u: next = old + src; break;
    case 3u: next = old - src; break;
    case 4u: next = uint(std::min(int(old), int(src))); break;
    case 5u: next = std::min(old, src); break;
    case 6u: next = uint(std::max(int(old), int(src))); break;
    case 7u: next = std::max(old, src); break;
    case 8u: next = old & src; break;
    case 9u: next = old | src; break;
    case 10u: next = old ^ src; break;
    case 11u: next = old >= src ? 0u : old + 1u; break;
    case 12u: next = (old == 0u || old > src) ? src : old - 1u; break;
    case 13u: if (fo == fc) next = src; break;
    case 14u: { float f = std::fmin(fo, fs); std::memcpy(&next, &f, 4); break; }
    case 15u: { float f = std::fmax(fo, fs); std::memcpy(&next, &f, 4); break; }
    default: break;
    }
    std::memcpy(p, &next, 4);
    return old;
}
GCN_FN void gcn_st16(GCNMemory M, ulong a, uint v) { ulong o; std::uint16_t h = std::uint16_t(v); if (gcn_locate(M, a, 2, o)) std::memcpy(const_cast<unsigned char*>(M.p) + o, &h, 2); }
GCN_FN void gcn_st8(GCNMemory M, ulong a, uint v) { ulong o; if (gcn_locate(M, a, 1, o)) const_cast<unsigned char*>(M.p)[o] = (unsigned char)v; }
GCN_FN bool gcn_native_texel(GCNMemory, GCNRes8, int, int, float4&) { return false; }
GCN_FN bool gcn_native_sample(GCNMemory, GCNRes8, GCNRes4, bool, float, float, float4&) { return false; }
GCN_FN bool gcn_native_sample3(GCNMemory, GCNRes8, GCNRes4, bool, float, float, float, float4&) { return false; }
#define GCN_SHARED_SOURCE(...) __VA_ARGS__
#include "GCNShaderRuntimeShared.inc"
#undef GCN_SHARED_SOURCE
// The translated programs' f16 conversions (the Metal build's use the GPU's).
GCN_FN uint gcn_cvt_f16rtz(float f) { return gcn_f16rtz(f); }
GCN_FN float gcn_cvt_f16(uint h) { return gcn_f16(h); }
// No native textures here: every pick samples as gcn_sample.
struct GCNPick { int k; bool ok; };
GCN_FN GCNPick gcn_native_pick(GCNMemory, GCNRes8, GCNRes4) { return GCNPick{-1, false}; }
GCN_FN bool gcn_pick_ready(GCNMemory, uint) { return false; } // No draw makes picks here.
GCN_FN GCNPick gcn_pick_at(GCNMemory, uint) { return GCNPick{-1, false}; }
GCN_FN float4 gcn_sample_pick(GCNMemory M, GCNRes8 t, GCNRes4 s, GCNPick, bool unorm, float u, float v) { return gcn_sample(M, t, s, unorm, u, v); }
GCN_FN float4 gcn_sample_pick(GCNMemory M, GCNRes8 t, GCNRes4 s, GCNPick, bool unorm, float u, float v, float w) {
    return gcn_sample(M, t, s, unorm, u, v, w);
}
GCN_FN float gcn_interp1(GCN_THREAD GCNLane& L, uint attr, uint chan, float i) {
    return L.plane[attr & 31][chan & 3].p0 + i * L.plane[attr & 31][chan & 3].p10;
}
GCN_FN float gcn_interp2(GCN_THREAD GCNLane& L, uint attr, uint chan, float j, float previous) {
    return previous + j * L.plane[attr & 31][chan & 3].p20;
}
GCN_FN float gcn_interp_mov(GCN_THREAD GCNLane& L, uint attr, uint chan, uint select) {
    const GCNPlane& p = L.plane[attr & 31][chan & 3];
    return select == 0 ? p.p10 : select == 1 ? p.p20 : p.p0;
}
GCN_FN bool gcn_quad_any(GCN_THREAD GCNQuad& Q, GCN_THREAD GCNLane& L, bool b) {
    uint all[4];
    Q.exchange(L.quadLane, b ? 1u : 0u, all);
    return all[0] | all[1] | all[2] | all[3];
}
GCN_FN uint gcn_quad_shuffle(GCN_THREAD GCNQuad& Q, GCN_THREAD GCNLane& L, uint value, uint lane) {
    uint all[4];
    Q.exchange(L.quadLane, value, all);
    return all[lane & 3];
}
// A compute program's LDS (GCNTranslation::lds), as the Metal build. One
// lane runs per call: a barrier then has nothing to wait for and a group
// decision is this lane's. Unless the lanes of a group run on threads of
// their own, each with gcn_group_sync set to the group's GCNGroupSync: then
// barriers wait for all of them, a decision is the group's vote and LDS
// accesses take turns (tests: random programs exchanging through LDS).
struct GCNGroupSync {
    explicit GCNGroupSync(unsigned lanes) : lanes(lanes) {}
    unsigned lanes, arrived = 0, generation = 0, votes = 0;
    bool decided = false;
    std::mutex m, words;
    std::condition_variable cv;
    // Every lane arrives (with its vote); the last one decides for the group.
    bool meet(bool vote) {
        std::unique_lock<std::mutex> lock(m);
        const unsigned now = generation;
        votes += vote ? 1u : 0u;
        if (++arrived == lanes) { decided = votes != 0; votes = 0; arrived = 0; ++generation; cv.notify_all(); return decided; }
        cv.wait(lock, [&] { return generation != now; });
        return decided; // not overwritten before this lane meets again
    }
};
inline thread_local GCNGroupSync* gcn_group_sync = nullptr;
struct GCNLdsTurn {
    std::unique_lock<std::mutex> lock;
    GCNLdsTurn() { if (gcn_group_sync) lock = std::unique_lock<std::mutex>(gcn_group_sync->words); }
};
#define GCN_TG
typedef uint gcn_lds_word;
GCN_FN void gcn_barrier() { if (gcn_group_sync) gcn_group_sync->meet(false); }
GCN_FN bool gcn_group_any(uint*, bool b) { return gcn_group_sync ? gcn_group_sync->meet(b) : b; }
GCN_FN bool gcn_lds_inside(uint bytes, uint a) { return a < bytes && bytes - a >= 4u; }
GCN_FN uint gcn_lds_load(uint* T, uint bytes, uint a) { GCNLdsTurn turn; a &= ~3u; return gcn_lds_inside(bytes, a) ? T[a >> 2] : 0u; }
GCN_FN void gcn_lds_store(uint* T, uint bytes, uint a, uint value) { GCNLdsTurn turn; a &= ~3u; if (gcn_lds_inside(bytes, a)) T[a >> 2] = value; }
GCN_FN uint gcn_lds_load_bits(uint* T, uint bytes, uint a, uint bits, bool sign) {
    uint r = (gcn_lds_load(T, bytes, a) >> ((a & 3u) * 8u)) & ((1u << bits) - 1u);
    if (sign && ((r >> (bits - 1u)) & 1u) != 0u) r |= ~((1u << bits) - 1u);
    return r;
}
GCN_FN void gcn_lds_store_bits(uint* T, uint bytes, uint a, uint value, uint bits) {
    GCNLdsTurn turn;
    const uint w = a & ~3u;
    if (!gcn_lds_inside(bytes, w)) return;
    const uint shift = (a & 3u) * 8u, mask = ((1u << bits) - 1u) << shift;
    T[w >> 2] = (T[w >> 2] & ~mask) | ((value << shift) & mask);
}
GCN_FN uint gcn_lds_atomic(uint* T, uint bytes, uint a, uint kind, uint data, uint data2) {
    GCNLdsTurn turn;
    a &= ~3u;
    if (!gcn_lds_inside(bytes, a)) return 0u;
    uint& p = T[a >> 2];
    const uint old = p;
    switch (kind) {
    case 0: p = old + data; break;           case 1: p = old - data; break;
    case 2: p = data - old; break;           case 3: p = old >= data ? 0u : old + 1u; break;
    case 4: p = (old == 0u || old > data) ? data : old - 1u; break;
    case 5: p = std::int32_t(old) < std::int32_t(data) ? old : data; break;
    case 6: p = std::int32_t(old) > std::int32_t(data) ? old : data; break;
    case 7: p = old < data ? old : data; break; case 8: p = old > data ? old : data; break;
    case 9: p = old & data; break;           case 10: p = old | data; break;
    case 11: p = old ^ data; break;          case 13: p = data; break;
    case 16: p = old == data ? data2 : old; break;
    default: break;
    }
    return old;
}
} // namespace maxps4::gpu::gcnrt
