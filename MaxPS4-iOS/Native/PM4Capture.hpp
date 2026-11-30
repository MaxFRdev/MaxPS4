#pragma once
// A capture of the game's GPU work over a few displayed frames, to replay it
// away from the iPhone (Tools/pm4-replay): every submission's PM4 words, the
// collector's register state when it began, each guest page the renderer
// read (as it was at its first read), every program a draw or dispatch names
// (whole, even for draws still waiting for their pipeline) and the displayed
// buffers. It holds the
// game's own data (programs, textures): analysis only, never committed.
//
// File: the magic "MXCAP1\0\0", then records, little-endian:
//   u32 kind, u32 a, u64 b, then a payload of `a` bytes (kinds 1, 2, 3, 5)
//   1 collector state  a = bytes                 payload: u32 words (PM4DrawCollector::persistentState)
//   2 submission       a = bytes                 payload: the PM4 words
//   3 memory           a = bytes, b = address    payload: the bytes
//   4 flip             a = width | height << 16, b = the displayed buffer's address
//   5 note             a = bytes                 payload: text (why the capture ended early)
//   6 zero page        b = address               a 4 KiB page of zeros, no payload
#include "GCNDecoder.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

namespace maxps4::gpu {

struct PM4CaptureRecord { std::uint32_t kind, a; std::uint64_t b; };
static_assert(sizeof(PM4CaptureRecord) == 16, "capture record header");

class PM4CaptureWriter {
public:
    static constexpr std::uint64_t page = 4096;
    // `read`: guest memory, as the renderer reads it. `limit`: memory bytes
    // recorded at most (the capture ends with a note past it).
    PM4CaptureWriter(const std::string& path, std::function<bool(std::uint64_t, void*, std::size_t)> read,
                     std::uint64_t limit = 1536ull << 20)
        : read_(std::move(read)), limit_(limit) {
        file_ = std::fopen(path.c_str(), "wb");
        if (file_) std::fwrite("MXCAP1\0\0", 1, 8, file_);
    }
    ~PM4CaptureWriter() { close(); }
    PM4CaptureWriter(const PM4CaptureWriter&) = delete;
    PM4CaptureWriter& operator=(const PM4CaptureWriter&) = delete;
    bool ok() const { return file_ && !failed_; }
    std::uint64_t bytes() const { return written_; }
    std::uint64_t memoryBytes() const { return memory_; }
    bool full() const { return memory_ >= limit_; }
    void state(const std::vector<std::uint32_t>& words) { record(1, std::uint32_t(4 * words.size()), 0, words.data()); }
    void submission(const std::uint32_t* words, std::size_t count) { record(2, std::uint32_t(4 * count), 0, words); }
    void flip(std::uint64_t address, std::uint32_t width, std::uint32_t height) { record(4, width | height << 16, address, nullptr); }
    void note(const std::string& text) { record(5, std::uint32_t(text.size()), 0, text.data()); }
    // The pages of [address, address + size) not recorded yet, as they are now.
    void touch(std::uint64_t address, std::uint64_t size) {
        if (!ok() || !size || full()) return;
        for (std::uint64_t at = address & ~(page - 1); at < address + size && !full(); at += page) {
            if (!pages_.insert(at).second) continue;
            std::uint8_t bytes[page];
            if (read_(at, bytes, page)) { keep(at, bytes, page); continue; }
            // A page partly mapped: its readable 256-byte pieces.
            for (std::uint64_t piece = 0; piece < page; piece += 256)
                if (read_(at + piece, bytes, 256)) keep(at + piece, bytes, 256);
        }
    }
    // A program's whole code, branches followed to s_endpgm. The renderer
    // reads a program only when it builds its pipeline or encodes its draw:
    // a draw waiting for its pipeline reads none, and CoD's first capture
    // held the pixel programs of 104 pairs out of 562. Once per address.
    void program(std::uint64_t entry) {
        if (!ok() || !entry || full() || !programs_.insert(entry).second) return;
        std::vector<std::uint64_t> work{entry};
        std::unordered_set<std::uint64_t> seen;
        while (!work.empty() && seen.size() < maxInstructions) {
            std::uint64_t pc = work.back();
            work.pop_back();
            while (seen.size() < maxInstructions && seen.insert(pc).second) {
                std::uint32_t words[3] = {};
                std::size_t available = 0;
                if (read_(pc, words, sizeof words)) available = 3;
                else while (available < 3 && read_(pc + 4 * available, &words[available], 4)) ++available;
                GCNInstruction i{};
                if (!available || decodeGCNInstruction(words, available, std::size_t(pc / 4), i) != GCNError::none) break;
                touch(pc, 4ull * i.size);
                const std::uint64_t next = pc + 4ull * i.size;
                if (i.encoding == GCNEncoding::sopp) {
                    const std::uint64_t target = pc + 4 + 4 * std::int64_t(std::int16_t(i.word0 & 0xffff));
                    if (i.opcode == 1) break;                                   // s_endpgm
                    if (i.opcode == 2) { work.push_back(target); break; }       // s_branch
                    if (i.opcode >= 4 && i.opcode <= 9) work.push_back(target); // s_cbranch_*
                }
                pc = next;
            }
        }
    }
    std::size_t programCount() const { return programs_.size(); }
    void close() {
        if (file_) std::fclose(file_);
        file_ = nullptr;
    }

private:
    void keep(std::uint64_t address, const std::uint8_t* bytes, std::uint64_t size) {
        bool zero = size == page;
        for (std::uint64_t k = 0; k < size && zero; ++k) zero = bytes[k] == 0;
        if (zero) { record(6, 0, address, nullptr); return; }
        record(3, std::uint32_t(size), address, bytes);
        memory_ += size;
    }
    void record(std::uint32_t kind, std::uint32_t a, std::uint64_t b, const void* payload) {
        if (!ok()) return;
        const PM4CaptureRecord head{kind, a, b};
        const bool hasPayload = kind == 1 || kind == 2 || kind == 3 || kind == 5;
        if (std::fwrite(&head, sizeof head, 1, file_) != 1 || (hasPayload && a && std::fwrite(payload, 1, a, file_) != a)) failed_ = true;
        written_ += sizeof head + (hasPayload ? a : 0);
    }
    std::FILE* file_ = nullptr;
    std::function<bool(std::uint64_t, void*, std::size_t)> read_;
    static constexpr std::size_t maxInstructions = 1u << 16;
    std::unordered_set<std::uint64_t> pages_, programs_;
    std::uint64_t limit_, memory_ = 0, written_ = 0;
    bool failed_ = false;
};

// A capture read back: its records in order, payloads included.
struct PM4Capture {
    struct Record { std::uint32_t kind, a; std::uint64_t b; std::vector<std::uint8_t> payload; };
    std::vector<Record> records;
    std::string error;
    static PM4Capture load(const std::string& path) {
        PM4Capture capture;
        std::FILE* file = std::fopen(path.c_str(), "rb");
        if (!file) { capture.error = "cannot open " + path; return capture; }
        char magic[8] = {};
        if (std::fread(magic, 1, 8, file) != 8 || std::memcmp(magic, "MXCAP1\0\0", 8) != 0) capture.error = "not a MaxPS4 capture";
        for (PM4CaptureRecord head{}; capture.error.empty() && std::fread(&head, sizeof head, 1, file) == 1;) {
            Record record{head.kind, head.a, head.b, {}};
            if (head.kind == 1 || head.kind == 2 || head.kind == 3 || head.kind == 5) {
                record.payload.resize(head.a);
                if (head.a && std::fread(record.payload.data(), 1, head.a, file) != head.a) { capture.error = "truncated record"; break; }
            } else if (head.kind != 4 && head.kind != 6) { capture.error = "unknown record " + std::to_string(head.kind); break; }
            capture.records.push_back(std::move(record));
        }
        std::fclose(file);
        return capture;
    }
};

} // namespace maxps4::gpu
