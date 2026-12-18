#pragma once
// libSceFont: libraries, renderers and fonts as handles in guest memory,
// glyphs drawn by TrueTypeFace into the game's render surfaces. System font
// sets open the embedded DejaVu Sans (bold for the bold weights); a game's
// own font (file or memory) is used when it is TrueType, else DejaVu Sans
// stands in, and a glyph the game's font lacks comes from DejaVu Sans.
// Layouts follow shadPS4's library: OrbisFontMem (64 bytes),
// OrbisFontRenderSurface (128), OrbisFontStyleFrame (0x60, magic 0x0F09),
// OrbisFontGlyphMetrics (32), OrbisFontRenderOutput (64). Text layout
// (strings, writing lines) and glyph outlines are not served.
#include "maxps4_ps4_guest_memory.h"
#include "maxps4_ps4_truetype.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <vector>

namespace maxps4 {

// The embedded system fonts (maxps4_ps4_libkernel.cpp), decoded once.
const std::vector<uint8_t>& builtin_font_data(bool bold);

class PS4Font {
public:
    static constexpr int32_t error_invalid_parameter = int32_t(0x80460002), error_invalid_memory = int32_t(0x80460003),
        error_invalid_library = int32_t(0x80460004), error_invalid_font = int32_t(0x80460005),
        error_invalid_renderer = int32_t(0x80460007), error_allocation = int32_t(0x80460010),
        error_open_file = int32_t(0x80460011), error_no_fontset = int32_t(0x80460031),
        error_open_failed = int32_t(0x80460036), error_no_glyph = int32_t(0x80460042),
        error_no_surface = int32_t(0x80460050), error_unset = int32_t(0x80460058);
    static constexpr uint16_t memory_magic = 0x0F00, font_magic = 0x0F02, style_magic = 0x0F09;
    static constexpr uint32_t slot_size = 256, chunk_size = 65536;

    // `map(size)`: `size` bytes of writable guest memory for the handles,
    // 0 when there are none. `read(path address, bytes)`: a game file, for
    // sceFontOpenFontFile (false: it cannot be read).
    explicit PS4Font(PS4GuestMemory& memory) : memory_(memory) {}
    void set_mapper(std::function<uint64_t(uint64_t)> map) { std::lock_guard<std::mutex> guard(lock_); map_ = std::move(map); }
    void set_reader(std::function<bool(uint64_t, std::vector<uint8_t>&)> read) { std::lock_guard<std::mutex> guard(lock_); read_ = std::move(read); }
    // Forgets every handle; the guest memory of the handles is the game's
    // process memory, released with it.
    void reset() {
        std::lock_guard<std::mutex> guard(lock_);
        libraries_.clear(); renderers_.clear(); fonts_.clear(); cache_.clear();
        chunks_.clear(); free_.clear(); selections_.fill(0); used_ = 0;
    }

    // sceFontMemoryInit(mem, region, size, interface, mspace, destroy, destroy argument (stack)).
    int32_t memory_init(uint64_t mem, uint64_t region, uint64_t size, uint64_t interface, uint64_t mspace, uint64_t destroy,
                        uint64_t destroy_argument) {
        if (!mem) return error_invalid_parameter;
        uint8_t wire[64]{};
        if (!interface && (!region || !uint32_t(size))) {
            (void)memory_.write(mem, wire, 2);
            return error_invalid_parameter;
        }
        put(wire, 0, memory_magic, 2); put(wire, 4, uint32_t(size), 4); put(wire, 8, region, 8); put(wire, 16, mspace, 8);
        put(wire, 24, interface, 8); put(wire, 32, destroy, 8); put(wire, 40, destroy_argument, 8); put(wire, 56, mspace, 8);
        return memory_.write(mem, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t memory_term(uint64_t mem) {
        if (!mem) return error_invalid_parameter;
        if (!memory_ok(mem)) return error_invalid_memory;
        uint8_t zero[2]{};
        return memory_.write(mem, zero, 2) ? 0 : error_invalid_parameter;
    }
    // sceFontSelectLibraryFt / RendererFt / GlyphsFt(value): a selection
    // block the creation calls take (`kind` 0, 1, 2). 0 when out of memory.
    uint64_t select(uint32_t kind) {
        std::lock_guard<std::mutex> guard(lock_);
        if (kind >= selections_.size()) return 0;
        if (!selections_[kind]) {
            const uint64_t at = allocate();
            uint8_t wire[16]{};
            put(wire, 0, 0x0F10u + kind, 4);
            if (at && memory_.write(at, wire, sizeof wire)) selections_[kind] = at;
        }
        return selections_[kind];
    }
    // sceFontCreateLibrary(WithEdition)(mem, selection, [edition,] Lib*).
    int32_t create_library(uint64_t mem, uint64_t out) { return create(mem, out, libraries_); }
    int32_t create_renderer(uint64_t mem, uint64_t out) { return create(mem, out, renderers_); }
    // sceFontDestroyLibrary(Lib*): its fonts close too. DestroyRenderer(Renderer*).
    int32_t destroy_library(uint64_t pointer) {
        std::lock_guard<std::mutex> guard(lock_);
        uint64_t library = 0;
        if (!pointer || !read64(pointer, library) || !libraries_.count(library)) return error_invalid_library;
        for (auto font = fonts_.begin(); font != fonts_.end();)
            if (font->second.library == library) font = drop(font); else ++font;
        libraries_.erase(library);
        release(library);
        return write64(pointer, 0) ? 0 : error_invalid_parameter;
    }
    int32_t destroy_renderer(uint64_t pointer) {
        std::lock_guard<std::mutex> guard(lock_);
        uint64_t renderer = 0;
        if (!pointer || !read64(pointer, renderer) || !renderers_.count(renderer)) return error_invalid_renderer;
        for (auto& font : fonts_) if (font.second.renderer == renderer) font.second.renderer = 0;
        renderers_.erase(renderer);
        release(renderer);
        return write64(pointer, 0) ? 0 : error_invalid_parameter;
    }
    // SupportSystemFonts, SupportExternalFonts, AttachDeviceCacheBuffer,
    // ClearDeviceCache, SetFontsOpenMode...: the library is checked.
    int32_t library_call(uint64_t library) {
        std::lock_guard<std::mutex> guard(lock_);
        return libraries_.count(library) ? 0 : error_invalid_library;
    }
    // sceFontOpenFontSet(lib, type, mode, params, Handle*): 0x18...... types;
    // the low nibble is the weight (3 light, 4 regular, 5 medium, 7 bold).
    int32_t open_set(uint64_t library, uint32_t type, uint64_t out) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!libraries_.count(library)) return error_invalid_library;
        if (!out) return error_invalid_parameter;
        if ((type >> 24) != 0x18) return error_no_fontset;
        return open(library, builtin((type & 0xf) >= 6), out);
    }
    // sceFontOpenFontMemory(lib, address, size, params, Handle*), OpenFontFile(lib, path, mode, params, Handle*).
    int32_t open_memory(uint64_t library, uint64_t address, uint64_t size, uint64_t out) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!libraries_.count(library)) return error_invalid_library;
        if (!out || !address || !size || size > max_font) return error_invalid_parameter;
        std::vector<uint8_t> data(static_cast<size_t>(size));
        if (!memory_.read(address, data.data(), data.size())) return error_invalid_parameter;
        return open(library, face_of(std::move(data)), out);
    }
    int32_t open_file(uint64_t library, uint64_t path, uint64_t out) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!libraries_.count(library)) return error_invalid_library;
        if (!out || !path) return error_invalid_parameter;
        std::vector<uint8_t> data;
        if (!read_ || !read_(path, data) || data.empty()) return error_open_file;
        return open(library, face_of(std::move(data)), out);
    }
    // sceFontOpenFontInstance(font, setup font or 0, Handle*): the same face,
    // with the setup font's settings (else the font's).
    int32_t open_instance(uint64_t handle, uint64_t setup, uint64_t out) {
        std::lock_guard<std::mutex> guard(lock_);
        const Font* font = find(handle);
        if (!font) return error_invalid_font;
        const Font* from = setup ? find(setup) : font;
        if (!from) return error_invalid_font;
        if (!out) return error_invalid_parameter;
        Font copy = *from;
        copy.face = font->face; copy.library = font->library; copy.renderer = 0;
        const uint64_t at = place_font();
        if (!at) return error_allocation;
        if (!write64(out, at)) { release(at); return error_invalid_parameter; }
        fonts_[at] = copy;
        return 0;
    }
    int32_t close(uint64_t handle) {
        std::lock_guard<std::mutex> guard(lock_);
        auto font = fonts_.find(handle);
        if (font == fonts_.end()) return error_invalid_font;
        drop(font);
        return 0;
    }
    int32_t get_library(uint64_t handle, uint64_t out) {
        std::lock_guard<std::mutex> guard(lock_);
        const Font* font = find(handle);
        if (!font) return error_invalid_font;
        return out && write64(out, font->library) ? 0 : error_invalid_parameter;
    }

    // Scales: pixels (`point` false) or points at the font's DPI. `render`:
    // the renderer's scale (SetupRenderScale*), which rendering uses once set.
    int32_t set_scale(uint64_t handle, float w, float h, bool point, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        Font* font = find(handle);
        if (!font) return error_invalid_font;
        if (!(w > 0) || !(h > 0) || w > 4096 || h > 4096) return error_invalid_parameter;
        Scale& s = render ? font->render_scale : font->scale;
        s.w = w; s.h = h; s.point = point; s.set = true;
        return 0;
    }
    int32_t get_scale(uint64_t handle, uint64_t w, uint64_t h, bool point, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        const Font* font = find(handle);
        if (!font) return error_invalid_font;
        if (!w && !h) return error_invalid_parameter;
        const Scale& s = render && font->render_scale.set ? font->render_scale : font->scale;
        float pw = 0, ph = 0;
        pixels(*font, s, pw, ph);
        if (point) { pw = pw * 72.f / float(font->dpi_h); ph = ph * 72.f / float(font->dpi_v); }
        return (!w || write_float(w, pw)) && (!h || write_float(h, ph)) ? 0 : error_invalid_parameter;
    }
    // sceFontSetResolutionDpi(font, h, v): 0 is 72.
    int32_t set_dpi(uint64_t handle, uint32_t h, uint32_t v) {
        std::lock_guard<std::mutex> guard(lock_);
        Font* font = find(handle);
        if (!font) return error_invalid_font;
        font->dpi_h = h ? h : 72; font->dpi_v = v ? v : 72;
        return 0;
    }
    // Effects: slant (x += ratio * y, within +-1) and weight (kept, not
    // drawn), for the font or (`render`) its renderer.
    int32_t set_slant(uint64_t handle, float ratio, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        Font* font = find(handle);
        if (!font) return error_invalid_font;
        if (!(ratio >= -1.f && ratio <= 1.f)) return error_invalid_parameter;
        (render ? font->render_slant : font->slant) = ratio;
        return 0;
    }
    int32_t get_slant(uint64_t handle, uint64_t out, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        const Font* font = find(handle);
        if (!font) return error_invalid_font;
        return out && write_float(out, render ? font->render_slant : font->slant) ? 0 : error_invalid_parameter;
    }
    int32_t set_weight(uint64_t handle, float x, float y, uint32_t mode, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        Font* font = find(handle);
        if (!font) return error_invalid_font;
        if (!(x > 0) || !(y > 0)) return error_invalid_parameter;
        Weight& w = render ? font->render_weight : font->weight;
        w = {x, y, mode};
        return 0;
    }
    int32_t get_weight(uint64_t handle, uint64_t x, uint64_t y, uint64_t mode, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        const Font* font = find(handle);
        if (!font) return error_invalid_font;
        const Weight& w = render ? font->render_weight : font->weight;
        if (!x && !y && !mode) return error_invalid_parameter;
        return (!x || write_float(x, w.x)) && (!y || write_float(y, w.y)) && (!mode || write32(mode, w.mode)) ? 0 : error_invalid_parameter;
    }
    // sceFontBindRenderer(font, renderer), Unbind / Rebind(font).
    int32_t bind(uint64_t handle, uint64_t renderer) {
        std::lock_guard<std::mutex> guard(lock_);
        Font* font = find(handle);
        if (!font) return error_invalid_font;
        if (!renderers_.count(renderer)) return error_invalid_renderer;
        font->renderer = renderer;
        return 0;
    }
    int32_t unbind(uint64_t handle) {
        std::lock_guard<std::mutex> guard(lock_);
        Font* font = find(handle);
        if (!font) return error_invalid_font;
        font->renderer = 0;
        return 0;
    }
    int32_t font_call(uint64_t handle) {
        std::lock_guard<std::mutex> guard(lock_);
        return find(handle) ? 0 : error_invalid_font;
    }

    // sceFontGetHorizontalLayout(font, {baselineOffset, lineAdvance,
    // decorationExtent}*), GetVerticalLayout(font, {baselineOffsetX,
    // columnAdvance, decorationSpan}*), at the font's scale.
    int32_t layout(uint64_t handle, uint64_t out, bool vertical) {
        std::lock_guard<std::mutex> guard(lock_);
        const Font* font = find(handle);
        uint8_t wire[12]{};
        if (!font) { if (out) (void)memory_.write(out, wire, sizeof wire); return error_invalid_font; }
        if (!out) return error_invalid_parameter;
        float pw = 0, ph = 0;
        pixels(*font, font->scale, pw, ph);
        const TrueTypeFace& face = *font->face;
        const float sy = ph / float(face.units_per_em()), sx = pw / float(face.units_per_em());
        if (vertical) {
            put_float(wire, 0, -pw / 2); put_float(wire, 4, float(face.ascent() - face.descent()) * sx);
        } else {
            put_float(wire, 0, float(face.ascent()) * sy);
            put_float(wire, 4, float(face.ascent() - face.descent() + face.line_gap()) * sy);
        }
        return memory_.write(out, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    // sceFontGetCharGlyphMetrics(font, code, metrics*) at the font's scale;
    // GetRenderCharGlyphMetrics at the renderer's.
    int32_t glyph_metrics(uint64_t handle, uint32_t code, uint64_t out, bool render) {
        std::lock_guard<std::mutex> guard(lock_);
        uint8_t wire[32]{};
        const Font* font = find(handle);
        if (!font) { if (out) (void)memory_.write(out, wire, sizeof wire); return error_invalid_font; }
        if (!out) return error_invalid_parameter;
        float pw = 0, ph = 0;
        pixels(*font, render && font->render_scale.set ? font->render_scale : font->scale, pw, ph);
        const TrueTypeFace* face = nullptr;
        uint32_t glyph = 0;
        if (!resolve(*font, code, face, glyph)) {
            (void)memory_.write(out, wire, sizeof wire);
            return error_no_glyph;
        }
        TrueTypeFace::GlyphMetrics m;
        face->metrics(glyph, m);
        const float sx = pw / float(face->units_per_em()), sy = ph / float(face->units_per_em());
        fill_metrics(wire, *face, m, sx, sy);
        return memory_.write(out, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    // sceFontGetKerning(font, previous, code, {offsetX, offsetY, positionX, positionY}*): none.
    int32_t kerning(uint64_t handle, uint64_t out) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!find(handle)) return error_invalid_font;
        uint8_t wire[16]{};
        return out && memory_.write(out, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }

    // sceFontRenderSurfaceInit(surface, buffer, width bytes, pixel bytes, width, height).
    void surface_init(uint64_t surface, uint64_t buffer, int32_t stride, int32_t pixel, int32_t width, int32_t height) {
        if (!surface) return;
        uint8_t wire[40]{};
        const uint32_t w = width < 0 ? 0 : uint32_t(width), h = height < 0 ? 0 : uint32_t(height);
        put(wire, 0, buffer, 8); put(wire, 8, uint32_t(stride), 4); wire[12] = uint8_t(pixel);
        put(wire, 16, w, 4); put(wire, 20, h, 4); put(wire, 32, w, 4); put(wire, 36, h, 4);
        (void)memory_.write(surface, wire, sizeof wire);
    }
    // sceFontRenderSurfaceSetScissor(surface, x0, y0, w, h): shadPS4's clipping.
    void surface_scissor(uint64_t surface, int32_t x0, int32_t y0, int32_t w, int32_t h) {
        uint8_t wire[40]{};
        if (!surface || !memory_.read(surface, wire, sizeof wire)) return;
        const uint32_t surface_w = uint32_t(get(wire, 16, 4)), surface_h = uint32_t(get(wire, 20, 4));
        if (surface_w) {
            uint32_t x1 = 0, x0_out = 0, w_u = uint32_t(w);
            if (x0 < 0) {
                x1 = std::min(w_u + uint32_t(x0), surface_w);
                if (w_u <= uint32_t(-int64_t(x0))) x1 = 0;
                x0_out = 0;
            } else {
                x1 = x0_out = surface_w;
                if (uint32_t(x0) <= surface_w) {
                    w_u = std::min(w_u, surface_w);
                    x1 = std::min(w_u + uint32_t(x0), surface_w);
                    x0_out = uint32_t(x0);
                }
            }
            put(wire, 24, x0_out, 4); put(wire, 32, x1, 4);
        }
        if (surface_h) {
            uint32_t y0_out = 0, y1 = surface_h, h_u = uint32_t(h);
            bool done = false;
            if (y0 < 0) {
                if (h_u <= uint32_t(-int64_t(y0))) { y1 = 0; done = true; }
            } else {
                y0_out = surface_h;
                if (surface_h < uint32_t(y0)) done = true;
                else { y0_out = uint32_t(y0); h_u = std::min(h_u, surface_h); }
            }
            if (!done && h_u + uint32_t(y0) <= surface_h) y1 = h_u + uint32_t(y0);
            put(wire, 28, y0_out, 4); put(wire, 36, y1, 4);
        }
        (void)memory_.write(surface, wire, sizeof wire);
    }
    // sceFontRenderSurfaceSetStyleFrame(surface, frame or 0).
    int32_t surface_style(uint64_t surface, uint64_t frame) {
        uint8_t flag = 0;
        if (!surface || !memory_.read(surface + 14, &flag, 1)) return error_invalid_parameter;
        uint8_t pointers[16]{};
        if (frame) {
            if (style_word(frame) != style_magic) return error_invalid_parameter;
            put(pointers, 0, frame, 8);
            flag |= 1;
        } else {
            flag &= uint8_t(~1u);
        }
        return memory_.write(surface + 14, &flag, 1) && memory_.write(surface + 40, pointers, sizeof pointers) ? 0 : error_invalid_parameter;
    }

    // sceFontRenderCharGlyphImage(Horizontal/Vertical)(font, code, surface,
    // x, y, metrics*, output*): the glyph with its origin (on the baseline)
    // at (x, y), overwriting the surface's 1-byte (coverage) or 4-byte
    // (coverage in every byte) pixels inside the scissor.
    int32_t render(uint64_t handle, uint32_t code, uint64_t surface, float x, float y, uint64_t metrics_out, uint64_t output) {
        std::lock_guard<std::mutex> guard(lock_);
        uint8_t metrics[32]{}, out[64]{};
        if (metrics_out) (void)memory_.write(metrics_out, metrics, sizeof metrics);
        if (output) (void)memory_.write(output, out, sizeof out);
        const Font* font = find(handle);
        if (!font) return error_invalid_font;
        if (!surface || !metrics_out || !output) return error_invalid_parameter;
        if (!(std::fabs(x) < 1e6f) || !(std::fabs(y) < 1e6f)) return error_invalid_parameter; // NaN too
        uint8_t s[56]{};
        if (!memory_.read(surface, s, sizeof s)) return error_invalid_parameter;
        const uint64_t buffer = get(s, 0, 8);
        const int32_t stride = int32_t(get(s, 8, 4)), width = int32_t(get(s, 16, 4)), height = int32_t(get(s, 20, 4));
        const int bpp = int8_t(s[12]);
        if (!buffer || width <= 0 || height <= 0 || stride <= 0 || (bpp != 1 && bpp != 4)) return error_no_surface;
        // The scale and slant: the renderer's, a style frame's overrides.
        Scale scale = font->render_scale.set ? font->render_scale : font->scale;
        float slant = font->render_slant != 0 ? font->render_slant : font->slant;
        uint32_t dpi_h = font->dpi_h, dpi_v = font->dpi_v;
        if (s[14] & 1) style_overrides(get(s, 40, 8), scale, slant, dpi_h, dpi_v);
        Font view = *font;
        view.dpi_h = dpi_h; view.dpi_v = dpi_v;
        float pw = 0, ph = 0;
        pixels(view, scale, pw, ph);
        if (!(pw > 0 && ph > 0 && pw <= 4096 && ph <= 4096)) return error_invalid_parameter; // points at a huge DPI
        const TrueTypeFace* face = nullptr;
        uint32_t glyph = 0;
        if (!resolve(*font, code, face, glyph)) return error_no_glyph;
        TrueTypeFace::GlyphMetrics m;
        face->metrics(glyph, m);
        const float sx = pw / float(face->units_per_em()), sy = ph / float(face->units_per_em());
        fill_metrics(metrics, *face, m, sx, sy);
        // An eighth of a pixel of placement.
        const float fx = std::floor((x - std::floor(x)) * 8.f) / 8.f, fy = std::floor((y - std::floor(y)) * 8.f) / 8.f;
        const TrueTypeFace::Bitmap* bitmap = rasterized(face, glyph, sx, sy, fx, -fy, slant);
        if (!bitmap) return error_no_glyph;
        const int dest_x = int(std::floor(x)) + bitmap->left, dest_y = int(std::floor(y)) - bitmap->top;
        const int clip_x0 = std::clamp(int(get(s, 24, 4)), 0, width), clip_y0 = std::clamp(int(get(s, 28, 4)), 0, height);
        const int clip_x1 = std::clamp(int(get(s, 32, 4)), 0, width), clip_y1 = std::clamp(int(get(s, 36, 4)), 0, height);
        int update_x = dest_x, update_y = dest_y, update_w = 0, update_h = 0;
        if (bitmap->width > 0 && bitmap->height > 0 && clip_x1 > clip_x0 && clip_y1 > clip_y0) {
            const int row0 = std::max(dest_y, clip_y0), row1 = std::min(dest_y + bitmap->height, clip_y1);
            const int col0 = std::max(dest_x, clip_x0), col1 = std::min(dest_x + bitmap->width, clip_x1);
            update_x = col0; update_y = row0;
            update_w = std::max(0, col1 - col0); update_h = std::max(0, row1 - row0);
            std::vector<uint8_t> row(size_t(std::max(update_w, 0)) * size_t(bpp));
            for (int r = row0; r < row1 && update_w > 0; ++r) {
                const uint8_t* source = bitmap->coverage.data() + size_t(r - dest_y) * size_t(bitmap->width) + size_t(col0 - dest_x);
                if (bpp == 1) std::memcpy(row.data(), source, size_t(update_w));
                else for (int k = 0; k < update_w; ++k) std::memset(row.data() + size_t(k) * 4, source[k], 4);
                if (!memory_.write(buffer + uint64_t(r) * uint64_t(stride) + uint64_t(col0) * uint64_t(bpp), row.data(), row.size()))
                    return error_no_surface;
            }
        }
        // The output: the updated rectangle and the image's metrics, whole
        // pixels around the glyph box (shadPS4's rounding).
        const uint32_t ux = uint32_t(std::max(update_x, 0)), uy = uint32_t(std::max(update_y, 0));
        put(out, 8, buffer + uint64_t(uy) * uint64_t(stride) + uint64_t(ux) * uint64_t(bpp), 8);
        put(out, 16, uint32_t(stride), 4); out[20] = uint8_t(bpp);
        put(out, 24, ux, 4); put(out, 28, uy, 4); put(out, 32, uint32_t(std::max(update_w, 0)), 4); put(out, 36, uint32_t(std::max(update_h, 0)), 4);
        const float bearing_x = get_float(metrics, 8), bearing_y = get_float(metrics, 12), advance = get_float(metrics, 16);
        const float left_f = x + bearing_x, top_f = y + bearing_y, right_f = left_f + get_float(metrics, 0), bottom_f = top_f - get_float(metrics, 4);
        const int left_i = int(std::floor(left_f)), top_i = int(std::ceil(top_f)), right_i = int(std::ceil(right_f)), bottom_i = int(std::floor(bottom_f));
        const float advance_f = x + advance;
        const int advance_i = int(std::ceil(advance_f));
        int stride_i = advance_i;
        if (advance_f != float(advance_i)) {
            const int tmp = int((float(right_i) - right_f) + advance_f);
            stride_i = advance_f <= right_f ? tmp : right_i + 1;
            stride_i = std::max(stride_i, tmp);
        }
        put_float(out, 40, float(left_i) - x); put_float(out, 44, float(top_i) - y);
        put_float(out, 48, float(advance_i) - x); put_float(out, 52, float(stride_i) - x);
        put(out, 56, uint32_t(std::max(0, right_i - left_i)), 4); put(out, 60, uint32_t(std::max(0, top_i - bottom_i)), 4);
        return memory_.write(metrics_out, metrics, sizeof metrics) && memory_.write(output, out, sizeof out) ? 0 : error_invalid_parameter;
    }

    // Style frames (the game's 0x60 bytes): Init; Set/Unset scale (pixels
    // or points), slant and weight; SetResolutionDpi; GetScalePixel.
    int32_t style_init(uint64_t frame) {
        if (!frame) return error_invalid_parameter;
        uint8_t wire[0x60]{};
        put(wire, 0, style_magic, 2); put(wire, 4, 72, 4); put(wire, 8, 72, 4);
        return memory_.write(frame, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t style_scale(uint64_t frame, float w, float h, bool point) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire)) return error_invalid_parameter;
        put(wire, 0x0c, point ? 1u : 0u, 4); put_float(wire, 0x14, w); put_float(wire, 0x18, h);
        wire[2] |= 1;
        return memory_.write(frame, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t style_unset(uint64_t frame, uint8_t bit) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire)) return error_invalid_parameter;
        wire[2] &= uint8_t(~bit);
        return memory_.write(frame, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t style_dpi(uint64_t frame, uint32_t h, uint32_t v) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire)) return error_invalid_parameter;
        put(wire, 4, h ? h : 72, 4); put(wire, 8, v ? v : 72, 4);
        return memory_.write(frame, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t style_slant(uint64_t frame, float ratio) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire)) return error_invalid_parameter;
        put_float(wire, 0x24, std::clamp(ratio, -1.f, 1.f));
        wire[2] |= 2;
        return memory_.write(frame, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t style_weight(uint64_t frame, float x, float y, uint32_t mode) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire) || mode) return error_invalid_parameter;
        put_float(wire, 0x1c, std::clamp(x - 1.f, -0.04f, 0.04f)); put_float(wire, 0x20, std::clamp(y - 1.f, -0.04f, 0.04f));
        wire[2] |= 4;
        return memory_.write(frame, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    int32_t style_get_scale(uint64_t frame, uint64_t w, uint64_t h) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire)) return error_invalid_parameter;
        if (!(wire[2] & 1)) return error_unset;
        if (!w && !h) return error_invalid_parameter;
        const bool point = get(wire, 0x0c, 4) != 0;
        const uint32_t dpi_h = uint32_t(get(wire, 4, 4)), dpi_v = uint32_t(get(wire, 8, 4));
        float pw = get_float(wire, 0x14), ph = get_float(wire, 0x18);
        if (point && dpi_h) pw *= float(dpi_h) / 72.f;
        if (point && dpi_v) ph *= float(dpi_v) / 72.f;
        return (!w || write_float(w, pw)) && (!h || write_float(h, ph)) ? 0 : error_invalid_parameter;
    }

private:
    struct Scale { float w = 16, h = 16; bool point = false, set = false; };
    struct Weight { float x = 1, y = 1; uint32_t mode = 0; };
    struct Font {
        uint64_t library = 0, renderer = 0;
        std::shared_ptr<const TrueTypeFace> face;
        Scale scale, render_scale;
        uint32_t dpi_h = 72, dpi_v = 72;
        float slant = 0, render_slant = 0;
        Weight weight, render_weight;
    };
    static constexpr uint64_t max_font = 64ull << 20;

    static void put(uint8_t* wire, size_t at, uint64_t value, size_t width) {
        for (size_t k = 0; k < width; ++k) wire[at + k] = uint8_t(value >> (8 * k));
    }
    static uint64_t get(const uint8_t* wire, size_t at, size_t width) {
        uint64_t value = 0;
        for (size_t k = 0; k < width; ++k) value |= uint64_t(wire[at + k]) << (8 * k);
        return value;
    }
    static void put_float(uint8_t* wire, size_t at, float value) { uint32_t bits; std::memcpy(&bits, &value, 4); put(wire, at, bits, 4); }
    static float get_float(const uint8_t* wire, size_t at) { const uint32_t bits = uint32_t(get(wire, at, 4)); float value; std::memcpy(&value, &bits, 4); return value; }
    bool read64(uint64_t at, uint64_t& value) { uint8_t wire[8]; if (!memory_.read(at, wire, 8)) return false; value = get(wire, 0, 8); return true; }
    bool write64(uint64_t at, uint64_t value) { uint8_t wire[8]; put(wire, 0, value, 8); return memory_.write(at, wire, 8); }
    bool write32(uint64_t at, uint32_t value) { uint8_t wire[4]; put(wire, 0, value, 4); return memory_.write(at, wire, 4); }
    bool write_float(uint64_t at, float value) { uint8_t wire[4]; put_float(wire, 0, value); return memory_.write(at, wire, 4); }
    bool memory_ok(uint64_t mem) { uint8_t wire[2]{}; return memory_.read(mem, wire, 2) && get(wire, 0, 2) == memory_magic; }
    uint16_t style_word(uint64_t frame) { uint8_t wire[2]{}; return frame && memory_.read(frame, wire, 2) ? uint16_t(get(wire, 0, 2)) : 0; }
    bool style(uint64_t frame, uint8_t* wire) { return frame && memory_.read(frame, wire, 0x60) && get(wire, 0, 2) == style_magic; }
    void style_overrides(uint64_t frame, Scale& scale, float& slant, uint32_t& dpi_h, uint32_t& dpi_v) {
        uint8_t wire[0x60]{};
        if (!style(frame, wire)) return;
        dpi_h = uint32_t(get(wire, 4, 4)) ? uint32_t(get(wire, 4, 4)) : 72;
        dpi_v = uint32_t(get(wire, 8, 4)) ? uint32_t(get(wire, 8, 4)) : 72;
        if (wire[2] & 1) {
            const float w = get_float(wire, 0x14), h = get_float(wire, 0x18);
            if (w > 0 && h > 0 && w <= 4096 && h <= 4096) scale = {w, h, get(wire, 0x0c, 4) != 0, true};
        }
        if (wire[2] & 2) slant = std::clamp(get_float(wire, 0x24), -1.f, 1.f);
    }
    static void pixels(const Font& font, const Scale& s, float& w, float& h) {
        w = s.point ? s.w * float(font.dpi_h) / 72.f : s.w;
        h = s.point ? s.h * float(font.dpi_v) / 72.f : s.h;
    }
    static void fill_metrics(uint8_t* wire, const TrueTypeFace& face, const TrueTypeFace::GlyphMetrics& m, float sx, float sy) {
        const float width = m.empty ? 0 : float(m.x1 - m.x0) * sx, height = m.empty ? 0 : float(m.y1 - m.y0) * sy;
        put_float(wire, 0, width); put_float(wire, 4, height);
        put_float(wire, 8, m.empty ? 0 : float(m.x0) * sx); put_float(wire, 12, m.empty ? 0 : float(m.y1) * sy);
        put_float(wire, 16, float(m.advance) * sx);
        put_float(wire, 20, -width / 2); put_float(wire, 24, 0);
        put_float(wire, 28, float(face.ascent() - face.descent()) * sy);
    }
    // The face drawing `code`: the font's, else DejaVu Sans.
    bool resolve(const Font& font, uint32_t code, const TrueTypeFace*& face, uint32_t& glyph) {
        face = font.face.get();
        glyph = face->glyph(code);
        if (glyph) return true;
        const TrueTypeFace* fallback = builtin(false).get();
        if (fallback != face && (glyph = fallback->glyph(code)) != 0) { face = fallback; return true; }
        return false;
    }
    std::shared_ptr<const TrueTypeFace> builtin(bool bold) {
        auto& face = bold ? bold_ : regular_;
        if (!face) {
            auto made = std::make_shared<TrueTypeFace>();
            (void)made->load(builtin_font_data(bold));
            face = made;
        }
        return face;
    }
    // A game's font, or DejaVu Sans when it is not TrueType.
    std::shared_ptr<const TrueTypeFace> face_of(std::vector<uint8_t> data) {
        auto face = std::make_shared<TrueTypeFace>();
        if (face->load(std::move(data))) return face;
        return builtin(false);
    }
    const TrueTypeFace::Bitmap* rasterized(const TrueTypeFace* face, uint32_t glyph, float sx, float sy, float fx, float fy, float slant) {
        auto bits = [](float v) { uint32_t b; std::memcpy(&b, &v, 4); return b; };
        const auto key = std::make_tuple(face, glyph, bits(sx), bits(sy), bits(fx), bits(fy), bits(slant));
        if (auto found = cache_.find(key); found != cache_.end()) return &found->second;
        TrueTypeFace::Bitmap bitmap;
        if (!face->rasterize(glyph, sx, sy, fx, fy, slant, bitmap)) return nullptr;
        if (cache_.size() >= 4096) cache_.clear();
        return &cache_.emplace(key, std::move(bitmap)).first->second;
    }
    // Closes a font; the glyphs drawn from a face no other font holds are
    // forgotten (a later face may get its address).
    std::map<uint64_t, Font>::iterator drop(std::map<uint64_t, Font>::iterator font) {
        if (font->second.face.use_count() == 1) {
            const TrueTypeFace* face = font->second.face.get();
            for (auto entry = cache_.begin(); entry != cache_.end();)
                entry = std::get<0>(entry->first) == face ? cache_.erase(entry) : std::next(entry);
        }
        release(font->first);
        return fonts_.erase(font);
    }
    Font* find(uint64_t handle) {
        auto found = fonts_.find(handle);
        return found == fonts_.end() ? nullptr : &found->second;
    }
    template <typename Table> int32_t create(uint64_t mem, uint64_t out, Table& table) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!mem || !memory_ok(mem)) return error_invalid_memory;
        if (!out) return error_invalid_parameter;
        const uint64_t at = allocate();
        if (!at) return error_allocation;
        if (!write64(out, at)) { release(at); return error_invalid_parameter; }
        table[at] = mem;
        return 0;
    }
    int32_t open(uint64_t library, std::shared_ptr<const TrueTypeFace> face, uint64_t out) {
        if (!face || !face->loaded()) return error_open_failed;
        const uint64_t at = place_font();
        if (!at) return error_allocation;
        if (!write64(out, at)) { release(at); return error_invalid_parameter; }
        Font font;
        font.library = library;
        font.face = std::move(face);
        fonts_[at] = std::move(font);
        return 0;
    }
    uint64_t place_font() {
        const uint64_t at = allocate();
        uint8_t wire[2];
        put(wire, 0, font_magic, 2);
        if (at && !memory_.write(at, wire, 2)) { release(at); return 0; }
        return at;
    }
    // A zeroed slot_size block of the handle chunks.
    uint64_t allocate() {
        uint64_t at = 0;
        if (!free_.empty()) { at = free_.back(); free_.pop_back(); }
        else {
            if (chunks_.empty() || used_ + slot_size > chunk_size) {
                const uint64_t chunk = map_ ? map_(chunk_size) : 0;
                if (!chunk) return 0;
                chunks_.push_back(chunk);
                used_ = 0;
            }
            at = chunks_.back() + used_;
            used_ += slot_size;
        }
        static const uint8_t zeros[slot_size] = {};
        if (!memory_.write(at, zeros, sizeof zeros)) return 0;
        return at;
    }
    void release(uint64_t at) { if (at) free_.push_back(at); }

    PS4GuestMemory& memory_;
    std::mutex lock_;
    std::function<uint64_t(uint64_t)> map_;
    std::function<bool(uint64_t, std::vector<uint8_t>&)> read_;
    std::map<uint64_t, uint64_t> libraries_, renderers_; // handle -> OrbisFontMem
    std::map<uint64_t, Font> fonts_;
    std::vector<uint64_t> chunks_, free_;
    uint64_t used_ = 0;
    std::array<uint64_t, 3> selections_{};
    std::shared_ptr<const TrueTypeFace> regular_, bold_;
    std::map<std::tuple<const TrueTypeFace*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, TrueTypeFace::Bitmap> cache_;
};

} // namespace maxps4
