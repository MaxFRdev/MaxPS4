#pragma once
// libSceFiber (shadPS4 libraries/fiber): user-mode fibers, each an entry
// function with a stack of its own (or none: it runs below its caller's
// frame). sceFiberRun goes from a thread into a fiber, sceFiberSwitch from a
// fiber to another, sceFiberReturnToThread back to the thread that ran it;
// each comes back, as a call returning ORBIS_OK, when its caller is switched
// to again.
//
// MaxPS4 runs the game under FEX and serves these through HLE trampolines
// (MOV R10, RCX; MOV EAX, token; SYSCALL; RET). A switch is made at that
// SYSCALL: the caller's System V callee-saved registers and its stack pointer
// (at the return address the trampoline's RET pops) are kept, and those of
// the fiber or thread switched to are loaded in their place (FEX spills every
// guest register before the SYSCALL and reloads them after). A fiber that
// starts gets a stack holding its entry, which that RET jumps to with the
// entry's two arguments in RDI and RSI, and under it the address to go to if
// the entry ever returns (the PS4 treats that as fatal; MaxPS4 ends the
// thread, as a thread entry returning does). x87 and SSE control words are
// not switched.
#include "maxps4_ps4_guest_memory.h"

#include <map>
#include <mutex>

namespace maxps4 {

// What a fiber switch keeps and loads: the callee-saved registers, the stack
// pointer at the caller's return address, and the arguments of an entry.
struct PS4FiberRegisters { uint64_t rsp = 0, rbx = 0, rbp = 0, r12 = 0, r13 = 0, r14 = 0, r15 = 0, rdi = 0, rsi = 0; };

class PS4Fibers final {
public:
    static constexpr int64_t error_null = int32_t(0x80590001u), error_alignment = int32_t(0x80590002u),
        error_range = int32_t(0x80590003u), error_invalid = int32_t(0x80590004u),
        error_permission = int32_t(0x80590005u), error_state = int32_t(0x80590006u);
    static constexpr uint32_t signature_start = 0xdef1649cu, signature_end = 0xb37592a0u, option_signature = 0xbb40e64du;
    static constexpr uint64_t stack_signature = 0x7149f2ca7149f2caull, stack_unused = 0xdeadbeefdeadbeefull;
    static constexpr uint64_t context_minimum = 512, info_size = 128, name_limit = 31;
    static constexpr uint32_t flag_size_check = 0x10;
    enum State : uint32_t { running = 1, idle = 2, terminated = 3 };
    // The guest object (256 bytes, 8-aligned): signatures at 0 and 104 and the
    // state at 4 mark it, the rest of the fiber is kept here.
    static constexpr uint64_t end_offset = 104;

    explicit PS4Fibers(PS4GuestMemory& memory) : memory_(memory) {}

    void reset() {
        std::lock_guard<std::mutex> lock(lock_);
        fibers_.clear(); threads_.clear(); size_check_ = false;
    }
    // sceFiberInitialize(fiber, name, entry, argOnInitialize, addrContext,
    // sizeContext, optParam, buildVersion); `flags` from the internal option form.
    int64_t initialize(uint64_t fiber, uint64_t name, uint64_t entry, uint64_t argument, uint64_t context, uint64_t size,
                       uint64_t option, uint32_t flags) {
        if (!fiber || !name || !entry) return error_null;
        if ((fiber & 7) || (context & 15) || (option & 7)) return error_alignment;
        if (size && size < context_minimum) return error_range;
        if ((size & 15) || (!context) != (!size)) return error_invalid;
        if (option) {
            uint32_t magic = 0;
            if (!memory_.read(option, &magic, 4) || magic != option_signature) return error_invalid;
        }
        Fiber made;
        if (!read_name(name, made.name)) return error_null;
        made.entry = entry; made.argument = argument;
        std::lock_guard<std::mutex> lock(lock_);
        made.flags = flags | (size_check_ ? flag_size_check : 0u);
        if (context && !attach_stack(made, context, size)) return error_invalid;
        if (!mark(fiber, idle)) return error_invalid;
        fibers_[fiber] = made;
        return 0;
    }
    int64_t option_initialize(uint64_t option) {
        if (!option) return error_null;
        if (option & 7) return error_alignment;
        return write32(option, option_signature) ? 0 : error_null;
    }
    int64_t finalize(uint64_t fiber) {
        if (!fiber) return error_null;
        if (fiber & 7) return error_alignment;
        std::lock_guard<std::mutex> lock(lock_);
        Fiber* f = find(fiber);
        if (!f) return error_invalid;
        if (f->state != idle) return error_state;
        f->state = terminated; f->suspended = false;
        (void)write32(fiber + 4, terminated);
        return 0;
    }
    // sceFiberGetInfo(fiber, info): info's first word must be its size, 128.
    int64_t get_info(uint64_t fiber, uint64_t info) {
        if (!fiber || !info) return error_null;
        if ((fiber & 7) || (info & 7)) return error_alignment;
        uint64_t size = 0;
        if (!memory_.read(info, &size, 8) || size != info_size) return error_invalid;
        std::lock_guard<std::mutex> lock(lock_);
        const Fiber* f = find(fiber);
        if (!f) return error_invalid;
        uint8_t out[info_size] = {};
        std::memcpy(out, &size, 8);
        std::memcpy(out + 8, &f->entry, 8); std::memcpy(out + 16, &f->argument, 8);
        std::memcpy(out + 24, &f->context, 8); std::memcpy(out + 32, &f->size, 8);
        std::memcpy(out + 40, f->name, sizeof f->name);
        const uint64_t margin = (f->flags & flag_size_check) && f->context ? unused_stack(*f) : ~uint64_t{};
        std::memcpy(out + 72, &margin, 8);
        return memory_.write(info, out, sizeof out) ? 0 : error_invalid;
    }
    int64_t rename(uint64_t fiber, uint64_t name) {
        if (!fiber || !name) return error_null;
        if (fiber & 7) return error_alignment;
        char label[name_limit + 1] = {};
        if (!read_name(name, label)) return error_null;
        std::lock_guard<std::mutex> lock(lock_);
        Fiber* f = find(fiber);
        if (!f) return error_invalid;
        std::memcpy(f->name, label, sizeof label);
        return 0;
    }
    int64_t start_size_check(uint32_t flags) {
        if (flags) return error_invalid;
        std::lock_guard<std::mutex> lock(lock_);
        if (size_check_) return error_state;
        size_check_ = true;
        return 0;
    }
    int64_t stop_size_check() {
        std::lock_guard<std::mutex> lock(lock_);
        if (!size_check_) return error_state;
        size_check_ = false;
        return 0;
    }
    // sceFiberGetSelf(fiber*): the fiber `thread` runs.
    int64_t get_self(uint64_t thread, uint64_t out) {
        if (!out) return error_null;
        std::lock_guard<std::mutex> lock(lock_);
        const auto t = threads_.find(thread);
        if (t == threads_.end()) return error_permission;
        return write64(out, t->second.current) ? 0 : error_null;
    }
    // sceFiberGetThreadFramePointerAddress(u64*): RBP of the thread when it ran its fiber.
    int64_t frame_pointer(uint64_t thread, uint64_t out) {
        if (!out) return error_null;
        std::lock_guard<std::mutex> lock(lock_);
        const auto t = threads_.find(thread);
        if (t == threads_.end()) return error_permission;
        return write64(out, t->second.registers.rbp) ? 0 : error_null;
    }
    bool in_fiber(uint64_t thread) {
        std::lock_guard<std::mutex> lock(lock_);
        return threads_.count(thread) != 0;
    }

    // The switches. `registers` holds the caller's at the call; when
    // `switched` comes back true it holds those to go on with, and the result
    // is the value of the call that resumes (or anything, for an entry).
    // `exit`: where an entry that returns goes.
    //
    // sceFiberRun(fiber, argOnRunTo, argOnReturn*) and
    // _sceFiberAttachContextAndRun(fiber, addrContext, sizeContext, argOnRunTo, argOnReturn*).
    int64_t run(uint64_t thread, uint64_t fiber, uint64_t context, uint64_t size, uint64_t argument, uint64_t out,
                PS4FiberRegisters& registers, uint64_t exit, bool& switched) {
        switched = false;
        if (!fiber) return error_null;
        if ((fiber & 7) || (context & 15)) return error_alignment;
        std::lock_guard<std::mutex> lock(lock_);
        Fiber* f = find(fiber);
        if (!f) return error_invalid;
        if (threads_.count(thread)) return error_permission;
        if (context || size) {
            const int64_t attached = attach(*f, context, size);
            if (attached) return attached;
        }
        if (f->state != idle) return error_state;
        PS4FiberRegisters next = registers;
        if (!enter(*f, argument, next, exit)) return error_invalid;
        threads_[thread] = {registers, fiber, out};
        set_state(fiber, *f, running);
        registers = next;
        switched = true;
        return 0;
    }
    // sceFiberSwitch(fiber, argOnRunTo, argOnRun*) and
    // _sceFiberAttachContextAndSwitch(fiber, addrContext, sizeContext, argOnRunTo, argOnRun*).
    int64_t switch_to(uint64_t thread, uint64_t fiber, uint64_t context, uint64_t size, uint64_t argument, uint64_t out,
                      PS4FiberRegisters& registers, uint64_t exit, bool& switched) {
        switched = false;
        if (!fiber) return error_null;
        if ((fiber & 7) || (context & 15)) return error_alignment;
        std::lock_guard<std::mutex> lock(lock_);
        Fiber* f = find(fiber);
        if (!f) return error_invalid;
        const auto t = threads_.find(thread);
        if (t == threads_.end()) return error_permission;
        if (context || size) {
            const int64_t attached = attach(*f, context, size);
            if (attached) return attached;
        }
        if (f->state != idle) return error_state;
        PS4FiberRegisters next = registers;
        if (!enter(*f, argument, next, exit)) return error_invalid;
        if (Fiber* current = find(t->second.current)) {
            suspend(*current, registers, out);
            set_state(t->second.current, *current, idle);
        }
        t->second.current = fiber;
        set_state(fiber, *f, running);
        registers = next;
        switched = true;
        return 0;
    }
    // sceFiberReturnToThread(argOnReturn, argOnRun*): the thread's sceFiberRun
    // returns, with argOnReturn in its argOnReturn*.
    int64_t return_to_thread(uint64_t thread, uint64_t argument, uint64_t out, PS4FiberRegisters& registers, bool& switched) {
        switched = false;
        std::lock_guard<std::mutex> lock(lock_);
        const auto t = threads_.find(thread);
        if (t == threads_.end()) return error_permission;
        if (Fiber* current = find(t->second.current)) {
            suspend(*current, registers, out);
            set_state(t->second.current, *current, idle);
        }
        registers = t->second.registers;
        const uint64_t returned = t->second.returned;
        threads_.erase(t);
        if (returned) (void)write64(returned, argument);
        switched = true;
        return 0;
    }

private:
    struct Fiber {
        uint64_t entry = 0, argument = 0, context = 0, size = 0;
        uint32_t flags = 0;
        State state = idle;
        char name[name_limit + 1] = {};
        // Left by a switch: where it goes on, and its call's argOnRun*.
        bool suspended = false;
        PS4FiberRegisters saved;
        uint64_t resume_out = 0;
    };
    // A thread inside its fibers: its registers at sceFiberRun, the fiber it
    // runs, and sceFiberRun's argOnReturn*.
    struct Thread { PS4FiberRegisters registers; uint64_t current = 0, returned = 0; };

    bool write32(uint64_t address, uint32_t value) { return memory_.write(address, &value, 4); }
    bool write64(uint64_t address, uint64_t value) { return memory_.write(address, &value, 8); }
    // Up to 31 characters, as strncpy into the fiber's name.
    bool read_name(uint64_t address, char* name) const {
        for (uint64_t k = 0; k < name_limit; ++k) {
            if (address > UINT64_MAX - k || !memory_.read(address + k, &name[k], 1)) return false;
            if (!name[k]) return true;
        }
        name[name_limit] = 0;
        return true;
    }
    bool mark(uint64_t fiber, State state) {
        return write32(fiber, signature_start) && write32(fiber + 4, state) && write32(fiber + end_offset, signature_end);
    }
    void set_state(uint64_t address, Fiber& f, State state) { f.state = state; (void)write32(address + 4, state); }
    // A fiber this library made whose guest object is still marked as one.
    Fiber* find(uint64_t fiber) {
        const auto found = fibers_.find(fiber);
        if (found == fibers_.end()) return nullptr;
        uint32_t start = 0, end = 0;
        if (!memory_.read(fiber, &start, 4) || !memory_.read(fiber + end_offset, &end, 4) ||
            start != signature_start || end != signature_end) return nullptr;
        return &found->second;
    }
    // The stack's first word signed; with the size check, the rest marked unused.
    bool attach_stack(Fiber& f, uint64_t context, uint64_t size) {
        if (!write64(context, stack_signature)) return false;
        if (f.flags & flag_size_check) {
            uint64_t fill[512];
            for (auto& word : fill) word = stack_unused;
            for (uint64_t at = 8; at < size; at += sizeof fill)
                if (!memory_.write(context + at, fill, std::min<uint64_t>(sizeof fill, size - at))) return false;
        }
        f.context = context; f.size = size;
        return true;
    }
    int64_t attach(Fiber& f, uint64_t context, uint64_t size) {
        if (size && size < context_minimum) return error_range;
        if ((size & 15) || !context || !size || f.context) return error_invalid;
        return attach_stack(f, context, size) ? 0 : error_invalid;
    }
    // Bytes of its stack a size-checked fiber has never reached (the stack
    // grows down: the unused words lie just above the signature).
    uint64_t unused_stack(const Fiber& f) const {
        uint64_t word = 0;
        if (!memory_.read(f.context, &word, 8) || word != stack_signature) return 0;
        uint64_t at = 8;
        while (at + 8 <= f.size && memory_.read(f.context + at, &word, 8) && word == stack_unused) at += 8;
        return at - 8;
    }
    // Into `f`: where it left off, its argOnRun* given `argument`, or its
    // entry from the top of its stack (without one, just below the caller's).
    bool enter(Fiber& f, uint64_t argument, PS4FiberRegisters& registers, uint64_t exit) {
        if (f.suspended) {
            registers = f.saved;
            f.suspended = false;
            if (f.resume_out) (void)write64(f.resume_out, argument);
            return true;
        }
        const uint64_t top = (f.context ? f.context + f.size : registers.rsp) & ~uint64_t{15};
        if (top < 16 || !write64(top - 16, f.entry) || !write64(top - 8, exit)) return false;
        registers = {};
        registers.rsp = top - 16;
        registers.rdi = f.argument;
        registers.rsi = argument;
        return true;
    }
    // Leaving `f`: kept to go on at this call. Without a stack of its own its
    // frames are on the thread's, which the next one reuses: it starts over.
    static void suspend(Fiber& f, const PS4FiberRegisters& registers, uint64_t out) {
        f.suspended = f.context != 0;
        f.saved = registers;
        f.resume_out = out;
    }

    PS4GuestMemory& memory_;
    std::mutex lock_;
    std::map<uint64_t, Fiber> fibers_;
    std::map<uint64_t, Thread> threads_;
    bool size_check_ = false;
};

} // namespace maxps4
