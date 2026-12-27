#pragma once
// Guest memory as a capture (PM4Capture.hpp) recorded it, for the tools that
// replay one away from the iPhone (Tools/pm4-replay, Tools/pm4-metal-replay).
#include "PM4Capture.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace maxps4::gpu {

// Guest memory as the capture recorded it, in 4 KiB pages; writes land in it.
struct PM4CapturedMemory {
    static constexpr std::uint64_t page = PM4CaptureWriter::page;
    std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> pages;
    std::unordered_map<std::uint64_t, std::vector<bool>> partial; // pages recorded in 256-byte pieces: which are known
    std::uint64_t misses = 0;
    bool known(std::uint64_t at) const {
        const auto p = partial.find(at & ~(page - 1));
        return p == partial.end() || p->second[(at & (page - 1)) / 256];
    }
    void put(std::uint64_t address, const std::uint8_t* bytes, std::size_t size) {
        auto& data = pages[address & ~(page - 1)];
        if (data.empty()) data.assign(page, 0);
        std::memcpy(data.data() + (address & (page - 1)), bytes, size);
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
            std::memcpy(to + done, found->second.data() + (at & (page - 1)), chunk);
            done += chunk;
        }
        return true;
    }
    bool write(std::uint64_t address, const void* in, std::size_t size) {
        const auto* from = static_cast<const std::uint8_t*>(in);
        for (std::size_t done = 0; done < size;) {
            const std::uint64_t at = address + done, chunk = std::min<std::uint64_t>(size - done, page - (at & (page - 1)));
            auto& data = pages[at & ~(page - 1)];
            if (data.empty()) data.assign(page, 0);
            std::memcpy(data.data() + (at & (page - 1)), from + done, chunk);
            done += chunk;
        }
        return true;
    }
};

} // namespace maxps4::gpu
