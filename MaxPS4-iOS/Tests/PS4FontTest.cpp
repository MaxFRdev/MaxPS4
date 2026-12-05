// libSceFont (maxps4_ps4_font.h) through libkernel: the TrueType reader on
// the embedded DejaVu Sans, memory descriptors, libraries and renderers,
// system font sets (regular and bold), a game's font from memory and from a
// file (TrueType, and DejaVu standing in for anything else), scales in
// pixels and points, layouts and glyph metrics, glyphs drawn into 1- and
// 4-byte surfaces with scissors, style frames and slant, missing glyphs,
// instances, closing and destroying, and the bindings.
#include "../Native/maxps4_ps4_libkernel.h"
#include "GuestELFFixture.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace maxps4;
using S = PS4KernelService;

int main() {
    // The reader alone: DejaVu Sans as fontTools reads it.
    {
        TrueTypeFace face;
        assert(face.load(builtin_font_data(false)));
        assert(face.units_per_em() == 2048 && face.ascent() == 1901 && face.descent() == -483 && face.line_gap() == 0);
        const uint32_t a = face.glyph('A'), e = face.glyph(0xe9), zhe = face.glyph(0x416);
        assert(a == 34 && e == 169 && zhe == 703 && face.glyph(0x4e00) == 0 && face.glyph(0x1f600) == 0);
        TrueTypeFace::GlyphMetrics m;
        assert(face.metrics(a, m) && m.advance == 1401 && m.left_bearing == 16 && m.x0 == 16 && m.y0 == 0 && m.x1 == 1384 && m.y1 == 1493);
        assert(face.metrics(face.glyph(' '), m) && m.advance == 651 && m.empty);
        TrueTypeFace::Bitmap bitmap;
        const float s = 24.f / 2048.f;
        assert(face.rasterize(a, s, s, 0, 0, 0, bitmap) && bitmap.width == 17 && bitmap.height == 18 && bitmap.top == 18 && bitmap.left == 0);
        // The apex is empty at the top corners, solid in the crossbar row.
        assert(bitmap.coverage[0] == 0 && bitmap.coverage[16] == 0 && bitmap.coverage[size_t(12) * 17 + 8] > 200);
        assert(face.rasterize(e, s, s, 0, 0, 0, bitmap) && bitmap.height == 21); // composite: e and acute
        assert(face.rasterize(face.glyph(' '), s, s, 0, 0, 0, bitmap) && bitmap.width == 0 && bitmap.coverage.empty());
        assert(!face.rasterize(a, 0, s, 0, 0, 0, bitmap) && !face.rasterize(100000, s, s, 0, 0, 0, bitmap));
        TrueTypeFace bold;
        assert(bold.load(builtin_font_data(true)) && bold.glyph('A'));
        TrueTypeFace bad;
        std::vector<uint8_t> otto(builtin_font_data(false));
        std::memcpy(otto.data(), "OTTO", 4);
        assert(!bad.load(otto) && !bad.loaded() && !bad.load({1, 2, 3}) && bad.glyph('A') == 0);
        std::vector<uint8_t> cut(builtin_font_data(false).begin(), builtin_font_data(false).begin() + 4000);
        assert(!bad.load(cut));
    }

    GuestELF image;
    auto elf = guest_test::elf(40, 2, true);
    guest_test::put(elf, 8192, 160, 8);
    assert(image.load(elf.data(), elf.size(), 6) == 0);
    PS4VirtualMemory dynamic(image);
    PS4GuestMemory memory(image, &dynamic);
    PS4Libkernel kernel(memory, &dynamic);
    auto invoke = [&](S service, PS4KernelCall call) { return kernel.invoke(service, call); };
    auto floats = [](PS4KernelCall call, float a, float b) { call.xmm[0] = a; call.xmm[1] = b; return call; };
    auto read64 = [&](uint64_t at) { uint64_t v = 0; assert(memory.read(at, &v, 8)); return v; };
    auto read32 = [&](uint64_t at) { uint32_t v = 0; assert(memory.read(at, &v, 4)); return v; };
    auto readf = [&](uint64_t at) { float v = 0; assert(memory.read(at, &v, 4)); return v; };
    auto near = [](float a, float b) { return std::fabs(a - b) < 0.01f; };
    constexpr int32_t bad_parameter = PS4Font::error_invalid_parameter;

    // Bindings.
    assert(resolve_libkernel("whrS4oksXc4", "libSceFont", "libSceFont", 1) == S::font_memory_init);
    assert(resolve_libkernel("n590hj5Oe-k", "libSceFont", "libSceFont", 1) == S::font_create_library_edition);
    assert(resolve_libkernel("cKYtVmeSTcw", "libSceFont", "libSceFont", 1) == S::font_open_set);
    assert(resolve_libkernel("3G4zhgKuxE8", "libSceFont", "libSceFont", 1) == S::font_render_glyph);
    assert(resolve_libkernel("kAenWy1Zw5o", "libSceFont", "libSceFont", 1) == S::font_render_glyph);
    assert(resolve_libkernel("N1EBMeGhf7E", "libSceFont", "libSceFont", 1) == S::font_set_scale_pixel);
    assert(resolve_libkernel("oM+XCzVG3oM", "libSceFontFt", "libSceFontFt", 1) == S::font_select_library);
    assert(resolve_libkernel("4BAhDLdrzUI", "libSceFontFt", "libSceFontFt", 1) == S::succeed);

    // Memory descriptor: a region, or an allocator interface.
    const uint64_t mem = 0x10100, lib_out = 0x10200, renderer_out = 0x10208, handle_out = 0x10210, out = 0x10300;
    assert(invoke(S::font_memory_init, {0, 0x20000, 0x1000, 0, 0, 0}) == bad_parameter);
    assert(invoke(S::font_memory_init, {mem, 0, 0, 0, 0, 0}) == bad_parameter && read32(mem) == 0);
    assert(invoke(S::font_memory_init, {mem, 0, 0, 0x10700, 0x10800, 0x400100}) == 0);
    assert((read32(mem) & 0xffff) == 0x0f00 && read64(mem + 24) == 0x10700 && read64(mem + 16) == 0x10800 && read64(mem + 32) == 0x400100);
    assert(invoke(S::font_create_library_edition, {0x10180, 0, 0, lib_out}) == PS4Font::error_invalid_memory);
    const uint64_t selection = uint64_t(invoke(S::font_select_library, {0}));
    assert(selection >= PS4VirtualMemory::base && invoke(S::font_select_library, {0}) == int64_t(selection));
    assert(invoke(S::font_select_renderer, {0}) != int64_t(selection));
    assert(invoke(S::font_create_library_edition, {mem, selection, 0x0500, 0}) == bad_parameter);
    assert(invoke(S::font_create_library_edition, {mem, selection, 0x0500, lib_out}) == 0);
    const uint64_t library = read64(lib_out);
    assert(library >= PS4VirtualMemory::base);
    assert(invoke(S::font_library_call, {library}) == 0 && invoke(S::font_library_call, {library + 8}) == PS4Font::error_invalid_library);
    assert(invoke(S::font_create_renderer_edition, {mem, 0, 0x0500, renderer_out}) == 0);
    const uint64_t renderer = read64(renderer_out);
    assert(renderer && renderer != library);

    // A system font set; the scale in pixels and points.
    assert(invoke(S::font_open_set, {library, 0x20000000, 0, 0, handle_out}) == PS4Font::error_no_fontset);
    assert(invoke(S::font_open_set, {library + 1, 0x18070044, 0, 0, handle_out}) == PS4Font::error_invalid_library);
    assert(invoke(S::font_open_set, {library, 0x18070044, 0, 0, handle_out}) == 0);
    const uint64_t font = read64(handle_out);
    assert(font && (read32(font) & 0xffff) == 0x0f02);
    assert(invoke(S::font_set_scale_pixel, floats({font}, 32, 32)) == 0);
    assert(invoke(S::font_set_scale_pixel, floats({font}, 0, 32)) == bad_parameter);
    assert(invoke(S::font_set_scale_pixel, floats({font + 4}, 32, 32)) == PS4Font::error_invalid_font);
    assert(invoke(S::font_get_scale_pixel, {font, out, out + 4}) == 0 && readf(out) == 32 && readf(out + 4) == 32);
    assert(invoke(S::font_get_scale_point, {font, out, 0}) == 0 && readf(out) == 32); // 72 DPI
    assert(invoke(S::font_set_dpi, {font, 144, 0}) == 0 && invoke(S::font_get_scale_point, {font, out, out + 4}) == 0);
    assert(readf(out) == 16 && readf(out + 4) == 32);
    assert(invoke(S::font_set_scale_point, floats({font}, 16, 32)) == 0 && invoke(S::font_get_scale_pixel, {font, out, out + 4}) == 0);
    assert(readf(out) == 32 && readf(out + 4) == 32);
    assert(invoke(S::font_set_dpi, {font, 0, 0}) == 0 && invoke(S::font_set_scale_pixel, floats({font}, 32, 32)) == 0);

    // Layouts and metrics at 32 pixels: DejaVu's 2048 units.
    assert(invoke(S::font_horizontal_layout, {font, out}) == 0);
    assert(near(readf(out), 1901 * 32 / 2048.f) && near(readf(out + 4), 2384 * 32 / 2048.f) && readf(out + 8) == 0);
    assert(invoke(S::font_vertical_layout, {font, out}) == 0 && readf(out) == -16);
    assert(invoke(S::font_horizontal_layout, {font + 8, out}) == PS4Font::error_invalid_font && readf(out) == 0);
    assert(invoke(S::font_glyph_metrics, {font, 'A', out}) == 0);
    assert(near(readf(out), 1368 * 32 / 2048.f) && near(readf(out + 4), 1493 * 32 / 2048.f));
    assert(near(readf(out + 8), 16 * 32 / 2048.f) && near(readf(out + 12), 1493 * 32 / 2048.f) && near(readf(out + 16), 1401 * 32 / 2048.f));
    assert(invoke(S::font_glyph_metrics, {font, 0x4e00, out}) == PS4Font::error_no_glyph && readf(out + 16) == 0);
    assert(invoke(S::font_kerning, {font, 'A', 'V', out}) == 0 && readf(out) == 0);

    // A 1-byte surface: 'A' with its origin at (4, 30), 24 pixels.
    uint64_t pixels = 0;
    assert(dynamic.map(0, PS4VirtualMemory::page_size, 3, 0x1002, -1, 0, pixels) == ps4::ok);
    const uint64_t surface = 0x10400, metrics = 0x10500, output = 0x10540;
    std::vector<uint8_t> clear(64 * 48, 0);
    assert(memory.write(pixels, clear.data(), clear.size()));
    assert(invoke(S::font_surface_init, {surface, pixels, 64, 1, 64, 48}) == 0);
    assert(read64(surface) == pixels && read32(surface + 8) == 64 && read32(surface + 32) == 64 && read32(surface + 36) == 48);
    assert(invoke(S::font_bind, {font, renderer}) == 0 && invoke(S::font_bind, {font, renderer + 8}) == PS4Font::error_invalid_renderer);
    assert(invoke(S::font_render_scale_pixel, floats({font}, 24, 24)) == 0);
    assert(invoke(S::font_get_render_scale_pixel, {font, out, out + 4}) == 0 && readf(out) == 24);
    assert(invoke(S::font_render_glyph_metrics, {font, 'A', out}) == 0 && near(readf(out + 16), 1401 * 24 / 2048.f));
    assert(invoke(S::font_render_glyph, floats({font, 'A', surface, metrics, output}, 4, 30)) == 0);
    std::vector<uint8_t> drawn(64 * 48);
    assert(memory.read(pixels, drawn.data(), drawn.size()));
    auto at = [&](int x, int y) { return drawn[size_t(y) * 64 + size_t(x)]; };
    assert(at(4 + 8, 30 - 6) > 200);               // the crossbar
    assert(at(4, 12) == 0 && at(40, 20) == 0 && at(10, 31) == 0); // around it
    int written = 0, first_row = 48, last_row = -1;
    for (int y = 0; y < 48; ++y) for (int x = 0; x < 64; ++x) if (at(x, y)) { ++written; first_row = std::min(first_row, y); last_row = std::max(last_row, y); }
    assert(written > 60 && first_row == 12 && last_row == 29);
    assert(read32(output + 24) == 4 && read32(output + 28) == 12 && read32(output + 32) == 17 && read32(output + 36) == 18);
    assert(read64(output + 8) == pixels + 12 * 64 + 4 && read32(output + 16) == 64);
    assert(near(readf(metrics + 16), 1401 * 24 / 2048.f) && read32(output + 56) == 17 && read32(output + 60) == 18);

    // A scissor clips; nothing is written outside it.
    assert(memory.write(pixels, clear.data(), clear.size()));
    assert(invoke(S::font_surface_scissor, {surface, 10, 0, 4, 48}) == 0 && read32(surface + 24) == 10 && read32(surface + 32) == 14);
    assert(invoke(S::font_render_glyph, floats({font, 'A', surface, metrics, output}, 4, 30)) == 0);
    assert(memory.read(pixels, drawn.data(), drawn.size()));
    for (int y = 0; y < 48; ++y) for (int x = 0; x < 64; ++x) if (x < 10 || x >= 14) assert(at(x, y) == 0);
    assert(read32(output + 24) == 10 && read32(output + 32) == 4);
    assert(invoke(S::font_surface_scissor, {surface, uint64_t(-5LL), uint64_t(-100LL), 20, 50}) == 0);
    assert(read32(surface + 24) == 0 && read32(surface + 32) == 15 && read32(surface + 28) == 0 && read32(surface + 36) == 0);
    assert(invoke(S::font_surface_scissor, {surface, 0, 0, 64, 48}) == 0);

    // A 4-byte surface takes the coverage in every byte; a space draws nothing.
    std::vector<uint8_t> wide(16 * 4 * 32, 0x11);
    assert(memory.write(pixels, wide.data(), wide.size()));
    assert(invoke(S::font_surface_init, {surface, pixels, 64, 4, 16, 32}) == 0);
    assert(invoke(S::font_render_glyph, floats({font, 'I', surface, metrics, output}, 2, 24)) == 0);
    assert(memory.read(pixels, wide.data(), wide.size()));
    bool full = false;
    for (size_t k = 0; k < wide.size(); k += 4) {
        assert(wide[k] == wide[k + 1] && wide[k] == wide[k + 2] && wide[k] == wide[k + 3]);
        full = full || wide[k] > 200;
    }
    assert(full);
    assert(invoke(S::font_render_glyph, floats({font, ' ', surface, metrics, output}, 2, 24)) == 0);
    assert(read32(output + 32) == 0 && readf(metrics + 16) > 5);
    assert(invoke(S::font_render_glyph, floats({font, 0x4e00, surface, metrics, output}, 2, 24)) == PS4Font::error_no_glyph);
    assert(read64(output + 8) == 0 && readf(metrics + 16) == 0);
    assert(invoke(S::font_surface_init, {surface, pixels, 64, 2, 16, 32}) == 0);
    assert(invoke(S::font_render_glyph, floats({font, 'I', surface, metrics, output}, 2, 24)) == PS4Font::error_no_surface);
    assert(invoke(S::font_render_glyph, floats({font, 'I', surface, 0, output}, 2, 24)) == bad_parameter);
    assert(invoke(S::font_surface_init, {surface, pixels, 64, 1, 64, 48}) == 0);
    assert(invoke(S::font_render_glyph, floats({font, 'I', surface, metrics, output}, NAN, 24)) == bad_parameter);
    assert(invoke(S::font_render_glyph, floats({font, 'I', surface, metrics, output}, 2, 3e9f)) == bad_parameter);
    assert(invoke(S::font_set_dpi, {font, 0xffffffffu, 72}) == 0 && invoke(S::font_render_scale_point, floats({font}, 24, 24)) == 0);
    assert(invoke(S::font_render_glyph, floats({font, 'I', surface, metrics, output}, 2, 24)) == bad_parameter);
    assert(invoke(S::font_set_dpi, {font, 0, 0}) == 0 && invoke(S::font_render_scale_pixel, floats({font}, 24, 24)) == 0);

    // Coverage sums: bold heavier; a slant widens the glyph, same ink.
    auto ink = [&](uint64_t handle, float slant, int& width) {
        std::vector<uint8_t> blank(64 * 48, 0);
        assert(memory.write(pixels, blank.data(), blank.size()));
        assert(invoke(S::font_surface_init, {surface, pixels, 64, 1, 64, 48}) == 0);
        assert(invoke(S::font_render_slant, floats({handle}, slant, 0)) == 0);
        assert(invoke(S::font_render_glyph, floats({handle, 'l', surface, metrics, output}, 20, 40)) == 0);
        assert(memory.read(pixels, blank.data(), blank.size()));
        int sum = 0;
        for (uint8_t value : blank) sum += value;
        width = int(read32(output + 32)); // the drawn width
        return sum;
    };
    assert(invoke(S::font_open_set, {library, 0x18070047, 0, 0, handle_out}) == 0);
    const uint64_t heavy = read64(handle_out);
    assert(invoke(S::font_set_scale_pixel, floats({heavy}, 32, 32)) == 0);
    assert(invoke(S::font_render_scale_pixel, floats({heavy}, 24, 24)) == 0);
    int upright = 0, leaning = 0, bold_width = 0;
    const int regular_ink = ink(font, 0, upright), bold_ink = ink(heavy, 0, bold_width), slanted_ink = ink(font, 0.3f, leaning);
    assert(bold_ink > regular_ink * 5 / 4 && leaning > upright + 3 && std::abs(slanted_ink - regular_ink) < regular_ink / 5);
    assert(invoke(S::font_get_render_slant, {font, out}) == 0 && near(readf(out), 0.3f));
    assert(invoke(S::font_render_slant, floats({font}, 2, 0)) == bad_parameter);
    assert(invoke(S::font_render_slant, floats({font}, 0, 0)) == 0);
    assert(invoke(S::font_set_weight, floats({font, 0}, 1.02f, 1.02f)) == 0);
    assert(invoke(S::font_get_weight, {font, out, out + 4, out + 8}) == 0 && near(readf(out), 1.02f) && read32(out + 8) == 0);

    // Style frames: a surface's frame overrides the scale.
    const uint64_t frame = 0x10600;
    assert(invoke(S::font_style_init, {frame}) == 0 && (read32(frame) & 0xffff) == 0x0f09 && read32(frame + 4) == 72);
    assert(invoke(S::font_style_get_scale_pixel, {frame, out, out + 4}) == PS4Font::error_unset);
    assert(invoke(S::font_style_scale_point, floats({frame}, 24, 24)) == 0 && invoke(S::font_style_dpi, {frame, 144, 144}) == 0);
    assert(invoke(S::font_style_get_scale_pixel, {frame, out, 0}) == 0 && readf(out) == 48);
    assert(invoke(S::font_style_scale_pixel, floats({frame + 1}, 24, 24)) == bad_parameter);
    assert(invoke(S::font_surface_init, {surface, pixels, 64, 1, 64, 48}) == 0);
    assert(invoke(S::font_surface_style, {surface, frame}) == 0 && read64(surface + 40) == frame);
    assert(invoke(S::font_render_glyph, floats({font, 'A', surface, metrics, output}, 0, 47)) == 0);
    assert(read32(output + 36) >= 34 && near(readf(metrics + 16), 1401 * 48 / 2048.f));
    assert(invoke(S::font_style_unset_scale, {frame}) == 0 && invoke(S::font_style_get_scale_pixel, {frame, out, 0}) == PS4Font::error_unset);
    assert(invoke(S::font_style_slant, floats({frame}, 0.25f, 0)) == 0 && invoke(S::font_style_unset_slant, {frame}) == 0);
    assert(invoke(S::font_style_weight, floats({frame, 1}, 1.1f, 1.1f)) == bad_parameter);
    assert(invoke(S::font_surface_style, {surface, 0}) == 0 && read64(surface + 40) == 0);
    assert(invoke(S::font_surface_style, {surface, 0x10700}) == bad_parameter);

    // A game's font from memory: TrueType, or DejaVu for anything else.
    const auto& dejavu = builtin_font_data(false);
    uint64_t blob = 0;
    assert(dynamic.map(0, 32 * PS4VirtualMemory::page_size, 3, 0x1002, -1, 0, blob) == ps4::ok);
    assert(memory.write(blob, dejavu.data(), dejavu.size()));
    assert(invoke(S::font_open_memory, {library, blob, dejavu.size(), 0, handle_out}) == 0);
    const uint64_t game = read64(handle_out);
    assert(invoke(S::font_set_scale_pixel, floats({game}, 32, 32)) == 0 && invoke(S::font_glyph_metrics, {game, 'A', out}) == 0);
    assert(near(readf(out + 16), 1401 * 32 / 2048.f));
    std::vector<uint8_t> otf(4096, 0);
    std::memcpy(otf.data(), "OTTO", 4);
    assert(memory.write(blob, otf.data(), otf.size()) && invoke(S::font_open_memory, {library, blob, 4096, 0, handle_out}) == 0);
    assert(read64(handle_out) != game && invoke(S::font_glyph_metrics, {read64(handle_out), 'A', out}) == 0);
    assert(invoke(S::font_open_memory, {library, blob, 0, 0, handle_out}) == bad_parameter);
    assert(invoke(S::font_open_memory, {library, 0x7f0000000000, 4096, 0, handle_out}) == bad_parameter);

    // From a file of the game: the path through the mounts.
    char root[] = "/tmp/maxps4-font-XXXXXX";
    assert(::mkdtemp(root));
    const std::string path = std::string(root) + "/font.ttf";
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0 && ::write(fd, dejavu.data(), dejavu.size()) == ssize_t(dejavu.size()) && ::close(fd) == 0);
    assert(kernel.mount("/app0", root) == 0);
    assert(memory.write(0x10800, "/app0/font.ttf", 15) && memory.write(0x10840, "/app0/none.ttf", 15));
    assert(invoke(S::font_open_file, {library, 0x10800, 0, 0, handle_out}) == 0 && read64(handle_out));
    const uint64_t from_file = read64(handle_out);
    assert(invoke(S::font_open_file, {library, 0x10840, 0, 0, handle_out}) == PS4Font::error_open_file);
    assert(invoke(S::font_open_file, {library, 0x10800, 0, 0, 0}) == bad_parameter);

    // Instances share the face and take the setup font's settings.
    assert(invoke(S::font_open_instance, {from_file, font, handle_out}) == 0);
    const uint64_t instance = read64(handle_out);
    assert(invoke(S::font_get_scale_pixel, {instance, out, 0}) == 0 && readf(out) == 32);
    assert(invoke(S::font_get_library, {instance, out}) == 0 && read64(out) == library);
    assert(invoke(S::font_open_instance, {from_file, font + 8, handle_out}) == PS4Font::error_invalid_font);

    // Closing, unbinding, destroying.
    assert(invoke(S::font_unbind, {font}) == 0 && invoke(S::font_call, {font}) == 0);
    assert(invoke(S::font_close, {instance}) == 0 && invoke(S::font_close, {instance}) == PS4Font::error_invalid_font);
    assert(invoke(S::font_open_set, {library, 0x18070044, 0, 0, handle_out}) == 0 && read64(handle_out) == instance); // slot reused
    assert(invoke(S::font_destroy_renderer, {renderer_out}) == 0 && read64(renderer_out) == 0);
    assert(invoke(S::font_destroy_renderer, {renderer_out}) == PS4Font::error_invalid_renderer);
    assert(invoke(S::font_destroy_library, {lib_out}) == 0 && read64(lib_out) == 0);
    assert(invoke(S::font_close, {font}) == PS4Font::error_invalid_font && invoke(S::font_close, {game}) == PS4Font::error_invalid_font);
    assert(invoke(S::font_destroy_library, {lib_out}) == PS4Font::error_invalid_library);
    assert(invoke(S::font_memory_term, {mem}) == 0 && invoke(S::font_memory_term, {mem}) == PS4Font::error_invalid_memory);
    assert(invoke(S::font_memory_term, {0}) == bad_parameter);

    // Without process memory, handles cannot be made.
    {
        PS4Libkernel bare(memory);
        assert(bare.invoke(S::font_memory_init, {mem, 0x20000, 0x1000, 0, 0, 0}) == 0);
        assert(bare.invoke(S::font_create_library_edition, {mem, 0, 0, lib_out}) == PS4Font::error_allocation);
        assert(bare.invoke(S::font_select_library, {0}) == 0);
    }
    kernel.reset();
    std::string cleanup = "rm -rf " + std::string(root);
    assert(std::system(cleanup.c_str()) == 0);
    std::puts("PASS libSceFont: TrueType reader, memory, libraries, renderers, system and game fonts, scales, layouts, metrics, surfaces, scissors, style frames, slant, instances, bindings");
}
