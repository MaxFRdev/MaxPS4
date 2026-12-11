#include "maxps4_ps4_virtual_memory.h"
#include <algorithm>
#include <iterator>
#include <cerrno>
#include <new>
#include <sys/mman.h>
#include <cstdio>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace maxps4 {
using namespace ps4;
namespace {
// PROT_NONE host pages at exactly [address, address + size), never replacing
// a mapping: Darwin's mmap may ignore an address hint even for a free span,
// so iOS asks vm_allocate for that fixed span (it fails if anything is
// there). `status` is the host's answer (0: granted).
#if defined(__APPLE__)
// With extended virtual addressing, iOS covers [0x1000000000, 0x7000000000)
// with one empty guard reservation (user tag VM_MEMORY_GUARD, no access,
// no maximum access), where PS4 games place fixed mappings (Call of Duty:
// Modern Warfare Remastered at 0x2001000000). Whether [address, address +
// size) lies inside such a guard.
bool in_guard(uint64_t address, uint64_t size) {
    vm_address_t region = vm_address_t(address);
    vm_size_t region_size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info {};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (::vm_region_recurse_64(::mach_task_self(), &region, &region_size, &depth,
                               reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS)
        return false;
    return region <= address && region + region_size >= address + size && info.user_tag == VM_MEMORY_GUARD &&
           info.protection == VM_PROT_NONE && info.max_protection == VM_PROT_NONE && !info.is_submap;
}
#endif
bool reserve_exact(uint64_t address, uint64_t size, int& status) {
#if defined(__APPLE__)
    vm_address_t at = vm_address_t(address);
    kern_return_t kr = ::vm_allocate(::mach_task_self(), &at, vm_size_t(size), VM_FLAGS_FIXED);
    if (kr == KERN_NO_SPACE && in_guard(address, size)) {
        // Inside iOS's empty guard, which is permanent (vm_deallocate only
        // splits it): overwrite that span instead, with vm_allocate, then
        // mmap. Their answers, for the report: 2000 + vm_allocate's,
        // 3000 + mmap's errno.
        at = vm_address_t(address);
        const kern_return_t overwrite = ::vm_allocate(::mach_task_self(), &at, vm_size_t(size),
                                                      VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
        if (overwrite == KERN_SUCCESS && at == vm_address_t(address)) kr = KERN_SUCCESS;
        else {
            void* want = reinterpret_cast<void*>(address);
            void* got = ::mmap(want, size_t(size), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (got == want) { kr = KERN_SUCCESS; at = vm_address_t(address); }
            else kr = kern_return_t(got == MAP_FAILED ? 3000 + errno : 2000 + int(overwrite));
        }
    }
    status = int(kr);
    if (kr != KERN_SUCCESS) return false;
    if (at != vm_address_t(address) || ::mprotect(reinterpret_cast<void*>(address), size_t(size), PROT_NONE) != 0) {
        ::vm_deallocate(::mach_task_self(), at, vm_size_t(size));
        status = -1;
        return false;
    }
    return true;
#else
    const auto want = reinterpret_cast<void*>(address);
    void* got = ::mmap(want, size_t(size), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (got == want) { status = 0; return true; }
    status = got == MAP_FAILED ? errno : -1;
    if (got != MAP_FAILED) ::munmap(got, size_t(size));
    return false;
#endif
}
// PROT_NONE until a fixed mapping commits pages in it; never released.
struct AppArea {
    uint64_t base = 0, size = 0;
    int status = 0;
    AppArea() {
        if (reserve_exact(PS4VirtualMemory::app_area_base, PS4VirtualMemory::app_area_size, status)) {
            base = PS4VirtualMemory::app_area_base; size = PS4VirtualMemory::app_area_size;
        }
    }
};
const AppArea app_area_reservation;
bool in_app_area(uint64_t address, uint64_t size) {
    const auto& a = app_area_reservation;
    return a.size && address >= a.base && size <= a.size && address - a.base <= a.size - size;
}
}
void PS4VirtualMemory::app_area(uint64_t& base, uint64_t& size, int& status) {
    base = app_area_reservation.base; size = app_area_reservation.size; status = app_area_reservation.status;
}
std::string PS4VirtualMemory::host_map(uint64_t from, uint64_t to) {
#if defined(__APPLE__)
    std::string out;
    char line[160];
    task_vm_info_data_t info {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS &&
        count >= TASK_VM_INFO_REV2_COUNT) {
        std::snprintf(line, sizeof line, "espace d'adresses iOS 0x%llx - 0x%llx",
                      (unsigned long long)info.min_address, (unsigned long long)info.max_address);
        out += line;
    }
    vm_address_t address = vm_address_t(from);
    unsigned shown = 0;
    while (address < to && shown < 8) {
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t region {};
        mach_msg_type_number_t region_count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (::vm_region_recurse_64(::mach_task_self(), &address, &size, &depth,
                                   reinterpret_cast<vm_region_recurse_info_t>(&region), &region_count) != KERN_SUCCESS)
            break;
        if (address >= to) break;
        std::snprintf(line, sizeof line, "%s0x%llx +0x%llx prot %d/%d tag %u", out.empty() ? "" : " · ",
                      (unsigned long long)address, (unsigned long long)size, region.protection, region.max_protection,
                      region.user_tag);
        out += line;
        ++shown;
        address += size;
    }
    if (!shown) {
        std::snprintf(line, sizeof line, "%saucune mapping entre 0x%llx et 0x%llx", out.empty() ? "" : " · ",
                      (unsigned long long)from, (unsigned long long)to);
        out += line;
    }
    return out;
#else
    (void)from; (void)to;
    return {};
#endif
}
Error PS4VirtualMemory::permissions(uint32_t protection, uint8_t& out) {
    // PS4 PROT_READ=1, WRITE=2, EXEC=4, unlike ELF p_flags.
    if (protection & ~7U) return notsup;
    if ((protection & 6U) == 6U) return access; // Enforce guest W^X.
    out = uint8_t(((protection & 1U) << 2) | (protection & 2U) | ((protection & 4U) >> 2));
    return ok;
}
// regions_ is sorted by address and its regions never overlap.
size_t PS4VirtualMemory::first_ending_after(uint64_t address) const {
    auto it = std::upper_bound(regions_.begin(), regions_.end(), address,
        [](uint64_t value, const Region& region) { return value < region.address; });
    if (it != regions_.begin()) {
        const auto& previous = *std::prev(it);
        if (address - previous.address < previous.size) --it;
    }
    return size_t(it - regions_.begin());
}
size_t PS4VirtualMemory::holding(uint64_t address) const {
    const size_t i = first_ending_after(address);
    return i < regions_.size() && address >= regions_[i].address ? i : SIZE_MAX;
}
void PS4VirtualMemory::insert(Region region) {
    changed();
    region.uniform = uniform_of(region.pages);
    const auto at = std::lower_bound(regions_.begin(), regions_.end(), region.address,
        [](const Region& r, uint64_t value) { return r.address < value; });
    regions_.insert(at, std::move(region));
}
bool PS4VirtualMemory::query(uint64_t address, bool next, uint64_t& start, uint64_t& end, uint32_t& protection,
    uint64_t* direct) const {
    std::lock_guard<std::recursive_mutex> held(lock_);
    // The page holding `address` or, with `next`, the first mapped one after it.
    const Region* best = nullptr;
    size_t first = 0;
    for (size_t r = first_ending_after(address); r < regions_.size() && !best; ++r) {
        const Region& region = regions_[r];
        const size_t from = address > region.address ? size_t((address - region.address) / page_size) : 0;
        if (!next && (address < region.address || regions_[r].pages[from] == 0xff)) return false;
        for (size_t i = from; i < region.pages.size(); ++i)
            if (region.pages[i] != 0xff) { best = &region; first = i; break; }
        if (!next) break;
    }
    if (!best) return false;
    const uint8_t p = best->pages[first];
    size_t last = first;
    while (last + 1 < best->pages.size() && best->pages[last + 1] == p) ++last;
    size_t begin = first;
    while (begin > 0 && best->pages[begin - 1] == p) --begin;
    start = best->address + begin * page_size;
    end = best->address + (last + 1) * page_size;
    protection = ((p & 4U) ? 1U : 0U) | (p & 2U) | ((p & 1U) ? 4U : 0U);
    if (direct) *direct = best->direct == not_direct ? not_direct : best->direct + begin * page_size;
    return true;
}
void PS4VirtualMemory::set_direct(uint64_t address, uint64_t offset) {
    std::lock_guard<std::recursive_mutex> held(lock_);
    const size_t r = holding(address);
    if (r != SIZE_MAX && regions_[r].address == address) regions_[r].direct = offset;
}
bool PS4VirtualMemory::rounded(uint64_t length, uint64_t& out) {
    if (!length || length > UINT64_MAX - (page_size - 1)) return false;
    out = (length + page_size - 1) / page_size * page_size;
    return true;
}
bool PS4VirtualMemory::hosted(const Region& region) const {
    uint64_t window = 0, bytes = 0;
    if (region.bytes.empty() && (region.outside || in_app_area(region.address, region.size))) return true;
    return region.bytes.empty() && image_.heap(window, bytes) &&
           region.address >= window && region.size <= bytes &&
           region.address - window <= bytes - region.size;
}
bool PS4VirtualMemory::host_protect(uint64_t address, uint64_t length, uint8_t permission) {
    // Executable pages stay host data (read-only): FEX does not run them yet.
    // 0xff (unmapped) and 0 become PROT_NONE; an unmapped page is also zeroed
    // by replacing it inside the window, which the image owns.
    auto* pointer = reinterpret_cast<void*>(address);
    if (permission == 0xff)
        return ::mmap(pointer, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == pointer;
    const int protection = ((permission & 5U) ? PROT_READ : 0) |
                           ((permission & 2U) ? PROT_READ | PROT_WRITE : 0);
    return ::mprotect(pointer, length, protection) == 0;
}
Error PS4VirtualMemory::map(uint64_t hint, uint64_t length, uint32_t protection,
    uint32_t flags, int32_t descriptor, int64_t offset, uint64_t& result) {
    std::lock_guard<std::recursive_mutex> held(lock_);
    // Anonymous PRIVATE only, never file mappings. General images (host
    // pages) also take an address hint and MAP_FIXED (0x10); bounded images
    // take neither: never pretend to implement them.
    uint64_t window = 0, window_bytes = 0;
    const bool host = image_.heap(window, window_bytes);
    if ((hint && !host) || (flags != 0x1002U && !(host && flags == 0x1012U))) return notsup;
    if (descriptor != -1 || offset != 0) return inval;
    return place(hint, length, page_size, protection, flags == 0x1012U, result);
}
void PS4VirtualMemory::release(uint64_t address, uint64_t size) {
    // Every mapped page of [address, address + size), whatever its region;
    // whole runs of mapped pages at once.
    const uint64_t end = address + size;
    for (size_t r = first_ending_after(address); r < regions_.size() && regions_[r].address < end;) {
        const Region& region = regions_[r];
        const uint64_t from = std::max(address, region.address);
        const uint64_t to = std::min(end, region.address + region.size);
        size_t page = size_t((from - region.address) / page_size);
        const size_t stop = size_t((to - region.address + page_size - 1) / page_size);
        while (page < stop && region.pages[page] == 0xff) ++page;
        if (page == stop) { ++r; continue; }
        size_t run = page;
        while (run < stop && region.pages[run] != 0xff) ++run;
        const uint64_t at = region.address + page * page_size;
        (void)unmap(at, (run - page) * page_size); // Re-sorts: look again from here.
        r = first_ending_after(at);
    }
}
Error PS4VirtualMemory::place(uint64_t hint, uint64_t length, uint64_t alignment, uint32_t protection,
    bool fixed, uint64_t& result) {
    std::lock_guard<std::recursive_mutex> held(lock_);
    // Refusals are recorded too (result 0, the PS4 error): a game that runs
    // out of memory usually only says so in its own way (Mortal Kombat's
    // video decoder: VPX_CODEC_MEM_ERROR).
    Error e = place_unrecorded(hint, length, alignment, protection, fixed, result);
    if (e == nomem && !fixed) {
        // The window has no free span large enough (Mortal Kombat Trilogy
        // maps 2 GiB of direct memory at once into a 3 GiB window under
        // LiveContainer): a span the host chooses outside it, as for a fixed
        // address it grants. Recorded as a move (status -2) so the session
        // report shows where it went.
        uint64_t outside = 0;
        if (place_outside(length, alignment, protection, outside) == ok) {
            record_move(hint, length, outside, -2);
            result = outside;
            return ok;
        }
    }
    if (e) {
        record_move(hint, length, 0, int(e));
        if (e == nomem) {
            // Where the space went: the largest free span in the window, and
            // the largest the host still grants (halving down to 16 MiB).
            uint64_t host = 0;
            for (uint64_t probe = std::min<uint64_t>(length, uint64_t{4} << 30) & ~(page_size - 1);
                 probe >= (uint64_t{16} << 20) && !host; probe /= 2)
                if (void* got = ::mmap(nullptr, size_t(probe), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); got != MAP_FAILED) {
                    ::munmap(got, size_t(probe)); host = probe;
                }
            std::lock_guard guard(moved_lock_);
            Moved& last = moved_[(moved_total_ - 1) % moved_limit];
            last.window_free = largest_window_gap(); last.host_free = host;
        }
    }
    return e;
}
uint64_t PS4VirtualMemory::largest_window_gap() const {
    uint64_t window = 0, window_bytes = 0;
    if (!image_.heap(window, window_bytes)) return 0;
    uint64_t largest = 0, cursor = window;
    for (const Region& region : regions_) {
        if (region.outside || region.address + region.size <= window || region.address >= window + window_bytes) continue;
        if (region.address > cursor) largest = std::max(largest, region.address - cursor);
        cursor = std::max(cursor, region.address + region.size);
    }
    if (window + window_bytes > cursor) largest = std::max(largest, window + window_bytes - cursor);
    return largest;
}
Error PS4VirtualMemory::place_outside(uint64_t length, uint64_t alignment, uint32_t protection, uint64_t& result) {
    uint64_t window = 0, window_bytes = 0;
    if (!image_.heap(window, window_bytes)) return nomem; // Bounded images: logical buffers only.
    uint8_t permission;
    if (permissions(protection, permission)) return nomem;
    uint64_t size;
    if (!rounded(length, size)) return nomem;
    if (!alignment) alignment = page_size;
    if (alignment < page_size || (alignment & (alignment - 1)) || alignment > (uint64_t{1} << 32)) return nomem;
    if (size > host_budget - std::min<uint64_t>(used_, host_budget) || regions_.size() >= region_limit) return nomem;
    // Over-reserve, then return the unaligned head and tail to the host.
    const uint64_t extra = alignment > page_size ? alignment : 0;
    if (size > UINT64_MAX - extra) return nomem;
    void* got = ::mmap(nullptr, size_t(size + extra), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (got == MAP_FAILED) return nomem;
    const uint64_t raw = reinterpret_cast<uintptr_t>(got);
    const uint64_t at = (raw + alignment - 1) & ~(alignment - 1);
    if (at > raw) ::munmap(got, size_t(at - raw));
    if (raw + size + extra > at + size) ::munmap(reinterpret_cast<void*>(at + size), size_t(raw + size + extra - at - size));
    // Guest code uses the address as is: it must be an x86-64 user address.
    if (at + size > (uint64_t{1} << 47) || !host_protect(at, size, permission)) {
        ::munmap(reinterpret_cast<void*>(at), size_t(size));
        return nomem;
    }
    try {
        insert({at, size, reinterpret_cast<uint8_t*>(at), {},
                std::vector<uint8_t>(size_t(size / page_size), permission), true});
    } catch (const std::bad_alloc&) { ::munmap(reinterpret_cast<void*>(at), size_t(size)); return nomem; }
    used_ += size_t(size); result = at;
    return ok;
}
Error PS4VirtualMemory::place_unrecorded(uint64_t hint, uint64_t length, uint64_t alignment, uint32_t protection,
    bool fixed, uint64_t& result) {
    uint8_t permission;
    Error e = permissions(protection, permission);
    if (e) return e;
    uint64_t size;
    if (!rounded(length, size)) return inval;
    if (!alignment) alignment = page_size;
    if (alignment < page_size || (alignment & (alignment - 1)) || alignment > (uint64_t{1} << 32)) return inval;
    // General images: a span of the image's mmap window (host = guest). Else
    // an available logical span, also excluding ELF segments. No MAP_FIXED
    // host operation can clobber the app: the window belongs to the image.
    uint64_t window = 0, window_bytes = 0;
    const bool host = image_.heap(window, window_bytes);
    const uint64_t limit = host ? host_budget : budget;
    if (size > limit - std::min<uint64_t>(used_, limit) || regions_.size() >= region_limit) return nomem;
    // Guest and host addresses coincide: a fixed PS4 address outside the
    // window is honoured when the host grants exactly that span (Unreal
    // Engine pools at 0x1000000000), never by replacing a host mapping. Else
    // the span goes elsewhere in the window and the caller reads it back
    // (Crash Bandicoot 4's libc maps its heap this way).
    uint64_t moved_hint = 0;
    int moved_status = 0;
    if (fixed && host && (hint < window || size > window_bytes || hint - window > window_bytes - size)) {
        if (hint % page_size == 0 && hint <= UINT64_MAX - size && in_app_area(hint, size)) {
            // Inside the reserved application area: ours, so its pages are
            // committed in place (and go back to PROT_NONE when released).
            release(hint, size);
            if (!host_protect(hint, size, permission)) return nomem;
            try {
                insert({hint, size, reinterpret_cast<uint8_t*>(hint), {},
                        std::vector<uint8_t>(size_t(size / page_size), permission)});
            } catch (const std::bad_alloc&) { host_protect(hint, size, 0xff); return nomem; }
            used_ += size_t(size); result = hint;
            return ok;
        }
        if (hint % page_size == 0 && hint <= UINT64_MAX - size) {
            release(hint, size); // What we mapped there before, as MAP_FIXED replaces it.
            int& status = moved_status;
            if (reserve_exact(hint, size, status)) {
                auto* granted = reinterpret_cast<void*>(hint);
                if (!host_protect(hint, size, permission)) { ::munmap(granted, size_t(size)); return nomem; }
                try {
                    insert({hint, size, reinterpret_cast<uint8_t*>(hint), {},
                            std::vector<uint8_t>(size_t(size / page_size), permission), true});
                } catch (const std::bad_alloc&) { ::munmap(granted, size_t(size)); return nomem; }
                used_ += size_t(size); result = hint;
                return ok;
            }
        }
        if (size > window_bytes) return nomem;
        moved_hint = hint;
        fixed = false;
        hint = 0;
    }
    if (fixed) {
        // MAP_FIXED replaces whatever the span held, as on the PS4.
        if (!host || hint % page_size || hint < window || size > window_bytes || hint - window > window_bytes - size)
            return inval;
        release(hint, size);
        if (size > limit - std::min<uint64_t>(used_, limit)) return nomem;
    }
    auto align = [&](uint64_t value) {
        return value > UINT64_MAX - (alignment - 1) ? UINT64_MAX : (value + alignment - 1) & ~(alignment - 1);
    };
    auto page_end = [](uint64_t end) {
        return end > UINT64_MAX - (page_size - 1) ? UINT64_MAX : (end + page_size - 1) / page_size * page_size;
    };
    // A game's own fixed area (set_placement_end) is not ours to fill.
    if (host && !fixed && placement_end_ > window && placement_end_ < window + window_bytes)
        window_bytes = placement_end_ - window;
    uint64_t start = host ? window : base;
    if (host && hint > window && hint < window + window_bytes) start = hint; // A search start, not a demand.
    uint64_t candidate = fixed ? hint : align(start);
    bool wrapped = start == (host ? window : base);
    for (;;) {
        if (candidate > UINT64_MAX - size) return nomem;
        if (host && candidate + size > window + window_bytes) {
            if (wrapped) return nomem;
            wrapped = true;
            candidate = align(window);
            continue;
        }
        // The first region ending after the candidate is the only one that
        // can start inside it (regions are sorted and disjoint).
        uint64_t next = candidate;
        const size_t r = first_ending_after(candidate);
        if (r < regions_.size() && regions_[r].address < candidate + size)
            next = page_end(regions_[r].address + regions_[r].size);
        if (!host)
            for (const auto& segment : image_.segments()) {
                if (segment.memory_size > UINT64_MAX - segment.address) { next = UINT64_MAX; break; }
                if (candidate < segment.address + segment.memory_size && segment.address < candidate + size)
                    next = std::max(next, page_end(segment.address + segment.memory_size));
            }
        if (next == candidate) break;
        if (fixed) return nomem; // Still in use after release: not ours to replace.
        candidate = align(next);
    }
    try {
        Region pending{candidate, size, nullptr, {}, std::vector<uint8_t>(size_t(size / page_size), permission)};
        if (host) {
            regions_.reserve(regions_.size() + 1);
            if (!host_protect(candidate, size, permission)) return nomem;
            pending.data = reinterpret_cast<uint8_t*>(candidate);
        } else {
            pending.bytes.assign(size_t(size), 0);
            pending.data = pending.bytes.data();
        }
        insert(std::move(pending));
    } catch (const std::bad_alloc&) { return nomem; }
    used_ += size_t(size); result = candidate;
    if (moved_hint) record_move(moved_hint, size, candidate, moved_status);
    return ok;
}
void PS4VirtualMemory::record_move(uint64_t hint, uint64_t size, uint64_t result, int status) {
    std::lock_guard guard(moved_lock_);
    moved_[moved_total_++ % moved_limit] = {hint, size, result, status, 0, 0};
}
size_t PS4VirtualMemory::moved(std::array<Moved, moved_limit>& out, size_t& count) const {
    std::lock_guard guard(moved_lock_);
    count = std::min(moved_total_, moved_limit);
    for (size_t i = 0; i < count; ++i) out[i] = moved_[(moved_total_ - count + i) % moved_limit];
    return moved_total_;
}
PS4VirtualMemory::Region* PS4VirtualMemory::range(uint64_t address, uint64_t size) {
    const size_t r = holding(address);
    if (r == SIZE_MAX) return nullptr;
    Region& region = regions_[r];
    const uint64_t relative = address - region.address;
    if (size > region.size - relative) return nullptr;
    const size_t first = size_t(relative / page_size);
    const size_t last = size_t((relative + size - 1) / page_size);
    for (size_t i = first; i <= last; ++i) if (region.pages[i] == 0xff) return nullptr;
    return &region;
}
bool PS4VirtualMemory::pieces(uint64_t address, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>& out) const {
    // FreeBSD munmap/mprotect accept a span over several adjacent mappings;
    // every page of it must be mapped. Validate the whole span before any change.
    out.clear();
    if (address > UINT64_MAX - size) return false;
    for (uint64_t at = address, end = address + size; at < end;) {
        const size_t r = holding(at);
        if (r == SIZE_MAX) return false;
        const Region& region = regions_[r];
        const uint64_t piece = std::min(end - at, region.size - (at - region.address));
        const size_t first = size_t((at - region.address) / page_size);
        for (size_t i = first; i < first + size_t(piece / page_size); ++i) if (region.pages[i] == 0xff) return false;
        out.emplace_back(at, piece);
        at += piece;
    }
    return true;
}
Error PS4VirtualMemory::unmap(uint64_t address, uint64_t length) {
    std::lock_guard<std::recursive_mutex> held(lock_);
    uint64_t size;
    if (address % page_size || !rounded(length, size)) return inval;
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    if (!pieces(address, size, spans)) return nomem;
    // Highest first: splitting a region never moves the lower ones.
    for (auto it = spans.rbegin(); it != spans.rend(); ++it)
        if (const Error e = unmap_one(it->first, it->second)) return e;
    return ok;
}
Error PS4VirtualMemory::unmap_one(uint64_t address, uint64_t size) {
    Region* region = range(address, size);
    if (!region) return nomem;
    changed();
    const size_t first = size_t((address - region->address) / page_size);
    if (hosted(*region)) {
        // Host pages: the span leaves the region, which keeps what lies before
        // and after it, so the span can be mapped again (MAP_FIXED included).
        if (region->outside ? ::munmap(reinterpret_cast<void*>(address), size_t(size)) != 0 :
                              !host_protect(address, size, 0xff)) return nomem;
        const size_t index = size_t(region - regions_.data());
        Region old = std::move(*region);
        regions_.erase(regions_.begin() + long(index));
        const size_t last = first + size_t(size / page_size);
        auto keep = [&](size_t from, size_t to) {
            if (from == to) return;
            const uint64_t at = old.address + from * page_size;
            Region part{at, (to - from) * page_size, reinterpret_cast<uint8_t*>(at), {},
                std::vector<uint8_t>(old.pages.begin() + long(from), old.pages.begin() + long(to)), old.outside};
            if (old.direct != not_direct) part.direct = old.direct + from * page_size;
            insert(std::move(part));
        };
        keep(0, first);
        keep(last, old.pages.size());
        used_ -= size_t(size);
        return ok;
    }
    for (size_t i = first; i < first + size / page_size; ++i) {
        region->pages[i] = 0xff;
        if (!region->bytes.empty()) std::fill_n(region->bytes.begin() + long(i * page_size), page_size, uint8_t(0));
    }
    if (std::all_of(region->pages.begin(), region->pages.end(), [](uint8_t p) { return p == 0xff; })) {
        used_ -= size_t(region->size);
        const size_t index = size_t(region - regions_.data());
        regions_.erase(regions_.begin() + long(index));
    } else region->uniform = uniform_of(region->pages);
    return ok;
}
Error PS4VirtualMemory::protect(uint64_t address, uint64_t length, uint32_t protection) {
    std::lock_guard<std::recursive_mutex> held(lock_);
    uint8_t permission;
    Error e = permissions(protection, permission);
    if (e) return e;
    uint64_t size;
    if (address % page_size || !rounded(length, size)) return inval;
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    if (!pieces(address, size, spans)) return nomem;
    for (const auto& span : spans)
        if (const Error e = protect_one(span.first, span.second, permission)) return e;
    return ok;
}
Error PS4VirtualMemory::protect_one(uint64_t address, uint64_t size, uint8_t permission) {
    Region* region = range(address, size);
    if (!region) return nomem;
    changed();
    if (hosted(*region) && !host_protect(address, size, permission)) return nomem;
    const size_t first = size_t((address - region->address) / page_size);
    std::fill_n(region->pages.begin() + long(first), size_t(size / page_size), permission);
    region->uniform = uniform_of(region->pages);
    return ok;
}
void PS4VirtualMemory::reset() {
    std::lock_guard<std::recursive_mutex> held(lock_);
    changed();
    // Host pages go back to PROT_NONE (and zero) only while they still lie in
    // the current image's window; a cleared image already released them.
    for (const auto& region : regions_) {
        if (region.outside) ::munmap(reinterpret_cast<void*>(region.address), size_t(region.size));
        else if (hosted(region)) host_protect(region.address, region.size, 0xff);
    }
    regions_.clear(); used_ = 0;
}
size_t PS4VirtualMemory::contiguous(uint64_t address, size_t limit, uint32_t permissions) const {
    std::lock_guard<std::recursive_mutex> held(lock_);
    if (!limit || !permissions || (permissions & ~7U)) return 0;
    size_t r = holding(address);
    if (r == SIZE_MAX) return 0;
    // Through the following regions too while they continue both the guest
    // range and the host bytes (adjacent maps in the window): CoD's second
    // frame buffer starts in the first one's last page and goes on in its own map.
    size_t total = 0;
    uint64_t at = address;
    while (total < limit) {
        const Region& region = regions_[r];
        const uint64_t relative = at - region.address;
        const size_t first = size_t(relative / page_size);
        const size_t want = limit - total;
        // Only the pages `want` reaches: a region can hold a million of them.
        const uint64_t reach = (relative + std::min<uint64_t>(want, region.size - relative) + page_size - 1) / page_size;
        const size_t end = size_t(std::min<uint64_t>(reach, region.pages.size()));
        size_t last = first;
        while (last < end && region.pages[last] != 0xff &&
               (region.pages[last] & permissions) == permissions) ++last;
        const size_t got = last == first ? 0 : std::min<size_t>(want, size_t(last * page_size - relative));
        total += got;
        if (total >= limit || last < region.pages.size() || region.address + region.size - at != got) break;
        const size_t next = r + 1;
        if (next >= regions_.size() || regions_[next].address != region.address + region.size ||
            regions_[next].data != region.data + region.size) break;
        at = regions_[next].address;
        r = next;
    }
    return total;
}
const uint8_t* PS4VirtualMemory::translate(uint64_t address, size_t size, uint32_t permissions) const {
    // A few spans per thread (a whole region whose pages all have the same
    // permissions, else a run of pages around a request), each with the
    // permissions it was found with, valid for one generation (generation_).
    // The last one hit is tried first. A returned pointer outlives the lock
    // either way: the caller copies through it after.
    struct Span { const PS4VirtualMemory* owner = nullptr; uint64_t generation = 0, low = 0, high = 0; uint32_t permissions = 0; const uint8_t* host = nullptr; };
    static thread_local std::array<Span, 8> spans;
    static thread_local unsigned recent = 0, next = 0;
    const uint64_t generation = generation_.load(std::memory_order_acquire);
    if (size && address <= UINT64_MAX - size)
        for (unsigned k = 0; k < spans.size(); ++k) {
            const unsigned at = (recent + k) % spans.size();
            const Span& span = spans[at];
            if (span.owner == this && span.generation == generation && (span.permissions & permissions) == permissions &&
                address >= span.low && address + size <= span.high) {
                recent = at;
                return span.host + (address - span.low);
            }
        }
    std::lock_guard<std::recursive_mutex> held(lock_);
    if (!size || contiguous(address, size, permissions) != size) return nullptr;
    const size_t r = holding(address);
    if (r == SIZE_MAX) return nullptr;
    const Region& region = regions_[r];
    const uint8_t* pointer = region.data + (address - region.address);
    // Within this region only (a span through adjacent regions is not kept).
    if (permissions && !(permissions & ~7U) && address + size <= region.address + region.size) {
        uint64_t low = region.address, high = region.address + region.size;
        if (region.uniform == 0xfe || (region.uniform & permissions) != permissions) {
            // Mixed pages: those around the request with these permissions, at
            // most 16 pages before it and 64 after, so that a miss stays cheap.
            const size_t first = size_t((address - region.address) / page_size);
            const size_t last = size_t((address + size - 1 - region.address) / page_size);
            auto usable = [&](size_t page) { return region.pages[page] != 0xff && (region.pages[page] & permissions) == permissions; };
            size_t from = first, to = last + 1;
            while (from > 0 && first - from < 16 && usable(from - 1)) --from;
            while (to < region.pages.size() && to - last < 64 && usable(to)) ++to;
            low = region.address + from * page_size;
            high = std::min(region.address + uint64_t(to) * page_size, high);
        }
        recent = next++ % spans.size();
        spans[recent] = {this, generation, low, high, permissions, region.data + (low - region.address)};
    }
    return pointer;
}
} // namespace maxps4
