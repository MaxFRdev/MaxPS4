#pragma once
// Software execution of graphics PM4 streams through the GCN interpreter:
// the draws PM4DrawCollector describes run their real vertex and pixel
// programs, with viewport, scissor, culling, rasterization (triangles, rect
// and line lists) in 8x8 tiles of
// 2x2 quads, the depth test and writes to every colour target (the Metal
// renderer's formats, PM4SurfaceFormat.hpp).
// Colour and depth buffers are written linearly in guest memory (PS4 tiling
// is not implemented), where the display and later draws that sample them
// read them back the same way.
// Known limits, each reported or documented rather than guessed: clipping
// to the near plane only (clipped()), no stencil, no depth from the
// pixel program, instance 0 only. Compute dispatches run one thread group
// after another (dispatch()). A reference, not a fast path.
#include "PM4DrawCollector.hpp"
#include "PM4Blend.hpp"
#include "PM4SurfaceFormat.hpp"
#include <atomic>
#include <functional>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>

namespace maxps4::gpu {
class PM4SoftwareRenderer {
public:
    using Stats = PM4DrawStats;
    explicit PM4SoftwareRenderer(const GCNMemory& memory) : memory_(memory), collector_(memory, stats) {
        collector_.otherTargetFormats = true;
        collector_.depthOnlyDraws = true;
    }
    Stats stats;
    // Optional, called before each draw or dispatch runs (a capture records
    // their programs and resources, PS4GnmQueue::capture_start).
    std::function<void(const PM4Draw&)> onDraw;
    std::function<void(const PM4Dispatch&)> onDispatch;
    // Executes one submission; register state persists across submissions.
    void execute(const std::uint32_t* words, std::size_t count) {
        collector_.execute(words, count, [&](const PM4Draw& d) { if (onDraw) onDraw(d); if (render(d)) ++stats.rendered; },
                           [&](const PM4Dispatch& c) { if (onDispatch) onDispatch(c); if (dispatch(c)) ++stats.dispatchesRun; });
    }
    std::uint32_t context(unsigned offset) const { return collector_.context(offset); }
    // The collector's state between submissions (PM4DrawCollector::persistentState).
    std::vector<std::uint32_t> persistentState() const { return collector_.persistentState(); }
    // A capture's collector state, before replaying it (PM4DrawCollector::restoreState).
    bool restoreState(const std::vector<std::uint32_t>& words) { return collector_.restoreState(words); }

private:
    struct Vertex { float pos[4] = {0, 0, 0, 1}; std::array<std::array<float, 4>, 32> param{}; };
    const GCNMemory& memory_;
    PM4DrawCollector collector_;
    // Buffers drawn into so far (linear). A game that loads a tiled texture
    // over an old target would have it read linearly too: not handled.
    std::unordered_set<std::uint64_t> surfaces_;
    PM4SurfaceFormat formats_[8], depthFormat_; // of the current draw
    // Large triangles are drawn by several threads, one row of tiles at a time:
    // tiles never share a pixel. Each has its programs' decoded code and its
    // copies of the draw's textures.
    struct Worker { GCNCodeCache code; GCNImageCache images; };
    std::vector<std::unique_ptr<Worker>> workers_;
    std::mutex failing_;
    std::atomic<bool> failed_{false};
    static constexpr int sharedTiles = 512; // 256x128 pixels
    // One failure a draw, whichever thread meets it first.
    void refuse(const std::string& message) {
        const std::lock_guard<std::mutex> held(failing_);
        if (!failed_.exchange(true)) stats.fail(message);
    }

    static float f(std::uint32_t x) { return gcn_detail::f32(x); }

    // A compute dispatch, one thread group after another. A group's waves
    // (64 threads each, x fastest, then y, then z) share one LDS and take
    // turns: each runs to its next s_barrier, then the next wave, until all
    // have ended. SGPRs: the user data, then the group ids COMPUTE_PGM_RSRC2
    // enables (x, y, z) and TG_SIZE; v0-v2: the thread's x, y, z in its group.
    // Image stores land linearly, in the target's format, and the target is
    // read linearly from then on (surfaces_).
    bool dispatch(const PM4Dispatch& c) {
        const unsigned tx = std::max(1u, c.threads[0]), ty = std::max(1u, c.threads[1]), tz = std::max(1u, c.threads[2]);
        const unsigned threads = tx * ty * tz, waves = (threads + 63) / 64;
        if (!c.program || !c.groups[0] || !c.groups[1] || !c.groups[2]) return true;
        if (threads > 1024) { stats.fail("CS: " + std::to_string(threads) + " threads per group"); return false; }
        const unsigned ldsBytes = ((c.rsrc2 >> 15) & 0x1ff) * 512;
        GCNCodeCache code;
        GCNImageCache images;
        std::vector<std::unique_ptr<GCNWave>> group;
        for (unsigned w = 0; w < waves; ++w) group.push_back(std::make_unique<GCNWave>(memory_, std::min(64u, threads - 64 * w), &code));
        std::vector<std::uint32_t> lds(16384, 0);
        std::vector<std::uint64_t> pc(waves);
        std::vector<bool> running(waves);
        const auto storeTexel = [&](std::uint64_t base, unsigned pitch, unsigned dfmt, unsigned nfmt, unsigned x, unsigned y,
                                    const std::uint32_t value[4]) {
            const PM4SurfaceFormat format = PM4SurfaceFormat::make(dfmt, nfmt == 9 ? 6 : nfmt, 0);
            if (!format.bytes) return 1;
            float colour[4];
            std::uint32_t raw[4];
            for (unsigned k = 0; k < 4; ++k) { raw[k] = value[k]; colour[k] = f(value[k]); }
            std::uint8_t texel[16] = {};
            format.store(texel, colour, raw, 15);
            surfaces_.insert(base);
            return memory_.write(base + (std::uint64_t(y) * pitch + x) * format.bytes, texel, format.bytes) ? 0 : 2;
        };
        for (unsigned gz = 0; gz < c.groups[2]; ++gz)
            for (unsigned gy = 0; gy < c.groups[1]; ++gy)
                for (unsigned gx = 0; gx < c.groups[0]; ++gx) {
                    for (unsigned w = 0; w < waves; ++w) {
                        GCNWave& wave = *group[w];
                        wave.reset();
                        wave.images = &images;
                        wave.linearImages = &surfaces_;
                        wave.storeTexel = storeTexel;
                        wave.stopAtBarrier = waves > 1;
                        wave.ldsBytes = ldsBytes ? ldsBytes : 65536;
                        unsigned n = std::min(16u, c.userCount);
                        for (unsigned k = 0; k < n; ++k) wave.s[k] = c.user[k];
                        if (c.rsrc2 & 0x80) wave.s[n++] = gx;
                        if (c.rsrc2 & 0x100) wave.s[n++] = gy;
                        if (c.rsrc2 & 0x200) wave.s[n++] = gz;
                        if (c.rsrc2 & 0x400) wave.s[n++] = waves | (w << 6); // TG_SIZE: waves in the group, this wave's index
                        for (unsigned lane = 0; lane < wave.lanes(); ++lane) {
                            const unsigned t = 64 * w + lane;
                            wave.v(0, lane) = t % tx; wave.v(1, lane) = t / tx % ty; wave.v(2, lane) = t / (tx * ty);
                        }
                        pc[w] = c.program;
                        running[w] = true;
                    }
                    std::fill(lds.begin(), lds.end(), 0);
                    for (bool any = true; any;) {
                        any = false;
                        for (unsigned w = 0; w < waves; ++w) {
                            if (!running[w]) continue;
                            GCNWave& wave = *group[w];
                            std::swap(wave.lds, lds);
                            const bool ok = wave.run(pc[w]);
                            std::swap(wave.lds, lds);
                            if (!ok) { stats.fail("CS: " + wave.error); return false; }
                            if (wave.atBarrier) { pc[w] = wave.barrierPc; any = true; }
                            else running[w] = false;
                        }
                    }
                }
        return true;
    }

    bool runVertices(const PM4Draw& d, std::vector<Vertex>& out, GCNCodeCache& cache) {
        out.assign(d.indices.size(), Vertex{});
        for (std::size_t first = 0; first < d.indices.size(); first += 64) {
            const unsigned lanes = unsigned(std::min<std::size_t>(64, d.indices.size() - first));
            GCNWave wave(memory_, lanes, &cache);
            wave.linearImages = &surfaces_; // a vertex program may read a target or the depth buffer drawn here
            for (unsigned k = 0; k < d.vsUserCount; ++k) wave.s[k] = d.vsUser[k];
            for (unsigned lane = 0; lane < lanes; ++lane) { wave.v(0, lane) = d.indices[first + lane]; wave.v(3, lane) = 0; }
            if (!wave.run(d.vs)) { stats.fail("VS: " + wave.error); return false; }
            for (const auto& e : wave.exports) {
                for (unsigned lane = 0; lane < lanes; ++lane) {
                    if (!((e.mask >> lane) & 1)) continue;
                    float value[4];
                    for (unsigned c = 0; c < 4; ++c) value[c] = f(e.value[c][lane]);
                    if (e.compressed) {
                        value[0] = gcn_detail::f16(e.value[0][lane] & 0xffff); value[1] = gcn_detail::f16(e.value[0][lane] >> 16);
                        value[2] = gcn_detail::f16(e.value[1][lane] & 0xffff); value[3] = gcn_detail::f16(e.value[1][lane] >> 16);
                    }
                    Vertex& vertex = out[first + lane];
                    if (e.target == 12) for (unsigned c = 0; c < 4; ++c) vertex.pos[c] = value[c];
                    else if (e.target >= 32) for (unsigned c = 0; c < 4; ++c) vertex.param[e.target - 32][c] = value[c];
                }
            }
        }
        return true;
    }

    bool render(const PM4Draw& d) {
        // Points are not rasterized here (the Metal renderer draws them).
        if (d.primitive == 1) { stats.fail("primitive type 1"); return false; }
        for (unsigned slot = 0; slot < 8; ++slot) {
            formats_[slot] = {};
            const PM4Draw::ColourTarget t = colour(d, slot);
            if (!t.base) continue;
            formats_[slot] = PM4SurfaceFormat::make(t.format, t.number, t.swap);
            if (!formats_[slot].bytes) {
                stats.fail("colour target format " + std::to_string(t.format) + " number " + std::to_string(t.number) +
                           " swap " + std::to_string(t.swap));
                return false;
            }
            if (!formats_[slot].integer() && !decodePM4Blend(t.blend).supported()) { stats.fail("blend mode"); return false; }
        }
        // DB_Z_INFO FORMAT: 1 Z_16, 3 Z_32_FLOAT, stored as R16 UNORM and R32 FLOAT.
        depthFormat_ = {};
        if (d.depthTarget && (d.depthTest || d.depthClear)) { // not for the stencil alone
            const unsigned z = collector_.context(0x10) & 3;
            depthFormat_ = PM4SurfaceFormat::make(z == 1 ? 2 : 4, z == 1 ? 0 : 7, 0);
            surfaces_.insert(d.depthTarget);
        }
        for (unsigned slot = 0; slot < 8; ++slot) if (formats_[slot].bytes) surfaces_.insert(colour(d, slot).base);
        if (d.colour && d.fastClear && !clearTarget(d)) { stats.fail("unwritable colour target"); return false; }
        // Gnm's embedded full-screen program has no guest code: it clears depth.
        if (!d.vs && !d.colour) {
            if (!d.depthClear) return true;
            const float value[4] = {d.depthClearValue};
            for (unsigned y = d.scissor[1]; y < d.scissor[3]; ++y) {
                std::vector<std::uint8_t> row(std::size_t(d.depthWidth) * depthFormat_.bytes);
                for (unsigned x = 0; x < d.depthWidth; ++x) depthFormat_.store(&row[std::size_t(x) * depthFormat_.bytes], value, nullptr, 1);
                const std::uint64_t from = std::uint64_t(d.scissor[0]) * depthFormat_.bytes, to = std::uint64_t(d.scissor[2]) * depthFormat_.bytes;
                if (from < to && to <= row.size() &&
                    !memory_.write(d.depthTarget + std::uint64_t(y) * row.size() + from, row.data() + from, std::size_t(to - from))) {
                    stats.fail("unwritable depth buffer"); return false;
                }
            }
            return true;
        }
        GCNCodeCache vsCache;
        workers_.clear(); // textures as they are for this draw
        failed_ = false;
        std::vector<Vertex> vertices;
        if (!runVertices(d, vertices, vsCache)) return false;
        if (d.primitive == 2) { // line list
            for (std::size_t k = 0; k + 1 < vertices.size(); k += 2)
                if (!line(d, vertices[k], vertices[k + 1])) return false;
            return true;
        }
        std::vector<std::array<Vertex, 3>> triangles;
        if (d.primitive == 4) for (std::size_t k = 0; k + 2 < vertices.size(); k += 3) triangles.push_back({vertices[k], vertices[k + 1], vertices[k + 2]});
        else if (d.primitive == 6) for (std::size_t k = 0; k + 2 < vertices.size(); ++k) triangles.push_back({vertices[k], vertices[k + 1], vertices[k + 2]});
        else for (std::size_t k = 0; k + 2 < vertices.size(); k += 3) {
            // A rectangle from three corners; the fourth is v1 + v2 - v0.
            Vertex fourth;
            for (unsigned c = 0; c < 4; ++c) fourth.pos[c] = vertices[k + 1].pos[c] + vertices[k + 2].pos[c] - vertices[k].pos[c];
            for (unsigned p = 0; p < 32; ++p) for (unsigned c = 0; c < 4; ++c)
                fourth.param[p][c] = vertices[k + 1].param[p][c] + vertices[k + 2].param[p][c] - vertices[k].param[p][c];
            triangles.push_back({vertices[k], vertices[k + 1], vertices[k + 2]});
            triangles.push_back({vertices[k + 2], vertices[k + 1], fourth});
        }
        // Every other triangle of a strip turns the other way.
        for (std::size_t k = 0; k < triangles.size(); ++k)
            if (!clipped(d, triangles[k], d.primitive == 6 && (k & 1))) return false;
        return true;
    }
    // A line, one pixel wide: two triangles along it, half a pixel on each
    // side on screen (never culled). Lines with an end behind the eye are
    // dropped (not clipped).
    bool line(const PM4Draw& d, const Vertex& a, const Vertex& b) {
        if (!(a.pos[3] > 0) || !(b.pos[3] > 0)) return true;
        const std::uint32_t vte = d.vte;
        const bool divide = !((vte >> 8) & 1);
        const float sx = (vte & 1) && d.viewport[0] != 0 ? d.viewport[0] : 1.0f, sy = (vte & 4) && d.viewport[2] != 0 ? d.viewport[2] : 1.0f;
        const auto ndc = [&](const Vertex& v, unsigned c) { return divide ? v.pos[c] / v.pos[3] : v.pos[c]; };
        const float dx = (ndc(b, 0) - ndc(a, 0)) * sx, dy = (ndc(b, 1) - ndc(a, 1)) * sy; // in pixels
        const float length = std::sqrt(dx * dx + dy * dy);
        if (!(length > 0) || !std::isfinite(length)) return true;
        const float nx = -dy / length * 0.5f / sx, ny = dx / length * 0.5f / sy; // half a pixel across, before the viewport
        Vertex q[4] = {a, a, b, b};
        const float side[4] = {-1, 1, 1, -1};
        for (unsigned k = 0; k < 4; ++k) {
            const float w = divide ? q[k].pos[3] : 1.0f;
            q[k].pos[0] += side[k] * nx * w;
            q[k].pos[1] += side[k] * ny * w;
        }
        return rasterize(d, {q[0], q[1], q[2]}, false) && rasterize(d, {q[0], q[2], q[3]}, false);
    }
    // Clipping to the near plane (PA_CL_CLIP_CNTL: z >= 0 in DX clip space,
    // z >= -w otherwise; none with ZCLIP_NEAR_DISABLE), then to w > 0, so that
    // a triangle crossing the camera keeps its visible part. Positions and
    // parameters are linear in clip space; the pieces keep the winding.
    bool clipped(const PM4Draw& d, const std::array<Vertex, 3>& t, bool turned) {
        if (d.primitive == 0x11) return rasterize(d, t, turned); // rect lists are on screen already
        const std::uint32_t clip = collector_.context(0x204);
        const bool dx = (clip >> 19) & 1, nearClip = !((clip >> 26) & 1);
        constexpr float tiny = 1e-6f;
        const auto inside = [&](const Vertex& v, unsigned plane) {
            return plane == 0 ? (dx ? v.pos[2] : v.pos[2] + v.pos[3]) : v.pos[3] - tiny;
        };
        std::vector<Vertex> polygon(t.begin(), t.end()), next;
        for (unsigned plane = nearClip ? 0 : 1; plane < 2; ++plane) {
            bool all = true;
            for (const auto& v : polygon) all = all && inside(v, plane) >= 0;
            if (all) continue;
            next.clear();
            for (std::size_t a = 0; a < polygon.size(); ++a) {
                const Vertex& p = polygon[a];
                const Vertex& q = polygon[(a + 1) % polygon.size()];
                const float dp = inside(p, plane), dq = inside(q, plane);
                if (dp >= 0) next.push_back(p);
                if ((dp >= 0) != (dq >= 0)) {
                    const float s = dp / (dp - dq);
                    Vertex m;
                    for (unsigned c = 0; c < 4; ++c) m.pos[c] = p.pos[c] + s * (q.pos[c] - p.pos[c]);
                    for (unsigned k = 0; k < 32; ++k)
                        for (unsigned c = 0; c < 4; ++c) m.param[k][c] = p.param[k][c] + s * (q.param[k][c] - p.param[k][c]);
                    next.push_back(m);
                }
            }
            polygon.swap(next);
            if (polygon.size() < 3) return true;
        }
        for (std::size_t k = 1; k + 1 < polygon.size(); ++k)
            if (!rasterize(d, {polygon[0], polygon[k], polygon[k + 1]}, turned)) return false;
        return true;
    }
    static PM4Draw::ColourTarget colour(const PM4Draw& d, unsigned slot) {
        if (slot) return d.more[slot - 1];
        PM4Draw::ColourTarget t;
        if (d.colour) { t.base = d.target; t.format = d.format; t.number = d.number; t.swap = d.swap; t.mask = d.mask; t.blend = d.blend; }
        return t;
    }
    bool clearTarget(const PM4Draw& d) {
        std::vector<std::uint8_t> row(std::size_t(d.pitch) * formats_[0].bytes);
        const auto* words = reinterpret_cast<const std::uint8_t*>(d.clearWords);
        for (std::size_t k = 0; k < row.size(); ++k) row[k] = words[k % formats_[0].bytes % sizeof d.clearWords];
        for (unsigned y = 0; y < d.height; ++y)
            if (!memory_.write(d.target + std::uint64_t(y) * row.size(), row.data(), row.size())) return false;
        return true;
    }
    // ZFUNC: never, <, =, <=, >, !=, >=, always.
    static bool passes(unsigned func, float z, float stored) {
        switch (func) {
        case 0: return false; case 1: return z < stored; case 2: return z == stored; case 3: return z <= stored;
        case 4: return z > stored; case 5: return z != stored; case 6: return z >= stored; default: return true;
        }
    }
    // The tile's lanes that pass the depth test against the buffer.
    bool testDepth(const PM4Draw& d, const float z[64], std::uint64_t& covered, int tx, int ty) {
        return depthRows(d, covered, tx, ty, false, [&](unsigned lane, float& stored) {
            if (!passes(d.depthFunc, z[lane], stored)) covered &= ~(1ull << lane);
        });
    }
    bool writeDepth(const PM4Draw& d, const float z[64], std::uint64_t covered, int tx, int ty) {
        return depthRows(d, covered, tx, ty, true, [&](unsigned lane, float& stored) { stored = d.depthClear ? d.depthClearValue : z[lane]; });
    }
    template <class Pixel> bool depthRows(const PM4Draw& d, const std::uint64_t& covered, int tx, int ty, bool store, Pixel&& pixel) {
        const unsigned bytes = depthFormat_.bytes;
        for (unsigned row = 0; row < 8; ++row) {
            if (!(covered & rowLanes(row))) continue;
            std::uint8_t texels[32];
            const std::uint64_t address = d.depthTarget + (std::uint64_t(ty + int(row)) * d.depthWidth + std::uint64_t(tx)) * bytes;
            if (!memory_.read(address, texels, 8 * bytes)) { refuse("unreadable depth buffer"); return false; }
            for (unsigned column = 0; column < 8; ++column) {
                const unsigned lane = laneAt(column, row);
                if (!((covered >> lane) & 1)) continue;
                float value[4];
                std::uint32_t raw[4];
                depthFormat_.load(texels + column * bytes, value, raw);
                pixel(lane, value[0]);
                if (store) depthFormat_.store(texels + column * bytes, value, raw, 1);
            }
            if (store && !memory_.write(address, texels, 8 * bytes)) { refuse("unwritable depth buffer"); return false; }
        }
        return true;
    }
    static std::uint64_t rowLanes(unsigned row) { return 0x3333ull << (16 * (row >> 1)) << (2 * (row & 1)); }
    static unsigned laneAt(unsigned column, unsigned row) { return ((row >> 1) * 4 + (column >> 1)) * 4 + (column & 1) + 2 * (row & 1); }

    bool rasterize(const PM4Draw& d, const std::array<Vertex, 3>& t, bool turned) {
        // Viewport transform (PA_CL_VPORT_*, PA_CL_VTE_CNTL).
        const std::uint32_t vte = d.vte;
        float sx[3], sy[3], sz[3], rw[3];
        for (unsigned k = 0; k < 3; ++k) {
            const float w = t[k].pos[3];
            if (!(w > 0)) return true; // behind the eye: clipping is not implemented
            const bool divide = !((vte >> 8) & 1);
            const float x = divide ? t[k].pos[0] / w : t[k].pos[0], y = divide ? t[k].pos[1] / w : t[k].pos[1];
            const float z = t[k].pos[2] / w;
            sx[k] = ((vte & 1) ? x * d.viewport[0] : x) + ((vte & 2) ? d.viewport[1] : 0);
            sy[k] = ((vte & 4) ? y * d.viewport[2] : y) + ((vte & 8) ? d.viewport[3] : 0);
            sz[k] = ((vte & 16) ? z * d.viewport[4] : z) + ((vte & 32) ? d.viewport[5] : 0);
            rw[k] = 1.0f / w;
        }
        const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (area == 0 || !std::isfinite(area)) return true;
        // Positive area: clockwise on screen (y goes down).
        const bool front = ((area > 0) != turned) == d.frontClockwise;
        if (d.primitive != 0x11 && d.primitive != 2 && ((d.cull >> (front ? 0 : 1)) & 1)) return true;
        int minX = int(d.scissor[0]), minY = int(d.scissor[1]), maxX = int(d.scissor[2]), maxY = int(d.scissor[3]);
        minX = std::max(minX, int(std::floor(std::min({sx[0], sx[1], sx[2]}))));
        minY = std::max(minY, int(std::floor(std::min({sy[0], sy[1], sy[2]}))));
        maxX = std::min(maxX, int(std::ceil(std::max({sx[0], sx[1], sx[2]}))) + 1);
        maxY = std::min(maxY, int(std::ceil(std::max({sy[0], sy[1], sy[2]}))) + 1);
        if (depthFormat_.bytes) { maxX = std::min(maxX, int(d.depthWidth)); maxY = std::min(maxY, int(d.depthHeight)); }
        if (minX >= maxX || minY >= maxY) return true;
        const float sign = area > 0 ? 1.0f : -1.0f;
        // Top-left rule: a pixel exactly on an edge belongs to top or left edges only.
        auto edge = [&](unsigned a, unsigned b, float px, float py) {
            return sign * ((sx[b] - sx[a]) * (py - sy[a]) - (sy[b] - sy[a]) * (px - sx[a]));
        };
        auto owns = [&](unsigned a, unsigned b) {
            const float dx = sign * (sx[b] - sx[a]), dy = sign * (sy[b] - sy[a]);
            return (dy == 0 && dx < 0) || dy > 0;
        };
        const bool own[3] = {owns(1, 2), owns(2, 0), owns(0, 1)};
        // Parameter planes as the parameter cache would hold them.
        std::array<std::array<GCNAttributePlane, 4>, 32> planes{};
        for (unsigned attr = 0; attr < 32; ++attr) {
            const std::uint32_t cntl = d.inputCntl[attr];
            const unsigned param = cntl & 0x1f;
            for (unsigned c = 0; c < 4; ++c) {
                if (cntl & 0x20) { // DEFAULT_VAL: (0,0,0,0), (0,0,0,1), (1,1,1,0), (1,1,1,1)
                    const unsigned dv = (cntl >> 8) & 3;
                    planes[attr][c] = {(c == 3 ? (dv & 1) : (dv >> 1)) ? 1.0f : 0.0f, 0, 0}; continue;
                }
                const float p0 = t[0].param[param][c];
                const bool flat = (cntl >> 10) & 1;
                planes[attr][c] = {p0, flat ? 0 : t[1].param[param][c] - p0, flat ? 0 : t[2].param[param][c] - p0};
            }
        }
        const auto tileRow = [&](Worker& worker, GCNWave& wave, int ty) {
            for (int tx = minX & ~7; tx < maxX; tx += 8) {
                wave.reset();
                wave.images = &worker.images;
                wave.linearImages = &surfaces_;
                std::uint64_t covered = 0;
                float depths[64];
                for (unsigned lane = 0; lane < 64; ++lane) {
                    const unsigned quad = lane >> 2;
                    const int x = tx + 2 * int(quad & 3) + int(lane & 1), y = ty + 2 * int(quad >> 2) + int((lane >> 1) & 1);
                    const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                    const float e0 = edge(1, 2, px, py), e1 = edge(2, 0, px, py), e2 = edge(0, 1, px, py);
                    const bool inside = (e0 > 0 || (e0 == 0 && own[0])) && (e1 > 0 || (e1 == 0 && own[1])) &&
                                        (e2 > 0 || (e2 == 0 && own[2]));
                    if (inside && x >= minX && x < maxX && y >= minY && y < maxY) covered |= 1ull << lane;
                    // Barycentrics (also for helper lanes, by extrapolation).
                    const float b0 = e0 / (sign * area), b1 = e1 / (sign * area), b2 = e2 / (sign * area);
                    depths[lane] = std::fmin(std::fmax(b0 * sz[0] + b1 * sz[1] + b2 * sz[2], 0.0f), 1.0f);
                    const float q0 = b0 * rw[0], q1 = b1 * rw[1], q2 = b2 * rw[2], qs = q0 + q1 + q2;
                    const float pi = qs != 0 ? q1 / qs : b1, pj = qs != 0 ? q2 / qs : b2;
                    // SPI_PS_INPUT_ADDR decides the input VGPR layout.
                    static const unsigned sizes[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
                    unsigned reg = 0;
                    for (unsigned bit = 0; bit < 16; ++bit) {
                        if (!((d.psInputAddr >> bit) & 1)) continue;
                        float value[3] = {0, 0, 0};
                        if (bit <= 2) { value[0] = pi; value[1] = pj; }
                        else if (bit == 3) { value[0] = qs; value[1] = q1; value[2] = q2; }
                        else if (bit <= 6) { value[0] = b1; value[1] = b2; }
                        else if (bit == 8) value[0] = px;
                        else if (bit == 9) value[0] = py;
                        else if (bit == 10) value[0] = b0 * sz[0] + b1 * sz[1] + b2 * sz[2];
                        else if (bit == 11) value[0] = qs;
                        else if (bit == 12) value[0] = front || d.primitive == 0x11 || d.primitive == 2 ? 1.0f : 0.0f;
                        else if (bit == 14) { wave.v(reg, lane) = 1; ++reg; continue; }
                        for (unsigned k = 0; k < sizes[bit]; ++k) wave.v(reg + k, lane) = gcn_detail::u32(value[k]);
                        reg += sizes[bit];
                    }
                }
                if (covered && depthFormat_.bytes && d.depthTest && !d.depthClear && !testDepth(d, depths, covered, tx, ty)) return false;
                if (!covered) continue;
                const bool writesDepth = depthFormat_.bytes && (d.depthClear || (d.depthTest && d.depthWrite));
                if (!d.ps) { // depth only, no pixel program
                    if (writesDepth && !writeDepth(d, depths, covered, tx, ty)) return false;
                    continue;
                }
                for (unsigned k = 0; k < d.psUserCount; ++k) wave.s[k] = d.psUser[k];
                wave.setExec(covered);
                wave.attribute = [&](unsigned attr, unsigned chan) { return planes[attr & 31][chan & 3]; };
                if (!wave.run(d.ps)) { refuse("PS: " + wave.error); return false; }
                // Lanes the program discarded export nothing.
                std::uint64_t kept = wave.exports.empty() ? covered : 0;
                for (const auto& e : wave.exports) {
                    kept |= e.mask & covered;
                    if (e.target < 8 && formats_[e.target].bytes && !writeColor(d, colour(d, e.target), formats_[e.target], e, covered, tx, ty)) return false;
                }
                if (writesDepth && kept && !writeDepth(d, depths, kept, tx, ty)) return false;
            }
            return true;
        };
        const int firstRow = minY >> 3, rows = ((maxY + 7) >> 3) - firstRow, columns = ((maxX + 7) >> 3) - (minX >> 3);
        const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
        const unsigned threads = rows * columns < sharedTiles ? 1 : unsigned(std::min<int>(rows, int(std::min(cores, 16u))));
        while (workers_.size() < threads) workers_.push_back(std::make_unique<Worker>());
        std::atomic<int> next{0};
        const auto work = [&](unsigned index) {
            GCNWave wave(memory_, 64, &workers_[index]->code);
            for (int row; !failed_ && (row = next.fetch_add(1)) < rows;)
                if (!tileRow(*workers_[index], wave, (firstRow + row) * 8)) return;
        };
        std::vector<std::thread> others;
        for (unsigned k = 1; k < threads; ++k) others.emplace_back(work, k);
        work(0);
        for (auto& thread : others) thread.join();
        return !failed_;
    }

    bool writeColor(const PM4Draw& d, const PM4Draw::ColourTarget& target, const PM4SurfaceFormat& format, const GCNExport& e,
                    std::uint64_t covered, int tx, int ty) {
        for (unsigned row = 0; row < 8; ++row) {
            // Rows of the tile with no covered pixel may lie past the target.
            if (!(covered & e.mask & rowLanes(row))) continue;
            std::uint8_t pixels[8 * 16];
            const std::uint64_t address = target.base + (std::uint64_t(ty + int(row)) * d.pitch + std::uint64_t(tx)) * format.bytes;
            if (!memory_.read(address, pixels, 8 * format.bytes)) { refuse("unreadable colour target"); return false; }
            bool changed = false;
            for (unsigned column = 0; column < 8; ++column) {
                const unsigned lane = laneAt(column, row);
                if (!((covered >> lane) & 1) || !((e.mask >> lane) & 1)) continue;
                float c[4] = {};
                std::uint32_t raw[4] = {};
                if (e.compressed) {
                    for (unsigned k = 0; k < 4; ++k) {
                        raw[k] = (e.value[k >> 1][lane] >> (16 * (k & 1))) & 0xffff;
                        if (format.number == 5) raw[k] = std::uint32_t(std::int32_t(std::int16_t(raw[k])));
                        c[k] = gcn_detail::f16(raw[k] & 0xffff);
                    }
                } else for (unsigned k = 0; k < 4; ++k) {
                    raw[k] = (e.enable >> k) & 1 ? e.value[k][lane] : 0;
                    c[k] = (e.enable >> k) & 1 ? f(e.value[k][lane]) : (k == 3 ? 1.0f : 0.0f);
                }
                if (((target.blend >> 30) & 1) && !format.integer()) {
                    float dst[4];
                    std::uint32_t unused[4];
                    format.load(pixels + column * format.bytes, dst, unused);
                    blendColor(target.blend, c, dst, d.blendConstant, format.normalized());
                }
                format.store(pixels + column * format.bytes, c, raw, target.mask);
                changed = true;
            }
            if (changed && !memory_.write(address, pixels, 8 * format.bytes)) { refuse("unwritable colour target"); return false; }
        }
        return true;
    }
    // MIN/MAX compare unweighted components; only normalized targets clamp the source.
    static void blendColor(std::uint32_t control, float c[4], const float dst[4], const float constant[4], bool clamp) {
        for (unsigned k = 0; clamp && k < 4; ++k)
            c[k] = std::isnan(c[k]) ? 0.0f : std::fmin(std::fmax(c[k], 0.0f), 1.0f);
        auto factor = [&](unsigned code, unsigned k) -> float {
            switch (code) {
            case 0: return 0; case 1: return 1;
            case 2: return c[k]; case 3: return 1 - c[k];
            case 4: return c[3]; case 5: return 1 - c[3];
            case 6: return dst[3]; case 7: return 1 - dst[3];
            case 8: return dst[k]; case 9: return 1 - dst[k];
            case 10: return k == 3 ? 1.0f : std::fmin(c[3], 1 - dst[3]);
            case 13: return pm4BlendConstant(constant[k]);
            case 14: return 1 - pm4BlendConstant(constant[k]);
            case 19: return pm4BlendConstant(constant[3]);
            case 20: return 1 - pm4BlendConstant(constant[3]);
            default: return 1;
            }
        };
        const auto state = decodePM4Blend(control);
        float out[4];
        for (unsigned k = 0; k < 4; ++k) {
            const auto channel = k == 3 ? state.alpha : state.rgb;
            if (channel.operation == 2) { out[k] = std::fmin(c[k], dst[k]); continue; }
            if (channel.operation == 3) { out[k] = std::fmax(c[k], dst[k]); continue; }
            const float source = c[k] * factor(channel.source, k);
            const float destination = dst[k] * factor(channel.destination, k);
            out[k] = channel.operation == 1 ? source - destination :
                     channel.operation == 4 ? destination - source : source + destination;
        }
        for (unsigned k = 0; k < 4; ++k) c[k] = out[k];
    }
};
} // namespace maxps4::gpu
