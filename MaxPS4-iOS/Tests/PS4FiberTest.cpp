// libSceFiber (maxps4_ps4_fiber.h): fibers checked and marked as shadPS4's
// library does, then the switches with the registers the FEX HLE gate would
// pass: a fiber's entry started on its stack, a switch to another and back to
// where the first left off, the thread's sceFiberRun returning with
// argOnReturn, a fiber resumed from another thread, a fiber without a stack
// started below its caller's frame and started over, attach forms, the
// context size check, names, finalize, and the libkernel bindings.
#include "../Native/maxps4_ps4_libkernel.h"
#include "GuestELFFixture.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace maxps4;
using S = PS4KernelService;

int main() {
    GuestELF image;
    auto file = guest_test::elf(40, 2, true);
    guest_test::put(file, 0x40000, 160, 8); // writable 0x10000-0x4ffff
    assert(image.load(file.data(), file.size(), 6) == 0);
    PS4GuestMemory memory(image);
    PS4Fibers fibers(memory);
    auto read32 = [&](uint64_t at) { uint32_t v = 0; assert(memory.read(at, &v, 4)); return v; };
    auto read64 = [&](uint64_t at) { uint64_t v = 0; assert(memory.read(at, &v, 8)); return v; };
    auto text = [&](uint64_t at, const char* s) { assert(memory.write(at, s, std::strlen(s) + 1)); };
    const uint64_t a = 0x10000, b = 0x10100, c = 0x10200, d = 0x10300, name = 0x10400, longName = 0x10420, option = 0x10500,
                   info = 0x10600, out = 0x10700, stackA = 0x11000, stackB = 0x14000, stackD = 0x16000;
    const uint64_t entryA = 0x400000, entryB = 0x400100, entryC = 0x400200, entryD = 0x400300, exitAt = 0x500000;
    text(name, "worker");
    text(longName, "a fiber name that is longer than thirty-one");

    // Option parameter and initialisation checks.
    assert(fibers.option_initialize(0) == PS4Fibers::error_null && fibers.option_initialize(option + 4) == PS4Fibers::error_alignment);
    assert(fibers.option_initialize(option) == 0 && read32(option) == PS4Fibers::option_signature);
    assert(fibers.initialize(0, name, entryA, 0xa0, stackA, 0x2000, 0, 0) == PS4Fibers::error_null);
    assert(fibers.initialize(a, name, 0, 0xa0, stackA, 0x2000, 0, 0) == PS4Fibers::error_null);
    assert(fibers.initialize(a + 4, name, entryA, 0xa0, stackA, 0x2000, 0, 0) == PS4Fibers::error_alignment);
    assert(fibers.initialize(a, name, entryA, 0xa0, stackA + 8, 0x2000, 0, 0) == PS4Fibers::error_alignment);
    assert(fibers.initialize(a, name, entryA, 0xa0, stackA, 0x100, 0, 0) == PS4Fibers::error_range);
    assert(fibers.initialize(a, name, entryA, 0xa0, stackA, 0x2008, 0, 0) == PS4Fibers::error_invalid);
    assert(fibers.initialize(a, name, entryA, 0xa0, stackA, 0, 0, 0) == PS4Fibers::error_invalid);
    assert(fibers.initialize(a, name, entryA, 0xa0, 0, 0x2000, 0, 0) == PS4Fibers::error_invalid);
    assert(fibers.initialize(a, name, entryA, 0xa0, stackA, 0x2000, option + 16, 0) == PS4Fibers::error_invalid);
    assert(fibers.initialize(a, name, entryA, 0xa0, stackA, 0x2000, option, 0) == 0);
    assert(read32(a) == PS4Fibers::signature_start && read32(a + 4) == PS4Fibers::idle && read32(a + PS4Fibers::end_offset) == PS4Fibers::signature_end);
    assert(read64(stackA) == PS4Fibers::stack_signature);

    // The context size check marks a stack's unused words; GetInfo reports them.
    assert(fibers.start_size_check(1) == PS4Fibers::error_invalid && fibers.start_size_check(0) == 0);
    assert(fibers.start_size_check(0) == PS4Fibers::error_state);
    assert(fibers.initialize(b, name, entryB, 0xb0, stackB, 0x1000, 0, 0) == 0);
    assert(fibers.stop_size_check() == 0 && fibers.stop_size_check() == PS4Fibers::error_state);
    assert(read64(stackB) == PS4Fibers::stack_signature && read64(stackB + 8) == PS4Fibers::stack_unused &&
           read64(stackB + 0xff8) == PS4Fibers::stack_unused);
    const uint64_t wrongSize = 64, rightSize = 128;
    assert(memory.write(info, &wrongSize, 8) && fibers.get_info(a, info) == PS4Fibers::error_invalid);
    assert(memory.write(info, &rightSize, 8) && fibers.get_info(a, info) == 0);
    assert(read64(info + 8) == entryA && read64(info + 16) == 0xa0 && read64(info + 24) == stackA && read64(info + 32) == 0x2000);
    char label[32] = {};
    assert(memory.read(info + 40, label, sizeof label) && std::strcmp(label, "worker") == 0 && read64(info + 72) == ~uint64_t{});
    const uint64_t used = 0x1234;
    assert(memory.write(stackB + 0xf00, &used, 8));
    assert(fibers.get_info(b, info) == 0 && read64(info + 72) == 0xf00 - 8);

    // Outside a fiber: nothing to return from, no self.
    PS4FiberRegisters registers;
    bool switched = true;
    assert(fibers.get_self(1, out) == PS4Fibers::error_permission && fibers.frame_pointer(1, out) == PS4Fibers::error_permission);
    assert(fibers.return_to_thread(1, 0, 0, registers, switched) == PS4Fibers::error_permission && !switched);
    assert(fibers.switch_to(1, b, 0, 0, 0, 0, registers, exitAt, switched) == PS4Fibers::error_permission && !switched);

    // Thread 1 runs A: its entry starts at the top of A's stack, its exit under it.
    const PS4FiberRegisters thread1{0x4f008, 1, 2, 3, 4, 5, 6, 7, 8};
    registers = thread1;
    assert(fibers.run(1, a, 0, 0, 0x51, out, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == stackA + 0x2000 - 16 && read64(registers.rsp) == entryA && read64(registers.rsp + 8) == exitAt);
    assert(registers.rdi == 0xa0 && registers.rsi == 0x51 && registers.rbx == 0 && registers.rbp == 0 && registers.r15 == 0);
    assert(read32(a + 4) == PS4Fibers::running);
    assert(fibers.get_self(1, out + 8) == 0 && read64(out + 8) == a && fibers.frame_pointer(1, out + 8) == 0 && read64(out + 8) == 2);
    registers = thread1;
    assert(fibers.run(1, b, 0, 0, 0, 0, registers, exitAt, switched) == PS4Fibers::error_permission && !switched);
    assert(fibers.run(2, a, 0, 0, 0, 0, registers, exitAt, switched) == PS4Fibers::error_state && !switched);

    // A switches to B (started), B back to A (where it left off, argOnRun given).
    const PS4FiberRegisters inA{stackA + 0x1f08, 11, 12, 13, 14, 15, 16, 17, 18};
    registers = inA;
    assert(fibers.switch_to(1, b, 0, 0, 0x52, out + 16, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == stackB + 0x1000 - 16 && read64(registers.rsp) == entryB && registers.rdi == 0xb0 && registers.rsi == 0x52);
    assert(read32(a + 4) == PS4Fibers::idle && read32(b + 4) == PS4Fibers::running);
    assert(fibers.get_self(1, out + 8) == 0 && read64(out + 8) == b);
    registers = inA;
    assert(fibers.switch_to(1, b, 0, 0, 0, 0, registers, exitAt, switched) == PS4Fibers::error_state); // B runs
    const PS4FiberRegisters inB{stackB + 0xe08, 21, 22, 23, 24, 25, 26, 27, 28};
    registers = inB;
    assert(fibers.switch_to(1, a, 0, 0, 0x53, out + 24, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == inA.rsp && registers.rbx == 11 && registers.rbp == 12 && registers.r15 == 16 && read64(out + 16) == 0x53);
    assert(read32(b + 4) == PS4Fibers::idle && read32(a + 4) == PS4Fibers::running);

    // A returns to thread 1: its sceFiberRun goes on, with argOnReturn.
    const PS4FiberRegisters inA2{stackA + 0x1e08, 31, 32, 33, 34, 35, 36, 37, 38};
    registers = inA2;
    assert(fibers.return_to_thread(1, 0x77, out + 32, registers, switched) == 0 && switched);
    assert(registers.rsp == thread1.rsp && registers.rbx == 1 && registers.rbp == 2 && registers.r15 == 6 && read64(out) == 0x77);
    assert(fibers.get_self(1, out + 8) == PS4Fibers::error_permission && read32(a + 4) == PS4Fibers::idle);

    // Thread 2 runs A again: A goes on from its sceFiberReturnToThread.
    const PS4FiberRegisters thread2{0x4e008, 41, 42, 43, 44, 45, 46, 47, 48};
    registers = thread2;
    assert(fibers.run(2, a, 0, 0, 0x54, out + 40, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == inA2.rsp && registers.rbx == 31 && read64(out + 32) == 0x54);

    // C has no stack: it starts below its caller's frame, and over again once left.
    assert(fibers.initialize(c, name, entryC, 0xc0, 0, 0, 0, 0) == 0);
    const PS4FiberRegisters inA3{stackA + 0x1d08, 51, 52, 53, 54, 55, 56, 57, 58};
    registers = inA3;
    assert(fibers.switch_to(2, c, 0, 0, 0x55, out + 48, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == stackA + 0x1d00 - 16 && read64(registers.rsp) == entryC && registers.rdi == 0xc0 && registers.rsi == 0x55);
    const PS4FiberRegisters inC{stackA + 0x1c08, 61, 62, 63, 64, 65, 66, 67, 68};
    registers = inC;
    assert(fibers.return_to_thread(2, 0x99, out + 56, registers, switched) == 0 && switched);
    assert(registers.rsp == thread2.rsp && registers.rbx == 41 && read64(out + 40) == 0x99);
    registers = thread2;
    assert(fibers.run(2, c, 0, 0, 0x56, out + 40, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == 0x4e000 - 16 && read64(registers.rsp) == entryC && registers.rsi == 0x56);
    registers = inC;
    assert(fibers.return_to_thread(2, 0, 0, registers, switched) == 0 && switched);

    // Attach forms: a stack given at the first run, once.
    assert(fibers.initialize(d, name, entryD, 0xd0, 0, 0, 0, 0) == 0);
    registers = thread1;
    assert(fibers.run(3, d, stackD + 8, 0x1000, 0, 0, registers, exitAt, switched) == PS4Fibers::error_alignment);
    assert(fibers.run(3, d, stackD, 0x100, 0, 0, registers, exitAt, switched) == PS4Fibers::error_range);
    assert(fibers.run(3, d, stackD, 0x1000, 0x57, out, registers, exitAt, switched) == 0 && switched);
    assert(registers.rsp == stackD + 0x1000 - 16 && read64(registers.rsp) == entryD && read64(stackD) == PS4Fibers::stack_signature);
    registers = PS4FiberRegisters{stackD + 0xf08, 0, 0, 0, 0, 0, 0, 0, 0};
    assert(fibers.return_to_thread(3, 0, 0, registers, switched) == 0);
    registers = thread1;
    assert(fibers.run(3, d, stackD, 0x1000, 0, 0, registers, exitAt, switched) == PS4Fibers::error_invalid); // already attached

    // Names, finalize, and a fiber object written over.
    assert(fibers.rename(a, longName) == 0 && fibers.get_info(a, info) == 0);
    assert(memory.read(info + 40, label, sizeof label) && std::strlen(label) == 31 && std::strncmp(label, "a fiber name that is longer than", 31) == 0);
    assert(fibers.finalize(a) == 0 && read32(a + 4) == PS4Fibers::terminated && fibers.finalize(a) == PS4Fibers::error_state);
    registers = thread1;
    assert(fibers.run(4, a, 0, 0, 0, 0, registers, exitAt, switched) == PS4Fibers::error_state);
    const uint8_t zeros[256] = {};
    assert(memory.write(c, zeros, sizeof zeros) && fibers.finalize(c) == PS4Fibers::error_invalid && fibers.get_info(c, info) == PS4Fibers::error_invalid);

    // Through libkernel: the bindings, the stack arguments of initialisation,
    // and the switches refused by invoke() (they need the caller's registers).
    {
        PS4Libkernel kernel(memory);
        assert(resolve_libkernel("hVYD7Ou2pCQ", "libSceFiber", "libSceFiber", 1) == S::fiber_initialize);
        assert(resolve_libkernel("7+OJIpko9RY", "libSceFiber", "libSceFiber", 1) == S::fiber_initialize_option);
        assert(resolve_libkernel("a0LLrZWac0M", "libSceFiber", "libSceFiber", 1) == S::fiber_run);
        assert(resolve_libkernel("PFT2S-tJ7Uk", "libSceFiber", "libSceFiber", 1) == S::fiber_switch);
        assert(resolve_libkernel("B0ZX2hx9DMw", "libSceFiber", "libSceFiber", 1) == S::fiber_return);
        assert(resolve_libkernel("avfGJ94g36Q", "libSceFiber", "libSceFiber", 1) == S::fiber_attach_run);
        assert(resolve_libkernel("ZqhZFuzKT6U", "libSceFiber", "libSceFiber", 1) == S::fiber_attach_switch);
        assert(resolve_libkernel("0dy4JtMUcMQ", "libSceFiber", "libSceFiber", 1) == S::fiber_frame_pointer);
        for (const char* nid : {"asjUJJ+aa8s", "JeNX5F-NzQU", "p+zLIOg27zU", "uq2Y5BFz0PE", "Lcqty+QNWFc", "Kj4nXMpnM8Y", "JzyT91ucGDc"})
            assert(resolve_libkernel(nid, "libSceFiber", "libSceFiber", 1) != S::unresolved);
        assert(PS4Libkernel::changes_registers(S::fiber_run) && PS4Libkernel::changes_registers(S::fiber_return) && !PS4Libkernel::changes_registers(S::fiber_get_self));
        // _sceFiberInitializeWithInternalOptionImpl(..., optParam, flags 0x10, build): size-checked.
        const uint64_t frame = 0x30000, e = 0x10800, stackE = 0x18000;
        const uint64_t stack[4] = {0x401000, 0, PS4Fibers::flag_size_check, 0x3500000};
        assert(memory.write(frame, stack, sizeof stack));
        assert(kernel.invoke(S::fiber_initialize_option, {e, name, entryD, 0xe0, stackE, 0x1000, frame}) == 0);
        assert(read64(stackE + 8) == PS4Fibers::stack_unused);
        assert(kernel.invoke(S::fiber_initialize, {e + 0x100, name, entryD, 0xe0, 0, 0, 0}) == PS4Fibers::error_null); // no stack arguments
        assert(kernel.invoke(S::fiber_initialize, {e + 0x100, name, entryD, 0xe0, 0, 0, frame}) == 0);
        assert(kernel.invoke(S::fiber_run, {e, 0, 0, 0, 0, 0, 0}) < 0);
        registers = thread1;
        assert(kernel.change_registers(S::fiber_run, {e, 0x58, out, 0, 0, 0, 0}, 9, registers, exitAt, switched) == 0 && switched);
        assert(registers.rsp == stackE + 0x1000 - 16 && registers.rsi == 0x58);
        assert(kernel.invoke(S::fiber_get_self, {out + 8, 0, 0, 0, 0, 0, 0}, 9) == 0 && read64(out + 8) == e);
        registers = PS4FiberRegisters{stackE + 0xf08, 0, 0, 0, 0, 0, 0, 0, 0};
        assert(kernel.change_registers(S::fiber_return, {0x66, 0, 0, 0, 0, 0, 0}, 9, registers, exitAt, switched) == 0 && switched);
        assert(registers.rsp == thread1.rsp && read64(out) == 0x66);
        kernel.reset();
        assert(kernel.invoke(S::fiber_finalize, {e, 0, 0, 0, 0, 0, 0}) == PS4Fibers::error_invalid); // forgotten
    }
    // pthread_cleanup_push / pop: a stack per thread; pop(execute) points the
    // thunk's RET at the handler with its argument in RDI, below the caller's
    // return address, so the handler returns to the caller.
    {
        PS4Libkernel kernel(memory);
        assert(resolve_libkernel("1xvtUVx1-Sg", "libkernel", "libkernel", 1) == S::cleanup_push);
        assert(resolve_libkernel("iWsFlYMf3Kw", "libkernel", "libkernel", 1) == S::cleanup_pop);
        assert(resolve_libkernel("4ZeZWcMsAV0", "libScePosix", "libScePosix", 1) == S::cleanup_push);
        assert(resolve_libkernel("RVxb0Ssa5t0", "libScePosix", "libScePosix", 1) == S::cleanup_pop);
        assert(resolve_libkernel("PkS44IGrDkM", "libkernel", "libkernel", 1) == S::thread_timedjoin);
        assert(resolve_libkernel("U6SNV+RnyLQ", "libScePosix", "libScePosix", 1) == S::mutexattr_kind);
        assert(PS4Libkernel::changes_registers(S::cleanup_pop) && !PS4Libkernel::changes_registers(S::cleanup_push));
        assert(general_only(S::cleanup_push) && general_only(S::cleanup_pop) && general_only(S::thread_timedjoin));
        // Stop-the-world for garbage collectors: guest thread services (FEX runtime).
        assert(resolve_libkernel("cfjAjVTFG6A", "libkernel", "libkernel", 1) == S::thread_suspend);
        assert(resolve_libkernel("4e9dMKt+UYA", "libScePosix", "libScePosix", 1) == S::thread_suspend);
        assert(resolve_libkernel("QRdE7dBfNks", "libkernel", "libkernel", 1) == S::thread_resume);
        assert(resolve_libkernel("BYM3L--ojzI", "libkernel", "libkernel", 1) == S::thread_resume);
        assert(resolve_libkernel("YkGOXpJEtO8", "libkernel", "libkernel", 1) == S::thread_get_context);
        assert(general_only(S::thread_suspend) && general_only(S::thread_resume) && general_only(S::thread_get_context));
        assert(kernel.invoke(S::thread_suspend, {2, 0, 0, 0, 0, 0, 0}) < 0); // served by the FEX runtime
        const uint64_t top = 0x40100, back = 0x400777;
        assert(memory.write(top, &back, 8));
        PS4FiberRegisters registers{top, 1, 2, 3, 4, 5, 6, 0x99, 0x98};
        bool switched = true;
        auto pop = [&](uint64_t thread, uint64_t execute) {
            registers = PS4FiberRegisters{top, 1, 2, 3, 4, 5, 6, 0x99, 0x98};
            assert(kernel.change_registers(S::cleanup_pop, {execute, 0, 0, 0, 0, 0, 0}, thread, registers, exitAt, switched) == 0);
            return switched;
        };
        assert(!pop(9, 1) && registers.rsp == top); // nothing pushed
        assert(kernel.invoke(S::cleanup_push, {0x401000, 0x22, 0, 0, 0, 0, 0}, 9) == 0);
        assert(kernel.invoke(S::cleanup_push, {0x401100, 0x33, 0x10800, 0, 0, 0, 0}, 9) == 0); // _imp's buffer
        assert(kernel.invoke(S::cleanup_push, {0x401200, 0x44, 0, 0, 0, 0, 0}, 10) == 0);
        assert(kernel.invoke(S::cleanup_push, {0, 0x55, 0, 0, 0, 0, 0}, 10) == 0); // no routine: ignored
        assert(pop(9, 1) && registers.rsp == top - 8 && read64(top - 8) == 0x401100 && registers.rdi == 0x33);
        assert(read64(top) == back && registers.rbx == 1 && registers.r15 == 6 && registers.rsi == 0x98);
        assert(!pop(9, 0) && registers.rsp == top && registers.rdi == 0x99); // popped, not run
        assert(!pop(9, 1));
        assert(pop(10, 0x100000001ull) && read64(top - 8) == 0x401200 && registers.rdi == 0x44);
        assert(!pop(10, 0x100000000ull)); // execute is an int
        for (uint64_t k = 0; k < 300; ++k) assert(kernel.invoke(S::cleanup_push, {0x402000 + k, k, 0, 0, 0, 0, 0}, 11) == 0);
        assert(pop(11, 1) && read64(top - 8) == 0x402000 + 299 && registers.rdi == 299);
        for (int k = 0; k < 254; ++k) assert(pop(11, 1));
        assert(pop(11, 1) && read64(top - 8) == 0x402000 + 44 && !pop(11, 1)); // the oldest 44 dropped
        assert(kernel.invoke(S::cleanup_push, {0x401000, 0x22, 0, 0, 0, 0, 0}, 9) == 0);
        kernel.reset();
        assert(!pop(9, 1));
        assert(kernel.invoke(S::cleanup_pop, {1, 0, 0, 0, 0, 0, 0}, 9) < 0); // needs the registers
        // pthread_mutexattr_getkind_np(attr): the object, not its address.
        const uint64_t attr = 0x10900;
        assert(kernel.invoke(S::mutexattr_init, {attr, 0, 0, 0, 0, 0, 0}) == 0);
        assert(kernel.invoke(S::mutexattr_settype, {attr, 2, 0, 0, 0, 0, 0}) == 0);
        assert(kernel.invoke(S::mutexattr_kind, {read64(attr), 0, 0, 0, 0, 0, 0}) == 2);
        assert(kernel.invoke(S::mutexattr_kind, {attr, 0, 0, 0, 0, 0, 0}) == ps4::kernel_error(ps4::inval));
        assert(kernel.invoke(S::mutexattr_kind, {0, 0, 0, 0, 0, 0, 0}, 1, true) == -1);
    }
    std::puts("PASS libSceFiber: checks and marks, run, switch, return to thread, resume on another thread, stackless, attach, size check, names, finalize, bindings; pthread cleanup handlers, mutexattr kind");
}
