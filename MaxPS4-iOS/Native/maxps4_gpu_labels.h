#pragma once
// The guest memory the emulated GPU wrote at retirement (EOP, EOS, RELEASE_MEM,
// WRITE_DATA, COPY_DATA labels) and VideoOut's prepareFlip labels: the last
// 128 addresses, their last value and when. A game polling a label shows in
// the stop report whether the GPU ever wrote it, with what and how long ago,
// and whether the CPU changed it since (a label re-armed and never retired).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace maxps4 {

class PS4GpuLabels {
public:
    enum Source : uint8_t { eop = 1, eos, release_mem, write_data, copy_data, flip, mem_semaphore };
    static const char* name(uint8_t source) {
        static constexpr const char* names[] = {"?", "EOP", "EOS", "RELEASE_MEM", "WRITE_DATA", "COPY_DATA", "label de flip", "MEM_SEMAPHORE"};
        return source < sizeof names / sizeof names[0] ? names[source] : "?";
    }
    struct Entry { uint64_t address = 0, value = 0, at_us = 0, count = 0; uint8_t bytes = 0, source = 0; };
    void record(uint64_t address, uint64_t value, uint8_t bytes, Source source) {
        std::lock_guard<std::mutex> lock(lock_);
        Entry* slot = nullptr;
        for (auto& e : entries_) if (e.count && e.address == address) { slot = &e; break; }
        if (!slot) { // the oldest (or an empty) slot
            slot = &entries_[0];
            for (auto& e : entries_) if (!e.count || e.at_us < slot->at_us) { slot = &e; if (!e.count) break; }
            *slot = {}; slot->address = address;
        }
        slot->value = value; slot->bytes = bytes; slot->source = source; slot->at_us = now(); ++slot->count;
        ++writes_;
    }
    // The entry whose bytes overlap [address, address + bytes), most recent first.
    bool find(uint64_t address, uint8_t bytes, Entry& out) {
        std::lock_guard<std::mutex> lock(lock_);
        bool found = false;
        for (const auto& e : entries_)
            if (e.count && e.address < address + bytes && address < e.address + e.bytes && (!found || e.at_us > out.at_us)) { out = e; found = true; }
        return found;
    }
    // Most recent first, at most `most`.
    template <class Read>
    std::string describe_recent(size_t most, uint64_t now_us, const Read& read) {
        std::array<Entry, 128> copy; uint64_t writes;
        { std::lock_guard<std::mutex> lock(lock_); copy = entries_; writes = writes_; }
        std::sort(copy.begin(), copy.end(), [](const Entry& a, const Entry& b) { return a.at_us > b.at_us; });
        std::string out;
        for (size_t k = 0; k < copy.size() && k < most && copy[k].count; ++k)
            out += "  - " + line(copy[k], now_us, read) + "\n";
        if (out.empty()) return out;
        char head[160];
        const uint64_t missed = semaphore_waits_missed_.load();
        if (missed)
            std::snprintf(head, sizeof head, "Labels écrits par le GPU (%llu écritures, %llu attentes de sémaphore à 0 passées, les plus récents) :\n",
                          (unsigned long long)writes, (unsigned long long)missed);
        else
            std::snprintf(head, sizeof head, "Labels écrits par le GPU (%llu écritures, les plus récents) :\n", (unsigned long long)writes);
        return head + out;
    }
    // "0x… : 0x0 (EOP, 8 o) il y a 2.1 s, 412 fois · valeur actuelle 0x1, changée depuis"
    template <class Read>
    static std::string line(const Entry& e, uint64_t now_us, const Read& read) {
        uint8_t wire[8] = {};
        uint64_t current = 0;
        const bool readable = read(e.address, wire, e.bytes);
        for (size_t k = 0; k < e.bytes; ++k) current |= uint64_t(wire[k]) << (8 * k);
        char text[224];
        const double ago = double(now_us - std::min(now_us, e.at_us)) / 1e6;
        if (!readable)
            std::snprintf(text, sizeof text, "0x%llx : 0x%llx (%s, %u o) il y a %.1f s, %llu fois · illisible",
                          (unsigned long long)e.address, (unsigned long long)e.value, name(e.source), unsigned(e.bytes), ago, (unsigned long long)e.count);
        else
            std::snprintf(text, sizeof text, "0x%llx : 0x%llx (%s, %u o) il y a %.1f s, %llu fois · valeur actuelle 0x%llx%s",
                          (unsigned long long)e.address, (unsigned long long)e.value, name(e.source), unsigned(e.bytes), ago,
                          (unsigned long long)e.count, (unsigned long long)current, current != e.value ? ", changée depuis" : "");
        return text;
    }
    // Addresses the submitted packets name (labels to write, to wait on, to
    // copy to or from): a label the GPU never wrote shows which packet meant
    // to (an unhandled one, or a wait), keyed by address and opcode.
    struct Reference { uint64_t address = 0, at_us = 0, count = 0; uint8_t opcode = 0; };
    void reference(uint64_t address, uint8_t opcode) {
        std::lock_guard<std::mutex> lock(lock_);
        Reference* slot = nullptr;
        for (auto& r : references_) if (r.count && r.address == address && r.opcode == opcode) { slot = &r; break; }
        if (!slot) {
            slot = &references_[0];
            for (auto& r : references_) if (!r.count || r.at_us < slot->at_us) { slot = &r; if (!r.count) break; }
            *slot = {}; slot->address = address; slot->opcode = opcode;
        }
        slot->at_us = now(); ++slot->count;
    }
    // "WAIT_REG_MEM (0x3c) il y a 0.2 s, 30 fois · ATOMIC_MEM (0x1e) …" for
    // the references inside [address, address + bytes), or nothing.
    std::string describe_references(uint64_t address, uint8_t bytes, uint64_t now_us) {
        std::lock_guard<std::mutex> lock(lock_);
        std::string out;
        for (const auto& r : references_) {
            if (!r.count || r.address < address || r.address >= address + bytes) continue;
            char item[128];
            std::snprintf(item, sizeof item, "%s%s (0x%02x) il y a %.1f s, %llu fois", out.empty() ? "" : " · ",
                          packet_name(r.opcode), unsigned(r.opcode), double(now_us - std::min(now_us, r.at_us)) / 1e6,
                          (unsigned long long)r.count);
            out += item;
        }
        return out;
    }
    static const char* packet_name(uint8_t opcode) {
        switch (opcode) {
        case 0x1e: return "ATOMIC_MEM";
        case 0x37: return "WRITE_DATA";
        case 0x39: return "MEM_SEMAPHORE";
        case 0x3c: return "WAIT_REG_MEM";
        case 0x40: return "COPY_DATA";
        case 0x47: return "EVENT_WRITE_EOP";
        case 0x48: return "EVENT_WRITE_EOS";
        case 0x49: return "RELEASE_MEM";
        case 0x50: return "DMA_DATA";
        default: return "paquet inconnu";
        }
    }
    // A MEM_SEMAPHORE wait found its counter at 0: the GPU would have waited
    // for the CPU to signal it; work here retires at submission, so it goes on.
    void semaphore_wait_missed() { ++semaphore_waits_missed_; }
    uint64_t semaphore_waits_missed() const { return semaphore_waits_missed_.load(); }
    void clear() { std::lock_guard<std::mutex> lock(lock_); entries_ = {}; references_ = {}; writes_ = 0; semaphore_waits_missed_ = 0; }
    static uint64_t now() {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
private:
    std::mutex lock_;
    std::array<Entry, 128> entries_{};
    std::array<Reference, 256> references_{};
    uint64_t writes_ = 0;
    std::atomic<uint64_t> semaphore_waits_missed_{0};
};

// One per process: the GPU queue and VideoOut record, the stop report reads.
inline PS4GpuLabels& gpu_labels() { static PS4GpuLabels labels; return labels; }

}
