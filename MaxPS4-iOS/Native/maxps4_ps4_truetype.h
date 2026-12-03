#pragma once
// A TrueType reader and anti-aliased rasterizer for libSceFont
// (maxps4_ps4_font.h): sfnt and TrueType collections, cmap formats 4 and
// 12, hhea/hmtx metrics, simple and composite glyf outlines. Quadratic
// curves are flattened and the outline is filled by signed area
// accumulation (non-zero, as TrueType draws). Other outline formats (CFF)
// are refused at load. Every read is bounds-checked: the data can be a
// game's own font file.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace maxps4 {

class TrueTypeFace {
public:
    // Font units; y up from the baseline.
    struct GlyphMetrics { int advance = 0, left_bearing = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0; bool empty = true; };
    // Coverage 0-255, row 0 at the top. `left`: pixels from the origin to
    // column 0; `top`: pixels from the baseline up to row 0.
    struct Bitmap { int width = 0, height = 0, left = 0, top = 0; std::vector<uint8_t> coverage; };

    // `index`: the font of a collection (ttcf). False for anything else
    // than TrueType outlines with the tables below.
    bool load(std::vector<uint8_t> data, uint32_t index = 0) {
        *this = TrueTypeFace{};
        data_ = std::move(data);
        uint32_t base = 0;
        if (tag(0) == tag_of("ttcf")) {
            const uint32_t fonts = u32(8);
            if (index >= fonts || !in(12 + 4ull * index, 4)) return fail();
            base = u32(12 + 4 * index);
        } else if (index) {
            return fail();
        }
        if (!in(base, 12)) return fail();
        const uint32_t version = u32(base);
        if (version != 0x00010000 && version != tag_of("true")) return fail(); // "OTTO": CFF
        const uint16_t tables = u16(base + 4);
        if (!in(base + 12, 16ull * tables)) return fail();
        for (uint16_t k = 0; k < tables; ++k) {
            const uint32_t at = base + 12 + 16u * k, name = u32(at), offset = u32(at + 8), length = u32(at + 12);
            if (!in(offset, length)) continue;
            Table* table = name == tag_of("head") ? &head_ : name == tag_of("hhea") ? &hhea_ : name == tag_of("maxp") ? &maxp_ :
                           name == tag_of("hmtx") ? &hmtx_ : name == tag_of("loca") ? &loca_ : name == tag_of("glyf") ? &glyf_ :
                           name == tag_of("cmap") ? &cmap_ : name == tag_of("OS/2") ? &os2_ : nullptr;
            if (table) *table = {offset, length};
        }
        if (head_.length < 54 || hhea_.length < 36 || maxp_.length < 6 || !hmtx_.length || !loca_.length ||
            !glyf_.length || !cmap_.length)
            return fail();
        units_per_em_ = u16(head_.offset + 18);
        long_loca_ = u16(head_.offset + 50) != 0;
        glyphs_ = u16(maxp_.offset + 4);
        ascent_ = s16(hhea_.offset + 4);
        descent_ = s16(hhea_.offset + 6);
        line_gap_ = s16(hhea_.offset + 8);
        horizontal_metrics_ = u16(hhea_.offset + 34);
        if (units_per_em_ < 16 || units_per_em_ > 16384 || !glyphs_ || !horizontal_metrics_ ||
            4ull * horizontal_metrics_ > hmtx_.length || loca_.length < (long_loca_ ? 4ull : 2ull) * (glyphs_ + 1ull))
            return fail();
        if (os2_.length >= 30) {
            strikeout_size_ = s16(os2_.offset + 26);
            strikeout_position_ = s16(os2_.offset + 28);
        }
        if (!select_cmap()) return fail();
        loaded_ = true;
        return true;
    }
    bool loaded() const { return loaded_; }
    int units_per_em() const { return units_per_em_; }
    int ascent() const { return ascent_; }
    int descent() const { return descent_; } // Negative below the baseline.
    int line_gap() const { return line_gap_; }
    int glyph_count() const { return glyphs_; }
    // The glyph of a Unicode scalar, 0 (.notdef) when the font has none.
    uint32_t glyph(uint32_t code) const {
        if (!loaded_) return 0;
        if (cmap_format_ == 12) {
            const uint32_t groups = u32(cmap_subtable_ + 12);
            uint32_t low = 0, high = groups;
            while (low < high) {
                const uint32_t middle = (low + high) / 2, at = cmap_subtable_ + 16 + 12 * middle;
                const uint32_t first = u32(at), last = u32(at + 4);
                if (code < first) high = middle;
                else if (code > last) low = middle + 1;
                else {
                    const uint32_t id = u32(at + 8) + (code - first);
                    return id < glyphs_ ? id : 0;
                }
            }
            return 0;
        }
        if (code > 0xffff) return 0;
        const uint32_t at = cmap_subtable_, segments = u16(at + 6) / 2u;
        const uint32_t ends = at + 14, starts = ends + 2 * segments + 2, deltas = starts + 2 * segments,
                       ranges = deltas + 2 * segments;
        for (uint32_t k = 0; k < segments; ++k) {
            if (code > u16(ends + 2 * k)) continue;
            const uint16_t first = u16(starts + 2 * k);
            if (code < first) return 0;
            const uint16_t delta = u16(deltas + 2 * k), range = u16(ranges + 2 * k);
            uint32_t id = 0;
            if (!range) {
                id = (code + delta) & 0xffff;
            } else {
                const uint64_t where = uint64_t(ranges) + 2 * k + range + 2ull * (code - first);
                if (!in(where, 2)) return 0;
                id = u16(uint32_t(where));
                if (id) id = (id + delta) & 0xffff;
            }
            return id < glyphs_ ? id : 0;
        }
        return 0;
    }
    bool metrics(uint32_t id, GlyphMetrics& out) const {
        out = {};
        if (!loaded_ || id >= glyphs_) return false;
        const uint32_t metric = std::min<uint32_t>(id, horizontal_metrics_ - 1u);
        out.advance = u16(hmtx_.offset + 4 * metric);
        if (id < horizontal_metrics_) out.left_bearing = s16(hmtx_.offset + 4 * id + 2);
        else {
            const uint64_t at = uint64_t(hmtx_.offset) + 4ull * horizontal_metrics_ + 2ull * (id - horizontal_metrics_);
            if (at + 2 <= uint64_t(hmtx_.offset) + hmtx_.length) out.left_bearing = s16(uint32_t(at));
        }
        uint32_t at = 0, length = 0;
        if (!glyph_data(id, at, length)) return false;
        if (length >= 10) {
            out.x0 = s16(at + 2); out.y0 = s16(at + 4); out.x1 = s16(at + 6); out.y1 = s16(at + 8);
            out.empty = out.x1 <= out.x0 || out.y1 <= out.y0;
        }
        return true;
    }
    int strikeout_size() const { return strikeout_size_; }
    int strikeout_position() const { return strikeout_position_; }

    // The glyph at `scale_x`/`scale_y` pixels per font unit, its origin
    // moved by (`shift_x`, `shift_y`) pixels (y up), and sheared by `slant`
    // (x += slant * y) for synthetic italics. False for a bad glyph; an
    // empty glyph (a space) gives an empty bitmap.
    bool rasterize(uint32_t id, float scale_x, float scale_y, float shift_x, float shift_y, float slant, Bitmap& out) const {
        out = {};
        if (!loaded_ || id >= glyphs_ || !(scale_x > 0) || !(scale_y > 0) || scale_x > 64 || scale_y > 64) return false;
        std::vector<Point> points;
        std::vector<size_t> ends;
        int budget = 256; // Glyphs visited: a composite may name itself many times over.
        if (!outline(id, Transform{}, 0, budget, points, ends)) return false;
        if (points.empty()) return true;
        for (auto& p : points) {
            p.x = (p.x + slant * p.y) * scale_x + shift_x;
            p.y = p.y * scale_y + shift_y;
        }
        float x0 = points[0].x, x1 = x0, y0 = points[0].y, y1 = y0;
        for (const auto& p : points) { x0 = std::min(x0, p.x); x1 = std::max(x1, p.x); y0 = std::min(y0, p.y); y1 = std::max(y1, p.y); }
        const int left = int(std::floor(x0)), right = int(std::ceil(x1)), top = int(std::ceil(y1)), bottom = int(std::floor(y0));
        const int width = std::max(right - left, 1), height = std::max(top - bottom, 1);
        if (width > 2048 || height > 2048) return false; // 16 MiB of accumulation at most
        out.width = width; out.height = height; out.left = left; out.top = top;
        const size_t stride = size_t(width) + 2;
        std::vector<float> area(stride * size_t(height) + 2, 0.f);
        auto map = [&](const Point& p) { return Point{p.x - float(left), float(top) - p.y, true}; };
        size_t first = 0;
        for (size_t end : ends) {
            if (end <= first) { first = end; continue; }
            flatten(points, first, end, [&](Point a, Point b) { line(area, stride, width, height, map(a), map(b)); });
            first = end;
        }
        out.coverage.assign(size_t(width) * height, 0);
        for (int y = 0; y < height; ++y) {
            float sum = 0; // A row of a closed outline adds up to zero.
            for (size_t x = 0; x < stride; ++x) {
                sum += area[size_t(y) * stride + x];
                if (x < size_t(width)) out.coverage[size_t(y) * width + x] = uint8_t(std::min(std::fabs(sum), 1.f) * 255.f + 0.5f);
            }
        }
        return true;
    }

private:
    struct Table { uint32_t offset = 0, length = 0; };
    struct Point { float x = 0, y = 0; bool on = true; };
    struct Transform { float a = 1, b = 0, c = 0, d = 1, dx = 0, dy = 0; };

    static constexpr uint32_t tag_of(const char (&t)[5]) {
        return uint32_t(uint8_t(t[0])) << 24 | uint32_t(uint8_t(t[1])) << 16 | uint32_t(uint8_t(t[2])) << 8 | uint8_t(t[3]);
    }
    bool in(uint64_t at, uint64_t length) const { return at <= data_.size() && length <= data_.size() - at; }
    uint32_t tag(uint32_t at) const { return in(at, 4) ? u32(at) : 0; }
    uint16_t u16(uint32_t at) const { return in(at, 2) ? uint16_t(data_[at] << 8 | data_[at + 1]) : 0; }
    int16_t s16(uint32_t at) const { return int16_t(u16(at)); }
    uint32_t u32(uint32_t at) const { return in(at, 4) ? uint32_t(u16(at)) << 16 | u16(at + 2) : 0; }
    bool fail() { const auto keep = std::move(data_); *this = TrueTypeFace{}; (void)keep; return false; }

    // A Unicode subtable: (3,10) or (0,4+) format 12 first, else (3,1) or
    // (0,*) format 4.
    bool select_cmap() {
        const uint32_t at = cmap_.offset, count = u16(at + 2);
        if (!in(at + 4, 8ull * count)) return false;
        uint32_t format4 = 0, format12 = 0;
        for (uint32_t k = 0; k < count; ++k) {
            const uint16_t platform = u16(at + 4 + 8 * k), encoding = u16(at + 6 + 8 * k);
            const uint32_t offset = u32(at + 8 + 8 * k);
            if (offset >= cmap_.length) continue;
            const uint32_t subtable = at + offset;
            const bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
            if (!unicode) continue;
            const uint16_t format = u16(subtable);
            if (format == 12 && in(subtable, 16) && in(subtable + 16, 12ull * u32(subtable + 12))) format12 = subtable;
            if (format == 4 && in(subtable, 14) && in(subtable, u16(subtable + 2)) &&
                in(subtable + 14, 8ull * (u16(subtable + 6) / 2u) + 2))
                format4 = subtable;
        }
        if (format12) { cmap_format_ = 12; cmap_subtable_ = format12; return true; }
        if (format4) { cmap_format_ = 4; cmap_subtable_ = format4; return true; }
        return false;
    }
    bool glyph_data(uint32_t id, uint32_t& at, uint32_t& length) const {
        uint64_t start = 0, end = 0;
        if (long_loca_) { start = u32(loca_.offset + 4 * id); end = u32(loca_.offset + 4 * id + 4); }
        else { start = 2ull * u16(loca_.offset + 2 * id); end = 2ull * u16(loca_.offset + 2 * id + 2); }
        if (end < start || end > glyf_.length) return false;
        at = uint32_t(glyf_.offset + start);
        length = uint32_t(end - start);
        return true;
    }
    // The outline of glyph `id` in font units through `t`, appended:
    // `ends` holds one past each contour's last point.
    bool outline(uint32_t id, const Transform& t, int depth, int& budget, std::vector<Point>& points, std::vector<size_t>& ends) const {
        if (depth > 8 || id >= glyphs_ || --budget < 0 || points.size() > 65536) return false;
        uint32_t at = 0, length = 0;
        if (!glyph_data(id, at, length)) return false;
        if (!length) return true;
        if (length < 10) return false;
        const uint32_t end = at + length;
        const int16_t contours = s16(at);
        auto apply = [&](float x, float y) { return Point{t.a * x + t.c * y + t.dx, t.b * x + t.d * y + t.dy, true}; };
        if (contours >= 0) {
            uint32_t p = at + 10;
            if (uint64_t(p) + 2ull * contours + 2 > end) return false;
            std::vector<uint16_t> last(static_cast<size_t>(contours));
            for (int k = 0; k < contours; ++k) { last[size_t(k)] = u16(p); p += 2; }
            const uint32_t count = contours ? uint32_t(last.back()) + 1 : 0;
            for (int k = 1; k < contours; ++k) if (last[size_t(k)] < last[size_t(k - 1)]) return false;
            const uint16_t instructions = u16(p);
            p += 2 + instructions;
            if (p > end || count > 65535) return false;
            std::vector<uint8_t> flags(count);
            for (uint32_t k = 0; k < count;) {
                if (p >= end) return false;
                const uint8_t flag = data_[p++];
                flags[k++] = flag;
                if (flag & 8) {
                    if (p >= end) return false;
                    for (uint8_t repeat = data_[p++]; repeat && k < count; --repeat) flags[k++] = flag;
                }
            }
            std::vector<int> xs(count), ys(count);
            int value = 0;
            for (uint32_t k = 0; k < count; ++k) {
                const uint8_t flag = flags[k];
                if (flag & 2) { if (p >= end) return false; value += (flag & 16) ? data_[p] : -int(data_[p]); ++p; }
                else if (!(flag & 16)) { if (p + 2 > end) return false; value += s16(p); p += 2; }
                xs[k] = value;
            }
            value = 0;
            for (uint32_t k = 0; k < count; ++k) {
                const uint8_t flag = flags[k];
                if (flag & 4) { if (p >= end) return false; value += (flag & 32) ? data_[p] : -int(data_[p]); ++p; }
                else if (!(flag & 32)) { if (p + 2 > end) return false; value += s16(p); p += 2; }
                ys[k] = value;
            }
            uint32_t first = 0;
            for (int k = 0; k < contours; ++k) {
                const uint32_t stop = uint32_t(last[size_t(k)]) + 1;
                for (uint32_t q = first; q < stop; ++q) {
                    Point point = apply(float(xs[q]), float(ys[q]));
                    point.on = (flags[q] & 1) != 0;
                    points.push_back(point);
                }
                ends.push_back(points.size());
                first = stop;
            }
            return true;
        }
        // Composite: components until MORE_COMPONENTS is clear.
        uint32_t p = at + 10;
        for (int components = 0; components < 64; ++components) {
            if (p + 4 > end) return false;
            const uint16_t flags = u16(p), component = u16(p + 2);
            p += 4;
            float dx = 0, dy = 0;
            if (flags & 1) { if (p + 4 > end) return false; dx = s16(p); dy = s16(p + 2); p += 4; }
            else { if (p + 2 > end) return false; dx = int8_t(data_[p]); dy = int8_t(data_[p + 1]); p += 2; }
            if (!(flags & 2)) dx = dy = 0; // Point matching: not supported, placed at the origin.
            Transform c;
            auto f2dot14 = [&](uint32_t q) { return float(s16(q)) / 16384.f; };
            if (flags & 8) { if (p + 2 > end) return false; c.a = c.d = f2dot14(p); p += 2; }
            else if (flags & 0x40) { if (p + 4 > end) return false; c.a = f2dot14(p); c.d = f2dot14(p + 2); p += 4; }
            else if (flags & 0x80) {
                if (p + 8 > end) return false;
                c.a = f2dot14(p); c.b = f2dot14(p + 2); c.c = f2dot14(p + 4); c.d = f2dot14(p + 6); p += 8;
            }
            c.dx = dx; c.dy = dy;
            const Transform combined{t.a * c.a + t.c * c.b, t.b * c.a + t.d * c.b, t.a * c.c + t.c * c.d, t.b * c.c + t.d * c.d,
                                     t.a * c.dx + t.c * c.dy + t.dx, t.b * c.dx + t.d * c.dy + t.dy};
            if (!outline(component, combined, depth + 1, budget, points, ends)) return false;
            if (!(flags & 0x20)) return true;
        }
        return false;
    }
    // The contour [first, end) as line segments: off-curve points are
    // quadratic controls, with an on-curve point implied between two.
    template <typename Emit> static void flatten(const std::vector<Point>& p, size_t first, size_t end, Emit emit) {
        const size_t n = end - first;
        size_t start = first;
        while (start < end && !p[start].on) ++start;
        Point origin;
        if (start == end) {
            // Only off-curve points: start between the first two.
            const Point& second = p[first + 1 < end ? first + 1 : first];
            origin = {(p[first].x + second.x) / 2, (p[first].y + second.y) / 2, true};
            start = first;
        } else {
            origin = p[start];
        }
        Point current = origin, control{};
        bool pending = false;
        for (size_t k = 1; k <= n; ++k) {
            const Point& q = p[first + (start - first + k) % n];
            if (q.on) {
                if (pending) curve(current, control, q, emit); else emit(current, q);
                current = q; pending = false;
            } else if (pending) {
                const Point middle{(control.x + q.x) / 2, (control.y + q.y) / 2, true};
                curve(current, control, middle, emit);
                current = middle; control = q;
            } else {
                control = q; pending = true;
            }
        }
        if (pending) curve(current, control, origin, emit);
        else if (current.x != origin.x || current.y != origin.y) emit(current, origin);
    }
    template <typename Emit> static void curve(Point a, Point c, Point b, Emit& emit) {
        const float dx = a.x - 2 * c.x + b.x, dy = a.y - 2 * c.y + b.y;
        const int steps = std::clamp(int(std::sqrt(std::sqrt(dx * dx + dy * dy) * 4.f)) + 1, 1, 32);
        Point previous = a;
        for (int k = 1; k <= steps; ++k) {
            const float t = float(k) / float(steps), u = 1 - t;
            const Point next{u * u * a.x + 2 * u * t * c.x + t * t * b.x, u * u * a.y + 2 * u * t * c.y + t * t * b.y, true};
            emit(previous, next);
            previous = next;
        }
    }
    // Signed area accumulation of one edge (y down, pixel units), in rows
    // of `stride` cells: the running sum along a row is the coverage.
    static void line(std::vector<float>& a, size_t stride, int width, int height, Point p0, Point p1) {
        if (p0.y == p1.y) return;
        float direction = 1;
        if (p0.y > p1.y) { std::swap(p0, p1); direction = -1; }
        p0.x = std::clamp(p0.x, 0.f, float(width)); p1.x = std::clamp(p1.x, 0.f, float(width));
        const float dxdy = (p1.x - p0.x) / (p1.y - p0.y);
        float x = p0.x;
        if (p0.y < 0) x -= p0.y * dxdy;
        const int from = std::max(int(p0.y), 0), to = std::min(int(std::ceil(p1.y)), height);
        for (int y = from; y < to; ++y) {
            const size_t row = size_t(y) * stride;
            const float dy = std::min(float(y + 1), p1.y) - std::max(float(y), p0.y);
            const float next = std::clamp(x + dxdy * dy, 0.f, float(width));
            const float d = dy * direction;
            const float x0 = std::min(x, next), x1 = std::max(x, next);
            const float x0floor = std::floor(x0);
            const int x0i = int(x0floor), x1i = int(std::ceil(x1));
            if (x1i <= x0i + 1) {
                const float middle = 0.5f * (x + next) - x0floor;
                a[row + size_t(x0i)] += d - d * middle;
                a[row + size_t(x0i) + 1] += d * middle;
            } else {
                const float s = 1.f / (x1 - x0), x0f = x0 - x0floor, a0 = 0.5f * s * (1 - x0f) * (1 - x0f);
                const float x1f = x1 - float(x1i) + 1, am = 0.5f * s * x1f * x1f;
                a[row + size_t(x0i)] += d * a0;
                if (x1i == x0i + 2) {
                    a[row + size_t(x0i) + 1] += d * (1 - a0 - am);
                } else {
                    const float a1 = s * (1.5f - x0f);
                    a[row + size_t(x0i) + 1] += d * (a1 - a0);
                    for (int xi = x0i + 2; xi < x1i - 1; ++xi) a[row + size_t(xi)] += d * s;
                    const float a2 = a1 + float(x1i - x0i - 3) * s;
                    a[row + size_t(x1i) - 1] += d * (1 - a2 - am);
                }
                a[row + size_t(x1i)] += d * am;
            }
            x = next;
        }
    }

    std::vector<uint8_t> data_;
    Table head_, hhea_, maxp_, hmtx_, loca_, glyf_, cmap_, os2_;
    uint32_t cmap_subtable_ = 0, cmap_format_ = 0;
    int units_per_em_ = 0, ascent_ = 0, descent_ = 0, line_gap_ = 0, strikeout_size_ = 0, strikeout_position_ = 0;
    uint32_t glyphs_ = 0, horizontal_metrics_ = 0;
    bool long_loca_ = false, loaded_ = false;
};

} // namespace maxps4
