#pragma once
// The guest memory the emulated GPU wrote at retirement (EOP, EOS, RELEASE_MEM,
// WRITE_DATA, COPY_DATA labels) and VideoOut's prepareFlip labels: the last
// 128 addresses, their last value and when. A game polling a label shows in
// the stop report whether the GPU ever wrote it, with what and how long ago,
// and whether the CPU changed it since (a label re-armed and never retired).
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace maxps4 {

class PS4GpuLabels {
public:
    enum Source : uint8_t { eop = 1, eos, release_mem, write_data, copy_data, flip };
    static const char* name(uint8_t source) {
        static constexpr const char* names[] = {"?", "EOP", "EOS", "RELEASE_MEM", "WRITE_DATA", "COPY_DATA", "label de flip"};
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
        char head[96];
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
    void clear() { std::lock_guard<std::mutex> lock(lock_); entries_ = {}; writes_ = 0; }
    static uint64_t now() {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
private:
    std::mutex lock_;
    std::array<Entry, 128> entries_{};
    uint64_t writes_ = 0;
};

// One per process: the GPU queue and VideoOut record, the stop report reads.
inline PS4GpuLabels& gpu_labels() { static PS4GpuLabels labels; return labels; }

}
