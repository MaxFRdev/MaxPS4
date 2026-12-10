// Host command (Linux, FEX linked build): how far a game boots in the engine.
// Usage: ps4-boot-probe <game directory> [frame directory] [press|-] [save directory] [question file]
// Loads <dir>/sce_module/*.prx then <dir>/eboot.bin, links them with the
// engine's HLE (prepare_orbis_general) in import probe mode, so that every
// missing import is a stub reported on stderr at its first call, mounts <dir> as /app0 and runs the
// entry point through FEX with the software GPU backend (each submission is
// executed on the CPU by the GCN interpreter, render targets written linearly).
// Prints the link diagnostic, the run status and
// the guest fault. A display thread sends 60 Hz vblanks and completes every
// flip; with a frame directory, it looks at the first 30 frames, then one in 30,
// and saves those that differ from the last one saved as frame-NNNN.png, NNNN
// being the flip (at most 400). A controller is connected; with "press", it
// presses cross (and options, one time in four) for 3 flips out of 10, to pass
// title screens and menus. The save directory, outside the game's, receives
// sceSaveData's directories; without one, mounting a save fails. One flip in 60
// also prints what each guest thread is doing. The question file is read when it appears, then
// removed: each line "<hex address> <decimal length>" prints that guest memory, so that
// a stalled game can be examined without a debugger. Game files are only read.
#include "../Native/maxps4_fex_runtime.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <sys/uio.h>
#include <unistd.h>

namespace {
// PNG with stored (uncompressed) deflate blocks: RGBA8, no dependency.
uint32_t crc(const uint8_t* p, size_t n, uint32_t c = 0xffffffffU) {
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U)));
    }
    return c;
}
void be32(std::vector<uint8_t>& out, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) out.push_back(uint8_t(v >> s));
}
void chunk(std::ofstream& f, const char* type, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> head;
    be32(head, uint32_t(data.size()));
    head.insert(head.end(), type, type + 4);
    uint32_t c = crc(head.data() + 4, 4);
    c = crc(data.data(), data.size(), c) ^ 0xffffffffU;
    std::vector<uint8_t> tail;
    be32(tail, c);
    f.write((const char*)head.data(), head.size());
    f.write((const char*)data.data(), data.size());
    f.write((const char*)tail.data(), tail.size());
}
bool write_png(const std::string& path, const maxps4_videoout_frame& frame, const std::vector<uint8_t>& pixels) {
    const uint32_t w = frame.width, h = frame.height;
    if (!w || !h || uint64_t(frame.pitch_in_pixels) * 4 * h > pixels.size()) return false;
    const bool bgra = frame.pixel_format == 0x80000000U;
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (w * 4 + 1));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0); // Filter: none.
        const uint8_t* row = pixels.data() + size_t(y) * frame.pitch_in_pixels * 4;
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = row + x * 4;
            raw.push_back(bgra ? p[2] : p[0]); raw.push_back(p[1]);
            raw.push_back(bgra ? p[0] : p[2]); raw.push_back(255);
        }
    }
    std::vector<uint8_t> z{0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (size_t at = 0; at < raw.size() || at == 0; ) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
        at += n;
        if (at == raw.size()) break;
    }
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    be32(z, (b << 16) | a);
    std::vector<uint8_t> ihdr;
    be32(ihdr, w); be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    std::ofstream f(path, std::ios::binary);
    static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    f.write((const char*)signature, 8);
    chunk(f, "IHDR", ihdr);
    chunk(f, "IDAT", z);
    chunk(f, "IEND", {});
    return bool(f);
}
// Answers the question file. Guest memory is at its own address in this process;
// process_vm_readv refuses an unmapped address instead of faulting.
void answer(const std::string& path) {
    std::ifstream file(path);
    if (!file) return;
    std::string line;
    while (std::getline(file, line)) {
        unsigned long long at = 0;
        unsigned length = 0;
        if (std::sscanf(line.c_str(), "%llx %u", &at, &length) != 2 || !length || length > 1U << 20) continue;
        std::vector<uint8_t> bytes(length);
        iovec to{bytes.data(), length}, from{reinterpret_cast<void*>(uintptr_t(at)), length};
        const ssize_t got = process_vm_readv(getpid(), &to, 1, &from, 1, 0);
        std::string text;
        char digits[4];
        for (ssize_t i = 0; i < got; ++i) { std::snprintf(digits, sizeof digits, "%02x", bytes[size_t(i)]); text += digits; }
        std::fprintf(stderr, "mem 0x%llx %zd %s\n", at, got, text.c_str());
    }
    file.close();
    std::remove(path.c_str());
}
// Stands in for the display: vblanks, flip completion, saved frames.
void display(maxps4_fex_engine* engine, const std::string& directory, bool press, const std::string& questions, std::atomic<bool>& done) {
    uint64_t flips = 0;
    unsigned saved = 0;
    std::vector<uint8_t> pixels, last;
    while (!done) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        maxps4_fex_engine_videoout_vblank(engine, 1);
        if (!questions.empty()) answer(questions);
        const uint32_t button = flips / 10 % 4 == 3 ? 0x8 : 0x4000; // Options, cross.
        maxps4_fex_engine_pad_update(engine, press && flips % 10 >= 7 ? button : 0, 128, 128, 128, 128, 0, 0, 1);
        maxps4_videoout_frame frame{};
        if (maxps4_fex_engine_videoout_snapshot(engine, &frame, nullptr, 0)) continue;
        pixels.resize(frame.byte_count);
        if (maxps4_fex_engine_videoout_snapshot(engine, &frame, pixels.data(), pixels.size())) continue;
        if ((flips < 30 || flips % 30 == 0) && !directory.empty() && saved < 400 && pixels != last) {
            last = pixels;
            ++saved;
            char name[40];
            std::snprintf(name, sizeof name, "/frame-%04llu.png", (unsigned long long)flips);
            const bool ok = write_png(directory + name, frame, pixels);
            std::fprintf(stderr, "flip %llu : %ux%u format 0x%x%s -> %s%s\n", (unsigned long long)flips,
                frame.width, frame.height, frame.pixel_format, frame.tiled ? " tiled" : "", name + 1, ok ? "" : " (échec)");
            uint32_t draws = 0, rendered = 0, failed = 0;
            char error[600] = {};
            maxps4_fex_engine_gnm_software_status(engine, &draws, &rendered, &failed, error, sizeof error);
            std::fprintf(stderr, "GPU logiciel : %u dessins, %u rendus, %u échecs%s%s\n", draws, rendered, failed,
                error[0] ? " : " : "", error);
        }
        if (flips && flips % 60 == 0) {
            std::vector<char> text(32768);
            if (!maxps4_fex_engine_thread_activity(engine, text.data(), text.size()))
                std::fprintf(stderr, "fils à l'image %llu :\n%s\n", (unsigned long long)flips, text.data());
        }
        ++flips;
        maxps4_fex_engine_videoout_complete(engine, frame.ticket, 1);
    }
    std::fprintf(stderr, "%llu image(s) présentée(s)\n", (unsigned long long)flips);
}
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fputs("usage: ps4-boot-probe <dossier du jeu> [dossier des images] [press|-] [dossier des sauvegardes] [fichier de questions]\n", stderr); return 2; }
    const std::filesystem::path root = std::filesystem::absolute(argv[1]);
    const std::string frames = argc > 2 ? argv[2] : "";
    if (!frames.empty()) std::filesystem::create_directories(frames);
    maxps4_fex_engine* engine = nullptr;
    if (int e = maxps4_fex_engine_open(&engine)) { std::printf("ouverture FEX refusée (%d)\n", e); return 1; }
    maxps4_fex_engine_set_import_probe(engine, 1);
    char diagnostic[1024] = {};
    uint64_t relocation = 0;
    const int loaded = maxps4_fex_engine_load_game(engine, root.c_str(), &relocation, diagnostic, sizeof diagnostic);
    std::printf("\nchargement : %d (%s)\n%s\n", loaded, loaded ? std::strerror(-loaded) : "ok", diagnostic);
    if (loaded) { maxps4_fex_engine_close(engine); return 1; }
    if (argc > 4) {
        const std::filesystem::path saves = std::filesystem::absolute(argv[4]);
        std::filesystem::create_directories(saves);
        if (maxps4_fex_engine_set_savedata_root(engine, saves.c_str())) std::puts("dossier des sauvegardes refusé");
    }
    std::printf("relocation 0x%llx\n", (unsigned long long)relocation);
    // Software GPU: submissions are drawn on the CPU, then signal their labels, EOP events and flips.
    if (int e = maxps4_fex_engine_gnm_backend(engine, 3)) std::printf("GPU logiciel refusé (%d)\n", e);
    if (int e = maxps4_fex_engine_initialize(engine)) { std::printf("JIT FEX indisponible (%d)\n", e); return 1; }
    uint64_t value = 0, entry = 0;
    uint32_t backend = 0;
    std::fflush(stdout);
    std::atomic<bool> done{false};
    std::thread screen(display, engine, frames, argc > 3 && !std::strcmp(argv[3], "press"),
        std::string(argc > 5 ? argv[5] : ""), std::ref(done));
    const int status = maxps4_fex_engine_run_orbis(engine, &value, &backend, &entry);
    done = true;
    screen.join();
    std::printf("\nexécution : %d (%s), valeur %llu, backend %u, entrée 0x%llx\n", status,
        status ? std::strerror(-status) : "ok", (unsigned long long)value, backend, (unsigned long long)entry);
    maxps4_fex_cpu_report report{};
    if (!maxps4_fex_engine_last_cpu_report(engine, &report))
        std::printf("sortie du processus : %u, statut %d\n", report.exited, report.exit_status);
    maxps4_fex_guest_fault fault{};
    if (!maxps4_fex_engine_last_guest_fault(engine, &fault))
        std::printf("faute invitée : signal %d, adresse 0x%llx, rip 0x%llx\n", fault.signal,
            (unsigned long long)fault.address, (unsigned long long)fault.rip);
    maxps4_fex_engine_close(engine);
    return status ? 1 : 0;
}
