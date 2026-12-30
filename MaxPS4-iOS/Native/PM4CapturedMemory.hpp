#pragma once
// Guest memory as a capture (PM4Capture.hpp) recorded it, for the tools that
// replay one away from the iPhone (Tools/pm4-replay, Tools/pm4-metal-replay).
#include "PM4Capture.hpp"
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/mman.h>

namespace maxps4::gpu {

// Guest memory as the capture recorded it, in 4 KiB pages; writes land in it.
// After place(), the pages live in host spans laid out as in the guest, which
// view() hands out like the game's memory (MaxPS4GameMemoryView): a replay
// then reads large ranges in place, as the game does, instead of copying them.
struct PM4CapturedMemory {
    static constexpr std::uint64_t page = PM4CaptureWriter::page;
    // Each recorded or written page's bytes: in a span after place(), else its own.
    std::unordered_map<std::uint64_t, std::uint8_t*> pages;
    std::unordered_map<std::uint64_t, std::vector<bool>> partial; // pages recorded in 256-byte pieces: which are known
    std::atomic<std::uint64_t> misses{0}; // read from the renderer's prescan threads too

    PM4CapturedMemory() = default;
    PM4CapturedMemory(const PM4CapturedMemory&) = delete;
    PM4CapturedMemory& operator=(const PM4CapturedMemory&) = delete;
    ~PM4CapturedMemory() {
        for (const auto& [base, span] : spans_) munmap(span.host, span.size);
    }

    bool known(std::uint64_t at) const {
        const auto p = partial.find(at & ~(page - 1));
        return p == partial.end() || p->second[(at & (page - 1)) / 256];
    }
    void put(std::uint64_t address, const std::uint8_t* bytes, std::size_t size) {
        std::memcpy(pageAt(address & ~(page - 1)) + (address & (page - 1)), bytes, size);
        if (size < page) {
            auto& pieces = partial[address & ~(page - 1)];
            if (pieces.empty()) pieces.assign(page / 256, false);
            for (std::size_t k = 0; k < size; k += 256) pieces[((address & (page - 1)) + k) / 256] = true;
        }
    }
    bool read(std::uint64_t address, void* out, std::size_t size) {
        auto* to = static_cast<std::uint8_t*>(out);
        for (std::size_t done = 0; done < size;) {
            const std::uint64_t at = address + done, chunk = std::min<std::uint64_t>(size - done, page - (at & (page - 1)));
            const auto found = pages.find(at & ~(page - 1));
            if (found == pages.end() || !known(at)) { ++misses; return false; }
            std::memcpy(to + done, found->second + (at & (page - 1)), chunk);
            done += chunk;
        }
        return true;
    }
    bool write(std::uint64_t address, const void* in, std::size_t size) {
        const auto* from = static_cast<const std::uint8_t*>(in);
        for (std::size_t done = 0; done < size;) {
            const std::uint64_t at = address + done, chunk = std::min<std::uint64_t>(size - done, page - (at & (page - 1)));
            std::memcpy(pageAt(at & ~(page - 1)) + (at & (page - 1)), from + done, chunk);
            done += chunk;
        }
        return true;
    }
    // Every page forgotten (read as absent again) and zeroed, the spans kept:
    // Metal buffers made over them by an earlier replay stay valid.
    void clear() {
        for (auto& [base, bytes] : pages) std::memset(bytes, 0, page);
        pages.clear(); partial.clear(); owned_.clear();
    }
    // Lays the recorded pages out in host spans as in the guest: each span
    // reaches `pad` beyond its first and last recorded pages, and pages whose
    // pads meet share one; the rest is zero (untouched host pages, not
    // committed). The game's mappings hold whole atlases and vertex pools
    // of which a capture recorded only the pages read: their ranges must fit
    // in a span to be read in place. Span bases are 64 KiB aligned, so that
    // guest and host agree modulo the host's page size, as hostView needs.
    void place(std::uint64_t pad = 256ull << 20) {
        const std::uint64_t gap = 2 * pad;
        if (!spans_.empty()) return;
        std::vector<std::uint64_t> at;
        at.reserve(pages.size());
        for (const auto& [base, bytes] : pages) at.push_back(base);
        std::sort(at.begin(), at.end());
        constexpr std::uint64_t align = 64ull << 10;
        for (std::size_t first = 0; first < at.size();) {
            std::size_t last = first;
            while (last + 1 < at.size() && at[last + 1] - (at[last] + page) < gap) ++last;
            const std::uint64_t low = (at[first] > pad ? at[first] - pad : 0) & ~(align - 1);
            const std::uint64_t high = (at[last] + page + pad + align - 1) & ~(align - 1);
            void* host = mmap(nullptr, high - low, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (host != MAP_FAILED) {
                spans_[low] = {static_cast<std::uint8_t*>(host), high - low};
                for (std::size_t k = first; k <= last; ++k) {
                    std::uint8_t* to = static_cast<std::uint8_t*>(host) + (at[k] - low);
                    std::memcpy(to, pages[at[k]], page);
                    pages[at[k]] = to;
                }
            }
            first = last + 1;
        }
        // Pages that found no span keep their own storage.
        for (auto it = owned_.begin(); it != owned_.end();) {
            if (pages[it->first] != it->second.get()) it = owned_.erase(it); else ++it;
        }
    }
    // The host bytes of guest [address, address + size) when one span holds
    // them all (null otherwise, or before place()). Pages never recorded read
    // as zero there, as unwritten memory of the game would.
    const void* view(std::uint64_t address, std::size_t size) const {
        if (!size) return nullptr;
        auto it = spans_.upper_bound(address);
        if (it == spans_.begin()) return nullptr;
        --it;
        const std::uint64_t offset = address - it->first;
        if (offset >= it->second.size || size > it->second.size - offset) return nullptr;
        return it->second.host + offset;
    }

private:
    struct Span { std::uint8_t* host; std::uint64_t size; };
    std::map<std::uint64_t, Span> spans_;
    std::unordered_map<std::uint64_t, std::unique_ptr<std::uint8_t[]>> owned_;
    // The page's storage, zeroed when new: in its span if one holds it.
    std::uint8_t* pageAt(std::uint64_t base) {
        const auto found = pages.find(base);
        if (found != pages.end()) return found->second;
        std::uint8_t* bytes = nullptr;
        if (const void* host = view(base, page)) bytes = static_cast<std::uint8_t*>(const_cast<void*>(host));
        else {
            auto& own = owned_[base];
            own.reset(new std::uint8_t[page]());
            bytes = own.get();
        }
        std::memset(bytes, 0, page);
        return pages[base] = bytes;
    }
};

} // namespace maxps4::gpu
