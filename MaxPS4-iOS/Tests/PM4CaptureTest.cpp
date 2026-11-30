// A capture (Native/PM4Capture.hpp) replays the draws it recorded: the
// collector state saved when it began (registers set by an earlier
// submission), the submission's words, the pages read, zero pages elided,
// pages partly mapped kept in pieces. Writes argv[1] for Tools/pm4-replay.
#include "../Native/PM4Capture.hpp"
#include "../Native/PM4DrawCollector.hpp"
#include <cassert>
#include <cstdio>
#include <set>
#include <vector>
using namespace maxps4::gpu;
using gcn_detail::u32;
namespace {
struct Arena {
    static constexpr std::uint64_t start = 0x10000;
    std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(0x10000, 0);
    GCNMemory memory{
        [this](std::uint64_t a, void* d, std::size_t n) {
            if (a < start || a - start > bytes.size() || n > bytes.size() - (a - start)) return false;
            std::memcpy(d, bytes.data() + (a - start), n); return true; },
        [this](std::uint64_t a, const void* d, std::size_t n) {
            if (a < start || a - start > bytes.size() || n > bytes.size() - (a - start)) return false;
            std::memcpy(bytes.data() + (a - start), d, n); return true; }};
    void code(std::uint64_t a, std::initializer_list<std::uint32_t> words) {
        for (auto w : words) { std::memcpy(bytes.data() + (a - start), &w, 4); a += 4; }
    }
};
struct Stream {
    std::vector<std::uint32_t> words;
    void set(std::uint8_t opcode, std::uint32_t offset, std::initializer_list<std::uint32_t> values) {
        words.push_back(0xc0000000U | (std::uint32_t(values.size()) << 16) | (std::uint32_t(opcode) << 8));
        words.push_back(offset);
        words.insert(words.end(), values);
    }
    void context(std::uint32_t offset, std::initializer_list<std::uint32_t> v) { set(0x69, offset, v); }
    void shader(std::uint32_t offset, std::initializer_list<std::uint32_t> v) { set(0x76, offset, v); }
    void drawAuto(std::uint32_t count) { words.insert(words.end(), {0xc0012d00U, count, 2}); }
};
struct Seen { std::uint64_t vs, ps, target; unsigned scissor[4]; std::size_t count; };
}
int main(int argc, char** argv) {
    const std::string path = argc > 1 ? argv[1] : "/tmp/pm4-capture-test.mxcap";
    Arena arena;
    constexpr std::uint64_t vs = 0x10000, ps = 0x10100, target = 0x11000;
    arena.code(vs, {0xbeeb03ff, 7, 0x36020081, 0x34020281, 0x360000c2, 0x4a0202c1, 0x4a0000c1, 0x7e020b01,
                    0x7e000b00, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020001, 0xf800020f, 0x03030303, 0xbf810000});
    arena.code(ps, {0xc80c0000, 0xc80d0001, 0x100804ff, 0x3d800000, 0x7e0a0280, 0xf800180f, 0x03050504, 0xbf810000});
    arena.code(0x1f800, {0x12345678});
    // Before the capture: the registers its draw relies on.
    Stream setup;
    setup.shader(0x48, {std::uint32_t(vs >> 8), 0, 0, 0});
    setup.shader(0x08, {std::uint32_t(ps >> 8), 0, 0, 0});
    setup.context(0x318, {std::uint32_t(target >> 8), 1, 1, 0, (0xaU << 2) | (1U << 11), 0});
    setup.context(0x8e, {0xf});
    setup.context(0x10f, {u32(8), u32(8), u32(-4), u32(4), u32(0.5f), u32(0.5f)});
    setup.context(0x206, {0x43f});
    setup.context(0x0c, {0, 16 | (8U << 16)});
    setup.context(0x191, {0});
    setup.context(0x1b3, {0x102, 0x102});
    setup.set(0x79, 0x242, {0x11});
    Stream frame;
    frame.context(0x0d, {4 | (8U << 16)});
    frame.drawAuto(3);

    std::vector<Seen> original, replayed;
    auto note = [](std::vector<Seen>& into) {
        return [&into](const PM4Draw& d) { into.push_back({d.vs, d.ps, d.target, {d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3]}, d.indices.size()}); };
    };
    {
        PM4CaptureWriter* recording = nullptr;
        GCNMemory watched{[&](std::uint64_t a, void* d, std::size_t n) {
                              const bool read = arena.memory.read(a, d, n);
                              if (read && recording) recording->touch(a, n);
                              return read; }, arena.memory.write};
        PM4DrawStats stats;
        PM4DrawCollector collector(watched, stats);
        collector.execute(setup.words.data(), setup.words.size(), [](const PM4Draw&) {});
        PM4CaptureWriter writer(path, arena.memory.read);
        assert(writer.ok());
        recording = &writer;
        writer.state(collector.persistentState());
        writer.flip(target, 16, 8);
        writer.submission(frame.words.data(), frame.words.size());
        collector.execute(frame.words.data(), frame.words.size(), note(original));
        // What the renderer reads: the programs, a page of zeros, a page past the arena's end.
        writer.touch(vs, 0x200);
        writer.touch(0x14000, 16);
        writer.touch(0x1f800, 0x1000);
        writer.flip(target, 16, 8);
        assert(writer.ok() && writer.memoryBytes() == 2 * PM4CaptureWriter::page);
    }
    assert(original.size() == 1 && original[0].scissor[2] == 4);

    const PM4Capture capture = PM4Capture::load(path);
    if (!capture.error.empty()) std::printf("%s\n", capture.error.c_str());
    assert(capture.error.empty());
    unsigned kinds[7] = {};
    for (const auto& r : capture.records) ++kinds[r.kind];
    assert(kinds[1] == 1 && kinds[2] == 1 && kinds[3] == 2 && kinds[4] == 2 && kinds[6] == 1);
    Arena replay;
    replay.bytes.assign(replay.bytes.size(), 0xee);
    std::vector<std::uint32_t> state;
    for (const auto& r : capture.records) {
        if (r.kind == 1) { state.resize(r.payload.size() / 4); std::memcpy(state.data(), r.payload.data(), r.payload.size()); }
        if (r.kind == 3) { assert(r.b + r.a <= 0x20000); std::memcpy(replay.bytes.data() + (r.b - Arena::start), r.payload.data(), r.a); }
        if (r.kind == 6) std::memset(replay.bytes.data() + (r.b - Arena::start), 0, PM4CaptureWriter::page);
    }
    assert(std::memcmp(replay.bytes.data(), arena.bytes.data(), 0x1000) == 0);
    assert(replay.bytes[0x4000] == 0 && std::memcmp(replay.bytes.data() + 0xf800, arena.bytes.data() + 0xf800, 4) == 0);
    PM4DrawStats stats;
    PM4DrawCollector collector(replay.memory, stats);
    assert(collector.restoreState(state));
    for (const auto& r : capture.records)
        if (r.kind == 2) collector.execute(reinterpret_cast<const std::uint32_t*>(r.payload.data()), r.payload.size() / 4, note(replayed));
    assert(replayed.size() == 1);
    assert(replayed[0].vs == original[0].vs && replayed[0].ps == original[0].ps && replayed[0].target == original[0].target &&
           replayed[0].count == original[0].count && std::memcmp(replayed[0].scissor, original[0].scissor, sizeof replayed[0].scissor) == 0);
    std::puts("PASS PM4 capture: collector state, submission and pages read replay the recorded draw");

    // A program no draw read yet is recorded whole: a branch to the next page
    // followed, nothing past s_endpgm, a 64-bit instruction across a page boundary.
    {
        constexpr std::uint64_t entry = 0x11ff0;
        arena.code(entry, {0xbf820000U | 0x402, 0xbf810000U});           // s_branch 0x12ffc · s_endpgm (not reached)
        arena.code(0x12ffc, {0xd2820031U, 0x00000000U, 0xbf810000U});    // VOP3 across 0x13000 · s_endpgm
        arena.code(0x14000, {0xdeadbeefU});                              // past the end: not recorded
        const std::string more = path + ".program";
        {
            PM4CaptureWriter writer(more, arena.memory.read);
            writer.program(entry);
            writer.program(entry); // once per address
            assert(writer.ok() && writer.programCount() == 1);
        }
        const PM4Capture programCapture = PM4Capture::load(more);
        assert(programCapture.error.empty());
        std::set<std::uint64_t> pages;
        for (const auto& r : programCapture.records) if (r.kind == 3 || r.kind == 6) pages.insert(r.b);
        assert(pages.size() == 3 && pages.count(0x11000) && pages.count(0x12000) && pages.count(0x13000) && !pages.count(0x14000));
        std::remove(more.c_str());
        std::puts("PASS PM4 capture: a program is recorded whole, branches followed, nothing past s_endpgm");
    }
}
