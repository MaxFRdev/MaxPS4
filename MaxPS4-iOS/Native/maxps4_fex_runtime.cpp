#include "maxps4_guest_frame.h"
#include "maxps4_fex_runtime.h"
#include "maxps4_guest_stack.h"
#include "maxps4_app_modules.h"
#include "maxps4_game_patches.h"
#include "maxps4_gpu_labels.h"
#include "maxps4_spin_trace.h"
#include "maxps4_orbis_v4_execution_gate.h"
#include <algorithm>
#include <set>
#include <map>
#include <iterator>
#include <filesystem>
#include <fstream>
#include "maxps4_jit_memory.h"
#include "maxps4_guest_elf.h"
#include "SelfImage.hpp"
#include "OrbisMetadata.hpp"
#include "maxps4_ps4_guest_memory.h"
#include "maxps4_ps4_libkernel.h"
#include "maxps4_ps4_linker.h"
#include "maxps4_ps4_synthetic_elf.h"
#include "PM4GuestSubmission.hpp"
#include "Common/HostFeatures.h"
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/SignalDelegator.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#else
#define TARGET_OS_IPHONE 0
#endif
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <array>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <limits>
#include <unistd.h>
#include <cerrno>
#include <memory>
#include <utility>
#include <mutex>
#include "maxps4_hle_timing.h"
#include "maxps4_fatal_fault_log.h"
#include "maxps4_dispatch_fault.h"
#include "maxps4_exit_link_trace.h"
#include <fcntl.h>
#include <new>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#if !TARGET_OS_IPHONE
#include <mach/mach_vm.h>
#endif
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#else
#include <ucontext.h>
#endif

extern "C" int maxps4_native_guest_x86_run(const uint8_t*, size_t, uint32_t,
                                           uint64_t*) noexcept;
namespace {
// Unaligned TSO/atomic accesses repaired in the SIGBUS handler (signal-safe
// lock-free counters), reported with the thread activity.
std::atomic<uint64_t> alignment_repairs {0};
std::atomic<uint64_t> last_repair_pc {0};
// maxps4_fex_set_tso_emulation: applies to engines opened afterwards.
std::atomic<bool> tso_emulation {true};
class GuestThreads;
// scePthreadCreate/Join/Exit and the entry's exit function for a general run
// (see GuestThreads), defined once GuestThreads is complete.
bool guest_thread_ending(const GuestThreads& threads);
std::string guest_thread_host_stacks(GuestThreads& threads);
int64_t guest_thread_service(GuestThreads& threads, maxps4::PS4KernelService service,
                             const maxps4::PS4KernelCall& call);
// pthread_suspend_user_context_np, pthread_resume_user_context_np and
// pthread_get_user_context_np (also pthread_suspend_np / resume_np): the
// stop-the-world of the garbage collectors games run (Mono, Boehm in Unity
// titles). Each guest thread has a GuestControl. A suspended thread waits
// either in its SIGURG handler, stopped in JIT code with its guest registers
// read from the host ones (FEX's static allocation), or at the end of its
// HLE call, where FEX spilled them into State. A thread inside an HLE call
// counts as suspended at once (its State is exact) and waits on its way out.
struct GuestControl {
    uint64_t id = 0, start_rsp = 0, start_rip = 0;
    std::atomic<pthread_t> host {};
    std::atomic<FEXCore::Core::InternalThreadState*> fex {nullptr};
    std::atomic<int> requested {0};   // suspensions not yet resumed
    std::atomic<int> parked {0};      // 1 while it waits to be resumed
    std::atomic<bool> inside {false}; // in an HLE call
    std::atomic<bool> captured {false};
    // SIGURGs a suspension sent and the thread has not handled yet: one can
    // land after the resume (sent while the first was on its way), and must
    // not read as a stop then.
    std::atomic<int> kicks {0};
    uint64_t gregs[16] {}, rip = 0;   // the context captured at the stop
    void reset(uint64_t thread, uint64_t rsp, uint64_t entry) {
        id = thread; start_rsp = rsp; start_rip = entry;
        host.store(pthread_t{}); fex.store(nullptr);
        requested.store(0); parked.store(0); inside.store(false); captured.store(false); kicks.store(0);
    }
};
struct GuestControls {
    static inline std::mutex lock;
    static inline std::vector<GuestControl*> list;
    static inline thread_local GuestControl* self = nullptr;
    // Set when a run stops: waits end, and SIGURG means stop again.
    static inline std::atomic<bool> released {false};
    static void add(GuestControl* control) { std::lock_guard guard(lock); list.push_back(control); }
    static void remove(GuestControl* control) {
        std::lock_guard guard(lock);
        list.erase(std::remove(list.begin(), list.end(), control), list.end());
    }
    static GuestControl* find(uint64_t id) {
        for (auto* control : list) if (control->id == id) return control;
        return nullptr;
    }
    static void from_state(GuestControl& control) {
        auto* fex = control.fex.load();
        if (!fex) {
            std::fill(std::begin(control.gregs), std::end(control.gregs), 0);
            control.gregs[FEXCore::X86State::REG_RSP] = control.start_rsp;
            control.rip = control.start_rip;
        } else {
            const auto& state = fex->CurrentFrame->State;
            for (int k = 0; k < 16; ++k) control.gregs[k] = state.gregs[k];
            control.rip = state.rip;
        }
        control.captured.store(true, std::memory_order_release);
    }
    // The calling thread, at a point where it holds no lock: waits while a
    // suspension holds it (its registers are in State).
    static void park_here() {
        GuestControl* control = self;
        if (!control || control->requested.load() <= 0 || released.load()) return;
        { std::lock_guard guard(lock); from_state(*control); } // suspend() may write it too
        control->parked.store(1);
        while (control->requested.load() > 0 && !released.load())
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        control->parked.store(0);
    }
    static int64_t suspend(uint64_t id);
    static int64_t resume(uint64_t id);
    static int64_t context(uint64_t id, uint64_t out, maxps4::PS4GuestMemory& memory);
};
// First exported name of an HLE service, for the boot probe's trace.
const char* service_name(maxps4::PS4KernelService service) {
    size_t count = 0;
    const auto* exports = maxps4::libkernel_exports(count);
    for (size_t i = 0; i < count; ++i) if (exports[i].service == service) return exports[i].name;
    return "?";
}
// Anonymous immutable guest memory, not a PS4 or Linux syscall ABI.
// A syscall has no permitted host effect and returns the real ENOSYS error.
class ProbeAddressSpace final : public FEXCore::HLE::SyscallHandler {
public:
    ProbeAddressSpace() { OSABI = FEXCore::HLE::SyscallOSABI::OS_GENERIC; }
    // XMM registers in the AVX layout (hosts with SVE256), see HandleSyscall.
    bool converged_xmm = false;
    maxps4::GuestELF* image = nullptr;
    maxps4::PS4DynamicLinker* linker = nullptr;
    maxps4::PS4Libkernel* kernel = nullptr;
    maxps4::PS4GuestMemory* memory = nullptr;
    GuestThreads* threads = nullptr; // General runs only.
    // Boot probe stubs: "<library> <NID>" per missing_import_token index, and
    // how many times each was called (the first call is also reported).
    const std::vector<std::string>* missing_imports = nullptr;
    std::vector<std::atomic<uint32_t>>* missing_reported = nullptr;
    // One stderr line per HLE call (boot probe only): thousands per second,
    // which a game on the iPhone paid on its own thread, through the debugger.
    bool trace = false;
    // Opt-in per-service and frame timing (profiling runs only).
    maxps4::HLETiming* timing = nullptr;
    uint64_t private_stack = 0;
    size_t private_stack_size = 0;
    // Guest threads of a general run call in concurrently.
    std::atomic<uint32_t> calls {0};
    std::atomic<int> callback_error {0};
    std::atomic<bool> exited {false};
    std::atomic<int32_t> exit_status {0};
    // sceSystemServiceLoadExec: the executable and argv[0] the game asked for
    // (exec_lock), for the session to boot next.
    std::mutex exec_lock;
    bool exec_requested = false;
    std::string exec_path, exec_argument;
    // What the run looked like when it asked for the relaunch (exec_lock): the
    // direct memory it held and maxps4_game_patches.h's watched globals.
    std::string exec_state;
    maxps4::GameWatchAddresses watches;
    // Per guest thread: the HLE call in progress, or the last one and when it
    // returned, so a stalled game shows where each of its threads waits.
    struct Activity {
        std::atomic<uint64_t> thread {0}, since {0}, returned {0}, argument {0}, caller {0}; // argument: RDI of the call; caller: its return address.
        // At its last sceKernelUsleep: RBX, RBP, R12-R15 and RSP (logical
        // addresses). A thread spinning on a memory value between sleeps
        // keeps what it polls in these across the call.
        std::array<std::atomic<uint64_t>, 7> spin_registers {};
        std::atomic<uint32_t> service {0};
        std::atomic<bool> inside {false};
        // Where the thread's time went since its first call: in HLE calls
        // (waits included), the services that took most of it, and the rest
        // (other services); outside them, the game's emulated code (and FEX's
        // JIT compiles). Written by the thread only.
        static constexpr unsigned tops = 8;
        std::atomic<uint64_t> first {0}, hle_ns {0}, other_ns {0};
        std::array<std::atomic<uint32_t>, tops> top_service {};
        std::array<std::atomic<uint64_t>, tops> top_ns {};
        void account(uint32_t called, uint64_t ns) {
            hle_ns.fetch_add(ns, std::memory_order_relaxed);
            unsigned least = 0;
            for (unsigned k = 0; k < tops; ++k) {
                const uint64_t held = top_ns[k].load(std::memory_order_relaxed);
                if (held < top_ns[least].load(std::memory_order_relaxed)) least = k;
                if (held && top_service[k].load(std::memory_order_relaxed) != called) continue;
                if (!held) top_service[k].store(called, std::memory_order_relaxed);
                top_ns[k].store(held + ns, std::memory_order_relaxed);
                return;
            }
            // Every slot taken: the least one gives way when it holds under a
            // millisecond (or under this call). Otherwise the first services a
            // thread called (its start-up's, 0.0 s each) kept the slots and the
            // waits of a game's main and render threads, 160 s each in CoD's
            // report, all went to "autres".
            const uint64_t smallest = top_ns[least].load(std::memory_order_relaxed);
            if (smallest < std::max<uint64_t>(ns, 1000000)) {
                other_ns.fetch_add(smallest, std::memory_order_relaxed);
                top_service[least].store(called, std::memory_order_relaxed);
                top_ns[least].store(ns, std::memory_order_relaxed);
                return;
            }
            other_ns.fetch_add(ns, std::memory_order_relaxed);
        }
        void clear_times() {
            first = 0; hle_ns = 0; other_ns = 0;
            for (unsigned k = 0; k < tops; ++k) { top_service[k] = 0; top_ns[k] = 0; }
        }
    };
    std::array<Activity, 32> activity;
    // The last HLE calls, for the stop report (why a game quit): locks, time
    // and thread-specific data are left out, as they would push out the rest.
    struct RecentCall {
        uint32_t service = 0; uint64_t thread = 0, a0 = 0, a1 = 0, a2 = 0, a3 = 0; int64_t result = 0;
        char path[64] = {};
        // POSIX entry point (e.g. libc `usleep`, NID QcteRwbsnV0): it shares the
        // service with the sce* one but returns -1 + errno instead of an SCE code.
        bool posix = false;
    };
    std::mutex recent_lock;
    std::array<RecentCall, 128> recent {};
    uint64_t recent_next = 0;
    // The last calls that returned a PS4 error, kept apart (same lock): the
    // recent calls are often all audio output by the time a game stops.
    std::array<RecentCall, 64> failed {};
    uint64_t failed_next = 0;
    // The last files the game did open (same lock): where its data really is.
    std::array<RecentCall, 32> opened {};
    uint64_t opened_next = 0;
    static bool error_result(int64_t result) {
        const uint64_t bits = uint64_t(result);
        return (result < 0 && result >= std::numeric_limits<int32_t>::min()) || (bits >> 32 == 0 && (bits & 0xff000000u) == 0x80000000u);
    }
    static bool frequent(maxps4::PS4KernelService s) {
        using S = maxps4::PS4KernelService;
        switch (s) {
        case S::mutex_lock: case S::mutex_unlock: case S::mutex_trylock: case S::cond_wait: case S::cond_timedwait:
        case S::cond_signal: case S::cond_broadcast: case S::rwlock_rdlock: case S::rwlock_wrlock: case S::rwlock_unlock:
        case S::rwlock_tryrdlock: case S::rwlock_trywrlock: case S::clock_gettime: case S::gettimeofday:
        case S::process_counter: case S::process_time: case S::get_specific: case S::set_specific: case S::thread_self:
        case S::yield: case S::errno_location: case S::tls_get_addr:
        // Lock set-up: games create hundreds of locks at start-up.
        case S::mutex_init: case S::mutex_destroy: case S::cond_init: case S::cond_destroy:
        case S::mutexattr_init: case S::mutexattr_destroy: case S::mutexattr_settype: case S::mutexattr_gettype:
        case S::mutexattr_accept: case S::rwlock_init: case S::rwlock_destroy:
            return true;
        default: return false;
        }
    }
    static uint64_t now_ns() {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    // This guest thread's slot, else a free one, else that of a thread that
    // ended; null when 32 threads are alive.
    Activity* activity_slot() {
        for (auto& a : activity) if (a.thread.load(std::memory_order_relaxed) == guest_thread) return &a;
        for (auto& a : activity) {
            uint64_t free = 0;
            if (a.thread.compare_exchange_strong(free, guest_thread)) return &a;
        }
        for (auto& a : activity) {
            uint64_t ended = a.thread.load();
            if (a.inside.load() || a.service.load() != uint32_t(maxps4::PS4KernelService::thread_exit) ||
                !a.thread.compare_exchange_strong(ended, guest_thread)) continue;
            a.service = 0; a.returned = 0; a.caller = 0; a.clear_times();
            return &a;
        }
        return nullptr;
    }
    // PS4 identity (PS4Threads) of the guest thread on this host thread.
    static inline thread_local uint64_t guest_thread = 1;
    // Static TLS thread pointer of a child guest thread (0: the image's own).
    static inline thread_local uint64_t guest_tls = 0;
    // A new guest thread's progress, which its creator waits for (GuestThreads::
    // create): running guest code, then its first HLE call or its end, or that
    // FEX could not set it up.
    enum : int { thread_starting, thread_running, thread_arrived, thread_refused };
    static inline thread_local std::atomic<int>* arrival = nullptr;
    // The stop, for the report: when it was asked, when threads were told to
    // end, and how many ended at a call (the rest stop on a signal).
    std::atomic<uint64_t> stop_asked_ns {0}, stop_told_ns {0};
    std::atomic<uint32_t> stop_exits {0};
    uint64_t HandleSyscall(FEXCore::Core::CpuStateFrame* frame, FEXCore::HLE::SyscallArguments*) override {
        namespace x86 = FEXCore::X86State;
        auto& state = frame->State;
        auto& r = state.gregs;
        maxps4::PS4KernelService service{};
        const uint64_t rsp = r[x86::REG_RSP];
        int64_t result = maxps4::ps4::kernel_error(maxps4::ps4::nosys);
        if (!linker && image && kernel && memory && r[x86::REG_RAX] <= UINT32_MAX &&
            image->hle_gate(state.rip, static_cast<uint32_t>(r[x86::REG_RAX]))) {
            if (arrival) { arrival->store(thread_arrived); arrival = nullptr; }
            // Inside the call this thread counts as suspended at once (FEX
            // spilled its registers into State); see GuestControls.
            GuestControl* control = GuestControls::self;
            if (control) control->inside.store(true);
            // Orbis path: SYSCALL from a linker-synthesized trampoline. The token is
            // the service; arguments follow SysV (RCX already moved to R10). The
            // seventh (stack) argument is readable for general images only.
            // The posix_token bit selects the POSIX convention (errno, -1).
            const bool posix = (r[x86::REG_RAX] & maxps4::posix_token) != 0;
            const bool pthread = (r[x86::REG_RAX] & maxps4::pthread_token) != 0;
            const auto orbis = static_cast<maxps4::PS4KernelService>(
                r[x86::REG_RAX] & ~uint64_t{maxps4::posix_token | maxps4::pthread_token});
            // Admitted code builds pointers with RIP-relative LEA, i.e. rebased host
            // addresses. libkernel works on logical PS4 addresses and re-checks
            // permissions, so translate any argument that lies in the image arena.
            auto logical = [&](uint64_t value) {
                uint64_t guest = 0;
                return image->guest_address(value, guest) ? guest : value;
            };
            maxps4::PS4KernelCall call{logical(r[x86::REG_RDI]),logical(r[x86::REG_RSI]),
                logical(r[x86::REG_RDX]),logical(r[x86::REG_R10]),logical(r[x86::REG_R8]),
                logical(r[x86::REG_R9]),
                // A general image's stack is guest memory: stack arguments (the
                // seventh, at RSP+8 past the trampoline's return address) are
                // readable. Bounded images keep 0, which makes them fault.
                image->general() ? r[x86::REG_RSP] : 0};
            // Float arguments (libSceFont's scales): the low lane of XMM0-3.
            // FEX spilled every vector register before this SYSCALL; without
            // SVE256 (every iPhone) the low halves are the SSE array.
            for (int k = 0; k < 4; ++k)
                std::memcpy(&call.xmm[k], converged_xmm ? static_cast<const void*>(&state.xmm.avx.data[k][0])
                                                        : static_cast<const void*>(&state.xmm.sse.data[k][0]), sizeof(float));
            // POSIX pthread_* (see pthread_token): no name arguments, and an
            // absolute CLOCK_REALTIME deadline turned into the microseconds left.
            if (pthread) {
                using S = maxps4::PS4KernelService;
                if (orbis == S::mutex_init || orbis == S::cond_init || orbis == S::rwlock_init) call.rdx = 0;
                if (orbis == S::thread_create) call.r8 = 0;
                // pthread_timedjoin_np: no or an invalid deadline is EINVAL
                // (UINT64_MAX, see guest_thread_service).
                if (orbis == S::cond_timedwait || orbis == S::thread_timedjoin) {
                    uint8_t wire[16] {};
                    timespec now {};
                    ::clock_gettime(CLOCK_REALTIME, &now);
                    const uint64_t invalid = orbis == S::thread_timedjoin ? UINT64_MAX : 0;
                    if (!call.rdx || !memory->read(call.rdx, wire, sizeof(wire))) call.rdx = invalid;
                    else {
                        int64_t seconds = 0, nanoseconds = 0;
                        std::memcpy(&seconds, wire, 8); std::memcpy(&nanoseconds, wire + 8, 8);
                        if (orbis == S::thread_timedjoin) {
                            // At most 10^9 s ahead (and no overflow below).
                            if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1000000000) seconds = -1;
                            else seconds = std::min<int64_t>(seconds, int64_t(now.tv_sec) + 1000000000);
                        }
                        const int64_t left = (seconds - int64_t(now.tv_sec)) * 1000000 + (nanoseconds - int64_t(now.tv_nsec)) / 1000;
                        call.rdx = seconds < 0 ? invalid : uint64_t(std::max<int64_t>(left, 0));
                    }
                }
            }
            Activity* slot = activity_slot();
            if (slot) {
                // The thunk is reached by the import's JMP: [RSP] is the game's return address.
                uint64_t back = 0;
                if (!memory->read(logical(rsp), &back, sizeof(back))) back = 0;
                slot->service = static_cast<uint32_t>(orbis); slot->argument = call.rdi; slot->caller = logical(back);
                if (orbis == maxps4::PS4KernelService::usleep) {
                    const int saved[] = {x86::REG_RBX, x86::REG_RBP, x86::REG_R12, x86::REG_R13, x86::REG_R14, x86::REG_R15};
                    for (size_t k = 0; k < 6; ++k) slot->spin_registers[k].store(logical(r[saved[k]]), std::memory_order_relaxed);
                    slot->spin_registers[6].store(logical(rsp), std::memory_order_relaxed);
                }
                slot->since = now_ns(); slot->inside = true;
                if (!slot->first.load(std::memory_order_relaxed)) slot->first.store(slot->since.load(), std::memory_order_relaxed);
            }
            const uint64_t timed_from = timing && timing->enabled() ? now_ns() : 0;
            if (timed_from && (orbis == maxps4::PS4KernelService::video_submit ||
                               orbis == maxps4::PS4KernelService::gnm_submit_flip ||
                               orbis == maxps4::PS4KernelService::gnm_submit_flip_workload))
                timing->frame(timed_from);
            const uint32_t stub = static_cast<uint32_t>(orbis) - maxps4::missing_import_token;
            if (static_cast<uint32_t>(orbis) >= maxps4::missing_import_token) {
                if (missing_imports && stub < missing_imports->size()) {
                    if ((*missing_reported)[stub].fetch_add(1, std::memory_order_relaxed) == 0)
                        std::fprintf(stderr, "missing import %s\n", (*missing_imports)[stub].c_str());
                    result = 0;
                } else {
                    callback_error = -EPERM;
                }
            } else if (orbis == maxps4::PS4KernelService::tls_get_addr) {
                // __tls_get_addr(&tls_index{module, offset}): the guest may have changed
                // tls_index, so validate it now. The admitted next instruction reads
                // through RAX, so never return an invalid pointer: on failure return the
                // (mapped) TCB and fail the run once FEX returns.
                uint64_t index[2]{};
                const uint8_t* address = !memory->read(call.rdi,index,sizeof(index)) ? nullptr :
                    guest_tls ? image->tls_address(guest_tls,index[0],index[1]) :
                    image->tls_address(index[0],index[1]);
                if (!address) {
                    callback_error = -EFAULT;
                    address = guest_tls ? reinterpret_cast<const uint8_t*>(guest_tls) : image->thread_pointer_host();
                }
                result = static_cast<int64_t>(reinterpret_cast<uintptr_t>(address));
            } else if (orbis == maxps4::PS4KernelService::load_exec) {
                // sceSystemServiceLoadExec(path, argv): remember both, then end
                // the run as exit(0) does (the trampoline's HLT follows).
                char path[256] = {};
                std::string argument;
                (void)memory->read_cstring(call.rdi, path, sizeof(path));
                uint64_t argv0 = 0;
                if (call.rsi && memory->read(call.rsi, &argv0, sizeof(argv0)) && argv0) {
                    std::vector<char> text(4096, 0);
                    if (memory->read_cstring(argv0, text.data(), text.size())) argument = text.data();
                }
                std::string state = kernel ? "[MaxPS4] à la demande de relance, mémoire directe : " + kernel->direct_report() + "\n" : "";
                state += maxps4::read_game_watches(watches, [&](uint64_t at, void* out, size_t n) { return memory->read(at, out, n); });
                {
                    std::lock_guard<std::mutex> guard(exec_lock);
                    exec_requested = true; exec_path = path; exec_argument = std::move(argument); exec_state = std::move(state);
                }
                result = 0;
                bool first = false;
                if (exited.compare_exchange_strong(first, true)) exit_status = 0;
                if (threads) guest_thread_service(*threads,maxps4::PS4KernelService::process_exit,call);
            } else if (orbis == maxps4::PS4KernelService::process_exit || orbis == maxps4::PS4KernelService::abort_process) {
                // The entry's exit function: the status (EDI) becomes RAX, and the
                // HLT that follows this SYSCALL ends the calling thread. The first
                // exit sets the status; from a child thread it also ends the run.
                // exit() is the same; __stack_chk_fail and sceKernelDebugRaiseException
                // end the process with PS4Libkernel::abort_status.
                const bool abort = orbis == maxps4::PS4KernelService::abort_process;
                result = abort ? maxps4::PS4Libkernel::abort_status : static_cast<int32_t>(r[x86::REG_RDI]);
                bool first = false;
                if (exited.compare_exchange_strong(first, true)) exit_status = static_cast<int32_t>(result);
                if (threads) guest_thread_service(*threads,maxps4::PS4KernelService::process_exit,call);
            } else if (orbis == maxps4::PS4KernelService::thread_create ||
                       orbis == maxps4::PS4KernelService::thread_join ||
                       orbis == maxps4::PS4KernelService::thread_timedjoin ||
                       orbis == maxps4::PS4KernelService::np_thread_create ||
                       orbis == maxps4::PS4KernelService::thread_exit ||
                       orbis == maxps4::PS4KernelService::thread_detach) {
                // scePthreadExit's trampoline and the thread-return trampoline
                // both end with HLT after their SYSCALL.
                result = threads ? guest_thread_service(*threads,orbis,call) :
                    maxps4::ps4::kernel_error(maxps4::ps4::nosys);
            } else if (orbis == maxps4::PS4KernelService::thread_suspend) {
                result = GuestControls::suspend(call.rdi);
            } else if (orbis == maxps4::PS4KernelService::thread_resume) {
                result = GuestControls::resume(call.rdi);
            } else if (orbis == maxps4::PS4KernelService::thread_get_context) {
                result = GuestControls::context(call.rdi, call.rsi, *memory);
            } else if (maxps4::PS4Libkernel::changes_registers(orbis)) {
                // libSceFiber's switches (maxps4_ps4_fiber.h): the caller's
                // callee-saved registers and RSP (at the return address the
                // thunk's RET pops) are kept and the other side's loaded;
                // pthread_cleanup_pop points the RET at a handler. FEX
                // spilled every guest register before this SYSCALL and reloads
                // them from State after it. Identity-mapped images only: the
                // values are guest addresses there.
                if (!image->general()) {
                    result = maxps4::PS4Fibers::error_permission;
                } else {
                    maxps4::PS4FiberRegisters registers{r[x86::REG_RSP], r[x86::REG_RBX], r[x86::REG_RBP], r[x86::REG_R12],
                        r[x86::REG_R13], r[x86::REG_R14], r[x86::REG_R15], r[x86::REG_RDI], r[x86::REG_RSI]};
                    bool switched = false;
                    // An entry that returns ends its thread, as a thread entry does.
                    result = kernel->change_registers(orbis, call, guest_thread, registers, image->thread_return(), switched);
                    if (switched) {
                        r[x86::REG_RSP] = registers.rsp; r[x86::REG_RBX] = registers.rbx; r[x86::REG_RBP] = registers.rbp;
                        r[x86::REG_R12] = registers.r12; r[x86::REG_R13] = registers.r13; r[x86::REG_R14] = registers.r14;
                        r[x86::REG_R15] = registers.r15; r[x86::REG_RDI] = registers.rdi; r[x86::REG_RSI] = registers.rsi;
                    }
                }
            } else {
                result = kernel->invoke(orbis,call,guest_thread,posix);
            }
            if (pthread) result = maxps4::pthread_result(result);
            if (slot) {
                const uint64_t entered = slot->since.load(std::memory_order_relaxed), left = now_ns();
                slot->account(static_cast<uint32_t>(orbis), left - std::min(left, entered));
                slot->since = left; slot->inside = false; ++slot->returned;
            }
            if (timed_from) timing->record(static_cast<uint32_t>(orbis), now_ns() - timed_from);
            if (!frequent(orbis)) {
                RecentCall entry{static_cast<uint32_t>(orbis), guest_thread, call.rdi, call.rsi, call.rdx, call.rcx, result, {}, posix};
                if (orbis == maxps4::PS4KernelService::open || orbis == maxps4::PS4KernelService::stat ||
                    orbis == maxps4::PS4KernelService::load_exec)
                    (void)memory->read_cstring(call.rdi, entry.path, sizeof(entry.path));
                std::lock_guard<std::mutex> guard(recent_lock);
                recent[recent_next++ % recent.size()] = entry;
                if (error_result(result)) failed[failed_next++ % failed.size()] = entry;
                else if (orbis == maxps4::PS4KernelService::open) opened[opened_next++ % opened.size()] = entry;
            }
            ++calls;
            if (trace && (orbis == maxps4::PS4KernelService::open || orbis == maxps4::PS4KernelService::stat)) {
                char path[256] = {}; // Trace only: no longer zeroed on every HLE call.
                if (memory->read_cstring(call.rdi, path, sizeof(path))) std::fprintf(stderr, "hle path \"%s\"\n", path);
            }
            if (trace && static_cast<uint32_t>(orbis) < maxps4::missing_import_token)
                std::fprintf(stderr, "hle %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) = 0x%llx rsp 0x%llx -> 0x%llx\n",
                    service_name(orbis), (unsigned long long)call.rdi, (unsigned long long)call.rsi,
                    (unsigned long long)call.rdx, (unsigned long long)call.rcx, (unsigned long long)result,
                    (unsigned long long)rsp, (unsigned long long)r[x86::REG_RSP]);
            r[x86::REG_RAX] = static_cast<uint64_t>(result);
            state.rip += 2;
            // Leaving the call: a suspension that came meanwhile holds the
            // thread here (Dekker order with GuestControls::suspend: one of the
            // two sees the other).
            if (control) {
                control->inside.store(false);
                if (control->requested.load() > 0) GuestControls::park_here();
            }
            // A stop: waits now return at once, so a game loop around one spins
            // almost only in host code, where stop signals retry. FEX resumes after
            // the SYSCALL whatever State.rip says, and the thunk's next instruction
            // is RET: the return address becomes the thread's return trampoline,
            // whose own exit call ends it.
            if (threads && orbis != maxps4::PS4KernelService::thread_exit && orbis != maxps4::PS4KernelService::process_exit &&
                orbis != maxps4::PS4KernelService::load_exec &&
                orbis != maxps4::PS4KernelService::abort_process && guest_thread_ending(*threads)) {
                uint8_t back[8];
                const uint64_t exit_at = image->thread_return();
                std::memcpy(back, &exit_at, sizeof back);
                // The return address the RET takes: the caller's, or after a
                // fiber switch the side switched to.
                if (memory->write(r[x86::REG_RSP], back, sizeof back)) stop_exits.fetch_add(1, std::memory_order_relaxed);
            }
            return static_cast<uint64_t>(result);
        }
        if (!image || !linker || !kernel || !memory || r[x86::REG_RAX] > UINT32_MAX ||
            !linker->gate(*image,state.rip,static_cast<uint32_t>(r[x86::REG_RAX]),service)) {
            callback_error = -EPERM;
        } else if (rsp < private_stack || private_stack_size < 16 ||
                   rsp - private_stack > private_stack_size - 16 || (rsp & 7)) {
            callback_error = -EFAULT;
            result = maxps4::ps4::kernel_error(maxps4::ps4::fault);
        } else {
            // Never expose the rebased CPU RSP or CALL return pointer. Copy only
            // the seventh argument from the proven private CPU stack into a
            // logical guest frame consumed by existing sceKernelMmap.
            uint8_t argument[8];
            std::memcpy(argument,reinterpret_cast<const void*>(rsp+8),sizeof(argument));
            const uint64_t guest_rsp = linker->stack_top()-16;
            if (!memory->write(guest_rsp+8,argument,sizeof(argument))) {
                callback_error = -EFAULT;
                result = maxps4::ps4::kernel_error(maxps4::ps4::fault);
            } else {
                const maxps4::PS4KernelCall call{r[x86::REG_RDI],r[x86::REG_RSI],r[x86::REG_RDX],r[x86::REG_R10],
                    r[x86::REG_R8],r[x86::REG_R9],guest_rsp};
                result = kernel->invoke(service,call,1);
                ++calls;
            }
        }
        // OS_GENERIC spills/refills CPU registers, ignores the C++ return value
        // and resumes from State.rip. SYSCALL has already clobbered RCX/R11.
        r[x86::REG_RAX] = static_cast<uint64_t>(result);
        state.rip += 2;
        return static_cast<uint64_t>(result);
    }
    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
        FEXCore::Core::InternalThreadState*, uint64_t address) override {
        if (image) for (const auto& segment : image->segments()) {
            if (!(segment.permissions & 1)) continue;
            // FEX receives rebased host addresses only for the restricted
            // admitted program. Resolve executable ranges through the same
            // guest permission contract used by entry dispatch.
            maxps4::PS4GuestMemory memory(*image);
            const size_t executable_bytes = memory.contiguous(
                segment.address, segment.file_size, 5);
            if (!executable_bytes) continue;
            // The executable file extent must be entirely backed by a
            // permission-checked segment. Never advertise a truncated range
            // to FEX as though the complete code extent were mapped.
            if (executable_bytes != segment.file_size) continue;
            const auto* pointer = image->translate(segment.address, executable_bytes, 5);
            if (!pointer) continue;
            const auto begin = reinterpret_cast<uintptr_t>(pointer);
            if (address >= begin && address - begin < executable_bytes) {
                // Verify the exact requested instruction address in the PS4
                // logical address domain, not only the segment's first byte.
                const uint64_t displacement = address - begin;
                if (displacement > UINT64_MAX - segment.address) continue;
                const uint64_t guest_address = segment.address + displacement;
                if (memory.contiguous(guest_address, 1, 5) != 1) continue;
                return {begin, executable_bytes, false};
            }
        }
        return {0, 0, false};
    }
    std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
        FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt; // Anonymous mapping has no executable file section.
    }
};
class Mapping final {
public:
    Mapping(size_t bytes, int protection) : size(bytes), address(
        ::mmap(nullptr, bytes, protection, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) {}
    ~Mapping() {
        if (address != MAP_FAILED && ::munmap(address, size) != 0) {
            std::fprintf(stderr, "FEX probe mapping cleanup failed: errno=%d\n", errno);
            std::abort();
        }
    }
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    size_t size;
    void* address;
};
// #296 diagnostics (H2: in-place JIT buffer reuse during ExitFunctionLink).
// A pass-through wrapper around FEX's ExitFunctionLink, installed per thread in
// CpuStateFrame::Pointers.ExitFunctionLink. It never changes the arguments,
// the call or the result; see maxps4_exit_link_trace.h.
namespace exit_link_diag {
maxps4::ExitLinkCalls trace;
std::atomic<uint64_t> original {0};
// Readability probe for the post-call read (on non-iOS hosts the old code
// buffer may be released by then): write() of one byte from the address to a
// non-blocking pipe fails with EFAULT instead of faulting. Created once.
std::atomic<int> probe_read {-1}, probe_write {-1};
void open_probe() {
    if (probe_write.load(std::memory_order_acquire) >= 0) return;
    int fds[2];
    if (::pipe(fds) != 0) return;
    for (int fd : fds) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    int expected = -1;
    if (probe_write.compare_exchange_strong(expected, fds[1])) probe_read.store(fds[0], std::memory_order_release);
    else { ::close(fds[0]); ::close(fds[1]); }
}
bool readable(uint64_t at, size_t len) {
    const int w = probe_write.load(std::memory_order_acquire), r = probe_read.load(std::memory_order_acquire);
    if (w < 0 || r < 0) return false;
    const int saved = errno;
    bool ok = true;
    for (uint64_t p = at & ~uint64_t(0xfff); ok && p < at + len; p += 0x1000) {
        char c;
        ok = ::write(w, reinterpret_cast<const void*>(p < at ? at : p), 1) == 1;
        if (ok) (void)::read(r, &c, 1);
    }
    errno = saved;
    return ok;
}
using LinkFn = uintptr_t (*)(FEXCore::Core::CpuStateFrame*, void*);
uintptr_t wrapper(FEXCore::Core::CpuStateFrame* frame, void* record) {
    const auto call = reinterpret_cast<LinkFn>(original.load(std::memory_order_acquire));
    const uint64_t rec = reinterpret_cast<uint64_t>(record);
    // The thunk is the code that just called us: mapped and readable.
    maxps4::JumpThunk before;
    std::memcpy(&before, reinterpret_cast<const void*>(rec - 0x10), sizeof before);
    maxps4::ExitLinkCall c;
    c.record = rec; c.guest_rip = before.guest_rip;
    c.sequence = trace.calls.fetch_add(1, std::memory_order_relaxed) + 1;
    c.overwrites_before = trace.overwrites.load(std::memory_order_relaxed);
    const uintptr_t result = call(frame, record);
    c.result = result;
    if (!result) trace.zero_results.fetch_add(1, std::memory_order_relaxed);
    if (readable(rec - 0x10, sizeof(maxps4::JumpThunk))) {
        std::memcpy(&c.after, reinterpret_cast<const void*>(rec - 0x10), sizeof c.after);
        c.state = maxps4::classify_link_record(before, c.after);
        if (c.state == maxps4::LinkRecordState::overwritten) trace.overwrites.fetch_add(1, std::memory_order_relaxed);
    } else {
        trace.unreadable.fetch_add(1, std::memory_order_relaxed);
    }
    c.overwrites_after = trace.overwrites.load(std::memory_order_relaxed);
    if (auto* slot = trace.claim(reinterpret_cast<uint64_t>(frame->Thread))) maxps4::ExitLinkCalls::store(*slot, c);
    return result;
}
// Same function for every thread; installed only over FEX's own value, and
// only when the trace is enabled (maxps4::exit_link_trace_enabled). Returns
// whether this thread is traced.
bool install(FEXCore::Core::InternalThreadState* thread) {
    if (!maxps4::exit_link_trace_enabled().load(std::memory_order_relaxed)) return false;
    open_probe();
    auto& slot = thread->CurrentFrame->Pointers.ExitFunctionLink;
    const uint64_t self = reinterpret_cast<uint64_t>(&wrapper);
    if (!slot) return false;
    if (slot == self) return true;
    uint64_t expected = 0;
    original.compare_exchange_strong(expected, slot, std::memory_order_acq_rel);
    if (original.load(std::memory_order_acquire) != slot) return false;
    slot = self;
    return true;
}
} // namespace exit_link_diag
// Guest fault containment for one ExecuteThread on an ARM64 host. A SIGSEGV,
// SIGBUS, SIGILL or SIGTRAP raised by this thread's JIT code (or by the
// dispatcher's guest-signal stubs) ends the run: the host stack is reset to
// the dispatcher frame and the PC moved to FEX's thread-stop handler, so
// ExecuteThread returns normally. Any other fault, including one inside FEX
// or HLE C++ code, chains to the previous handler. Under the VIXL simulator
// the JIT code is interpreted by C++, so nothing is contained there.
// Time limit: after `limit_ms`, a watchdog sends SIGURG to the executing thread
// every millisecond until it is stopped the same way, from JIT or dispatcher
// code (signal SIGURG). While the thread is in FEX or HLE C++ code the signal
// chains (SIGURG is ignored by default) and the next one retries. `expire`
// runs once when the limit elapses (it wakes HLE waits such as a join).
// A child guest thread's guard has `install` false: the main run's guard owns
// the process handlers for the whole run, this one only routes its thread.
class GuestFaultGuard final {
public:
    static constexpr bool available =
#if (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
        true;
#else
        false;
#endif
    GuestFaultGuard(FEXCore::Context::Context* context, FEXCore::Core::InternalThreadState* thread,
                    const FEXCore::SignalDelegatorConfig& config, uint32_t limit_ms,
                    bool install = true, std::function<void()> expire = {},
                    const std::atomic<bool>* cancelled = nullptr,
                    std::function<bool(uint64_t,size_t,uint32_t)> memory_access = {})
        : context(context), thread(thread), config(config), memory_access(std::move(memory_access)) {
        if (!available) return;
        active = this;
        if (!install) return;
        // Where an uncontained fault is recorded before the app dies (#296).
        if (const char* home = std::getenv("HOME")) {
            std::string documents = std::string(home) + "/Documents";
            maxps4::FatalFaultLog::set_path(documents.c_str());
        }
        struct sigaction action {};
        action.sa_sigaction = handle;
        action.sa_flags = SA_SIGINFO;
        sigemptyset(&action.sa_mask);
        for (; installed < signals.size(); ++installed)
            if (::sigaction(signals[installed], &action, &previous[installed]) != 0) break;
        if ((limit_ms || cancelled) && installed == signals.size()) {
            const pthread_t target = ::pthread_self();
            watchdog = std::thread([this, target, limit_ms, cancelled, expire = std::move(expire)] {
                std::unique_lock lock(watch_lock);
                const auto start = std::chrono::steady_clock::now();
                while (!finished && !(cancelled && cancelled->load()) &&
                       (!limit_ms || std::chrono::steady_clock::now() - start < std::chrono::milliseconds(limit_ms)))
                    watch.wait_for(lock, std::chrono::milliseconds(10), [this] { return finished; });
                if (finished) return;
                if (expire) expire();
                while (!finished && !signal.load()) {
                    ::pthread_kill(target, SIGURG);
                    watch.wait_for(lock, std::chrono::milliseconds(1), [this] { return finished; });
                }
            });
        }
    }
    ~GuestFaultGuard() {
        if (watchdog.joinable()) {
            { std::lock_guard lock(watch_lock); finished = true; }
            watch.notify_all();
            watchdog.join();
        }
        active = nullptr;
        while (installed) {
            --installed;
            if (::sigaction(signals[installed], &previous[installed], nullptr) != 0) std::abort();
        }
    }
    GuestFaultGuard(const GuestFaultGuard&) = delete;
    GuestFaultGuard& operator=(const GuestFaultGuard&) = delete;
    std::atomic<int> signal {0};
    int32_t code = 0;
    uint64_t address = 0;
    // The host side of a guest fault: PC, LR, whether in JIT code, and then
    // the guest RIP that host PC belongs to (0 when not in JIT code).
    uint64_t fault_pc = 0, fault_lr = 0, fault_rip = 0;
    bool fault_in_jit = false;
    uint64_t fault_esr = 0, fault_far = 0, fault_x[29] {};
    uint32_t fault_words[8] {}; // PC - 16 .. PC + 16.
    bool fault_words_read = false;
    std::string host_detail() const {
        if (!fault_pc) return {};
        std::string out;
        char line[160];
        std::snprintf(line, sizeof line, "[MaxPS4] faute ARM : ESR 0x%llx · FAR 0x%llx · instructions (PC-16..PC+12)",
                      (unsigned long long)fault_esr, (unsigned long long)fault_far);
        out += line;
        if (fault_words_read)
            for (int i = 0; i < 8; ++i) { std::snprintf(line, sizeof line, i == 4 ? " [%08x]" : " %08x", fault_words[i]); out += line; }
        else out += " illisibles";
        out += "\n[MaxPS4] registres ARM :";
        for (int i = 0; i < 29; ++i) { std::snprintf(line, sizeof line, " x%d=%llx", i, (unsigned long long)fault_x[i]); out += line; }
        return out + "\n";
    }
    void describe(maxps4_fex_guest_fault& out) const {
        if (!fault_pc) return;
        out.host_pc = fault_pc; out.host_lr = fault_lr; out.exact_rip = fault_rip;
        out.host_where = fault_in_jit ? 1 : 2;
    }
    // maxps4_fex_engine_sample_main_thread: the next SIGURG seen while
    // `sample_request` is set records where the guarded thread is, then
    // lets it run on. `where`: 1 JIT code, 2 FEX dispatcher, 3 other host code.
    struct Sample { uint64_t pc = 0, lr = 0, rip = 0; uint32_t where = 0; };
    std::atomic<bool> sample_request {false};
    std::atomic<uint32_t> sample_sequence {0};
    Sample sample {};
    const pthread_t host = ::pthread_self();
    // For a sample taken from outside the thread. in_jit and guest_rip take
    // the JIT pool lock: never call them while the thread is suspended, and in
    // its signal handler only when it is not inside that lock (maxps4_jit_held).
    uint64_t stored_rip() const { return thread->CurrentFrame->State.rip; }
    bool in_dispatcher(uint64_t pc) const { return pc >= config.DispatcherBegin && pc < config.DispatcherEnd; }
    bool in_jit(uint64_t pc) const { return context->IsAddressInCodeBuffer(thread, pc); }
    uint64_t guest_rip(uint64_t pc) const { return context->RestoreRIPFromHostPC(thread, pc); }
    // macOS: FEX's code buffers are per-thread views of one shared cache.
    // When a thread fills the buffer it moves to a new one, and the shared
    // lookup cache sends threads still on the old buffer into blocks of the
    // new one, which their own IsAddressInCodeBuffer does not know: an
    // unaligned guest access there was treated as a host crash (Sleeping
    // Dogs on a Mac, 4 s in). Any MAP_JIT memory is FEX code here: only JIT
    // memory can be written and executed (system images are never writable).
    // mach_vm_region is a plain Mach call, safe in a signal handler.
    static bool in_jit_memory(uint64_t pc) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
        mach_vm_address_t address = pc;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t region {};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                           reinterpret_cast<vm_region_info_t>(&region), &count, &object) != KERN_SUCCESS) return false;
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        return address <= pc && pc - address < size
            && (region.protection & VM_PROT_EXECUTE)
            && (region.max_protection & (VM_PROT_WRITE | VM_PROT_EXECUTE)) == (VM_PROT_WRITE | VM_PROT_EXECUTE);
#else
        (void)pc;
        return false;
#endif
    }
private:
    struct AlignmentAccess { uint64_t address; size_t bytes; uint32_t permissions; };
    // Operand forms recognized by the pinned FEX unaligned handler. Include
    // its ordinary-load/store backpatch forms for concurrent repair races.
    static std::optional<AlignmentAccess> alignment_access(uint32_t i,const std::array<uint64_t,32>& gprs) {
        size_t bytes=size_t{1}<<(i>>30);
        uint32_t permissions=6; int64_t offset=0;
        const auto is=[i](uint32_t mask,uint32_t opcode) { return (i&mask)==opcode; };
        if (is(0xbfe0fc00,0x0860fc00) || is(0xbfff8000,0x887f8000) || is(0xbfe08000,0x88208000))
            bytes=(i&(1u<<30)) ? 16 : 8; // CASPAL / exclusive pair (read-modify-write)
        else if (is(0x3ffffc00,0x08dffc00) || is(0x3ffffc00,0x38bfc000)) permissions=4; // LDAR / LDAPR
        else if (is(0x3ffffc00,0x089ffc00)) permissions=2; // STLR
        else if (is(0x3fe00c00,0x19400000) || is(0x3fe00c00,0x19000000) ||
                 is(0x3be00c00,0x38400000) || is(0x3be00c00,0x38000000)) {
            permissions=(i&(1u<<22)) ? 4 : 2; // LDAPUR / STLUR / patched LDUR / STUR
            offset=(i>>12)&0x1ff; if (offset&0x100) offset-=512;
        } else if (is(0x3ffffc00,0x387f6800) || is(0x3ffffc00,0x383f6800))
            permissions=(i&(1u<<22)) ? 4 : 2; // patched LDR / STR, register offset XZR
        else if (!(is(0x3fe0fc00,0x08e0fc00) || is(0x3b200c00,0x38200000) ||
                   is(0x3ffffc00,0x085ffc00) || is(0x3fe0fc00,0x0800fc00))) return std::nullopt;
        return AlignmentAccess{gprs[(i>>5)&31]+offset,bytes,permissions};
    }
    static constexpr std::array<int, 5> signals {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGURG};
    static inline std::array<struct sigaction, 5> previous {};
    static inline thread_local GuestFaultGuard* active = nullptr;
    static void handle(int number, siginfo_t* info, void* raw) {
#if (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
        auto* machine = static_cast<ucontext_t*>(raw);
#if defined(__APPLE__)
        auto& pc = machine->uc_mcontext->__ss.__pc;
        auto& sp = machine->uc_mcontext->__ss.__sp;
#else
        auto& pc = machine->uc_mcontext.pc;
        auto& sp = machine->uc_mcontext.sp;
#endif
        auto* guard = active;
        // A suspension (GuestControls): stopped in JIT code, the thread waits
        // here with its guest registers read from FEX's static allocation
        // (x64::SRA in Arm64Emitter.cpp at the pinned revision: RAX x4, RCX
        // x7, RDX x5, RBX x6, RSP x8 ... R13 x17, R14 x19, R15 x29); elsewhere
        // it waits at the end of its next HLE call. Never a stop while a
        // suspension holds it.
        if (number == SIGURG) {
            GuestControl* control = GuestControls::self;
            int sent = 0; // a suspension's signal (stops set `released` first)
            if (control && !GuestControls::released.load()) {
                sent = control->kicks.load();
                while (sent > 0 && !control->kicks.compare_exchange_weak(sent, sent - 1)) {}
            }
            if (control && control->requested.load() > 0 && !control->parked.load() && !GuestControls::released.load()) {
                if (guard && !maxps4_jit_held() && guard->context->IsAddressInCodeBuffer(guard->thread, pc)) {
                    static constexpr int host_of[16] = {4, 7, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 19, 29};
                    for (int k = 0; k < 16; ++k) {
#if defined(__APPLE__)
                        control->gregs[k] = host_of[k] == 29 ? machine->uc_mcontext->__ss.__fp : machine->uc_mcontext->__ss.__x[host_of[k]];
#else
                        control->gregs[k] = machine->uc_mcontext.regs[host_of[k]];
#endif
                    }
                    control->rip = guard->context->RestoreRIPFromHostPC(guard->thread, pc);
                    control->captured.store(true, std::memory_order_release);
                    control->parked.store(1);
                    while (control->requested.load() > 0 && !GuestControls::released.load()) {
                        timespec pause {0, 200000};
                        ::nanosleep(&pause, nullptr);
                    }
                    control->parked.store(0);
                }
                return;
            }
            // A late one (the thread was resumed, or waits in an HLE call):
            // nothing to do, unless a sample asked for this signal too.
            if (sent > 0 && !(guard && guard->sample_request.load())) return;
        }
        if (number == SIGURG && guard && guard->sample_request.exchange(false)) {
            // Inside the JIT pool lock the thread runs host code; asking FEX
            // would wait for that lock on this very thread.
            const bool jit = !maxps4_jit_held() && guard->context->IsAddressInCodeBuffer(guard->thread, pc);
            const bool dispatcher = pc >= guard->config.DispatcherBegin && pc < guard->config.DispatcherEnd;
#if defined(__APPLE__)
            guard->sample.lr = machine->uc_mcontext->__ss.__lr;
#else
            guard->sample.lr = machine->uc_mcontext.regs[30];
#endif
            guard->sample.pc = pc;
            guard->sample.where = jit ? 1 : dispatcher ? 2 : 3;
            // Outside JIT code, the guest position FEX last stored (block granularity).
            guard->sample.rip = jit ? guard->context->RestoreRIPFromHostPC(guard->thread, pc) :
                guard->thread->CurrentFrame->State.rip;
            guard->sample_sequence.fetch_add(1, std::memory_order_release);
            return;
        }
        if (guard && !guard->signal.load()) {
            const bool in_jit = !maxps4_jit_held() && guard->context->IsAddressInCodeBuffer(guard->thread, pc);
            // x86 permits unaligned accesses. ARM64 TSO loads/stores and locked
            // operations can raise BUS_ADRALN for otherwise valid guest memory.
            // This frontend must route those faults to FEX before containing
            // actual guest faults, as the upstream Linux signal frontend does.
            if (number == SIGBUS && info->si_code == BUS_ADRALN && (in_jit || GuestFaultGuard::in_jit_memory(pc))) {
                std::array<uint64_t,32> gprs{};
#if defined(__APPLE__)
                auto& saved = machine->uc_mcontext->__ss;
                std::copy(std::begin(saved.__x),std::end(saved.__x),gprs.begin());
                gprs[29]=saved.__fp; gprs[30]=saved.__lr; gprs[31]=saved.__sp;
#else
                auto& saved = machine->uc_mcontext;
                std::copy(std::begin(saved.regs),std::end(saved.regs),gprs.begin());
                gprs[31]=saved.sp;
#endif
                // FEX may backpatch a TSO access with ordered loads/stores.
                // iOS uses distinct RW/RX aliases: patch RW, resume RX, and
                // invalidate the executable alias as well as FEX's RW flush.
                auto* writable=FEXCore::Allocator::GetWritableAddress(reinterpret_cast<void*>(pc));
                const auto access=alignment_access(*static_cast<const uint32_t*>(writable),gprs);
                std::optional<int32_t> repaired;
                // Darwin may report BUS_ADRALN for protected memory too. Never
                // emulate an atomic access or retry a patched store unless the
                // entire guest operand has the required read/write permission.
                if (access && guard->memory_access && guard->memory_access(access->address,access->bytes,access->permissions)) {
#if defined(__APPLE__)
                    FEXCore::Allocator::ScopedJITWriteProtect jit_write;
#endif
                    repaired=FEXCore::ArchHelpers::Arm64::HandleUnalignedAccess(guard->thread,
                        FEXCore::ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier,
                        reinterpret_cast<uintptr_t>(writable),gprs.data());
                }
                if (repaired) {
#if defined(__APPLE__)
                    std::copy_n(gprs.begin(),29,std::begin(saved.__x));
                    saved.__fp=gprs[29]; saved.__lr=gprs[30]; saved.__sp=gprs[31];
#else
                    std::copy_n(gprs.begin(),31,std::begin(saved.regs));
                    saved.sp=gprs[31];
#endif
                    if (reinterpret_cast<uintptr_t>(writable)!=pc) {
#if defined(__APPLE__)
                        sys_icache_invalidate(reinterpret_cast<void*>(pc-4),12);
#else
                        __builtin___clear_cache(reinterpret_cast<char*>(pc)-4,reinterpret_cast<char*>(pc)+8);
#endif
                    }
                    pc+=*repaired;
                    alignment_repairs.fetch_add(1, std::memory_order_relaxed);
                    last_repair_pc.store(pc, std::memory_order_relaxed);
                    return;
                }
            }
            // JIT code keeps guest registers in host registers: spill them first.
            // The dispatcher's guest-signal stubs have already spilled.
            uint64_t stop = 0;
            if (in_jit)
                stop = guard->config.ThreadStopHandlerAddressSpillSRA;
            else if (pc >= guard->config.DispatcherBegin && pc < guard->config.DispatcherEnd)
                stop = guard->config.ThreadStopHandlerAddress;
            // #296: the dispatcher branched to a null block (`br x0` after
            // CompileBlock returned 0 for a guest block FEX cannot compile).
            // A guest fault at the RIP FEX stored, not a host crash. The static
            // registers were refilled after the call: spill them on the way out.
            uint64_t lr = 0;
#if defined(__APPLE__)
            lr = machine->uc_mcontext->__ss.__lr;
#else
            lr = machine->uc_mcontext.regs[30];
#endif
#if __has_feature(ptrauth_calls)
            lr = uint64_t(reinterpret_cast<uintptr_t>(ptrauth_strip(reinterpret_cast<void*>(lr), ptrauth_key_return_address)));
#endif
            if (!stop && maxps4::uncompilable_dispatch(number, pc, lr, guard->config.DispatcherBegin, guard->config.DispatcherEnd)) {
                const uint64_t rip = guard->thread->CurrentFrame->State.rip;
                maxps4::FatalFault record;
                record.signal = SIGILL; record.code = maxps4::uncompilable_guest_block;
                record.address = rip; record.pc = pc; record.lr = lr; record.sp = sp;
                record.pc_where = maxps4::FatalFault::other; record.lr_where = maxps4::FatalFault::dispatcher;
                record.guest_thread_known = true;
                record.guest_thread = ProbeAddressSpace::guest_thread;
                record.guest_rip = rip;
                record.contained = true;
                // Guest bytes, read only through the permission-checked guest view.
                auto read_guest = [guard](uint64_t at, uint8_t* out, uint8_t& count) {
                    for (uint8_t n = 16; n; n /= 2)
                        if (guard->memory_access && guard->memory_access(at, n, 4)) {
                            std::memcpy(out, reinterpret_cast<const void*>(at), n);
                            count = n;
                            return;
                        }
                };
                read_guest(rip, record.bytes, record.byte_count);
                // Which call returned 0 (dispatcher code is readable).
                record.dispatch_known = lr - 4 >= guard->config.DispatcherBegin;
                if (record.dispatch_known) record.lr_insn = *reinterpret_cast<const uint32_t*>(lr - 4);
                const auto call = maxps4::dispatch_call(record.lr_insn);
                record.dispatch = static_cast<uint8_t>(call);
                // ExitFunctionLink compiled Record->GuestRIP, not State.rip. For a
                // direct CALL, the top call-ret entry's host return PC follows the
                // `bl` to the jump thunk; the thunk holds the target. Every step is
                // validated (stack bounds, JIT ranges, thunk shape, CallerOffset).
                // Host reads outside known-mapped memory are probed first: write()
                // from an unreadable page fails with EFAULT instead of faulting
                // (async-signal-safe). One byte per 4 KiB page.
                const int saved_errno = errno;
                int probe[2] = {-1, -1};
                const bool can_probe = ::pipe(probe) == 0;
                auto readable = [&](uint64_t at, uint64_t len) {
                    if (!can_probe || !len) return false;
                    for (uint64_t p = at & ~uint64_t(0xfff); p < at + len; p += 0x1000) {
                        const uint64_t q = p < at ? at : p;
                        char c;
                        if (::write(probe[1], reinterpret_cast<const void*>(q), 1) != 1) return false;
                        if (::read(probe[0], &c, 1) != 1) return false;
                    }
                    return true;
                };
                auto* thread = guard->thread;
                const uint64_t callret = thread->CurrentFrame->State.callret_sp;
                const uint64_t base = reinterpret_cast<uint64_t>(thread->CallRetStackBase);
                const uint64_t size = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
                if (base && callret >= base && callret - base <= size - 16 && !(callret & 7) && readable(callret, 16)) {
                    uint64_t entry[2];
                    std::memcpy(entry, reinterpret_cast<const void*>(callret), sizeof entry);
                    record.callret_known = true;
                    record.callret_rip = entry[0]; record.callret_host = entry[1];
                    record.exit_link_trace = maxps4::ExitLinkTrace::callret_entry;
                    const uint64_t site = entry[1] - 4;
                    if (entry[1] >= 4 && !maxps4_jit_held() &&
                        guard->context->IsAddressInCodeBuffer(thread, site)) {
                        record.exit_link_trace = maxps4::ExitLinkTrace::return_site_jit;
                    }
                    if (record.exit_link_trace == maxps4::ExitLinkTrace::return_site_jit && !readable(site, 4))
                        record.exit_link_trace = maxps4::ExitLinkTrace::unreadable;
                    if (record.exit_link_trace == maxps4::ExitLinkTrace::return_site_jit) {
                        const uint32_t previous = *reinterpret_cast<const uint32_t*>(site);
                        record.callret_previous_instruction = previous;
                        uint64_t thunk = 0;
                        if (maxps4::bl_target(site, previous, thunk)) {
                            record.exit_link_trace = maxps4::ExitLinkTrace::direct_bl;
                            if (!(thunk & 7) && guard->context->IsAddressInCodeBuffer(thread, thunk) &&
                                guard->context->IsAddressInCodeBuffer(thread, thunk + sizeof(maxps4::JumpThunk) - 1)) {
                                record.exit_link_trace = maxps4::ExitLinkTrace::thunk_in_jit;
                            }
                            if (record.exit_link_trace == maxps4::ExitLinkTrace::thunk_in_jit && !readable(thunk, sizeof(maxps4::JumpThunk)))
                                record.exit_link_trace = maxps4::ExitLinkTrace::unreadable;
                            if (record.exit_link_trace == maxps4::ExitLinkTrace::thunk_in_jit) {
                                maxps4::JumpThunk t;
                                std::memcpy(&t, reinterpret_cast<const void*>(thunk), sizeof t);
                                if (maxps4::jump_thunk_record(t, thunk, site)) {
                                    record.exit_link_trace = maxps4::ExitLinkTrace::validated;
                                    record.link_known = true;
                                    record.link_rip = t.guest_rip; record.link_host = t.host_code;
                                    read_guest(t.guest_rip, record.link_bytes, record.link_byte_count);
                                }
                            }
                        }
                    }
                }
                // A JMP/Jcc (or a CALL below an older call-ret entry) leaves no
                // pointer to its thunk. ExitFunctionLink still marked it: the
                // thunk now starts `ldr x0, #0x10` with HostCode 0. Scan the code
                // buffer that holds a known JIT address (the call-ret host PC);
                // its bounds are found page by page with IsAddressInCodeBuffer.
                // Fallback anchor: a host block from FEX's L1 lookup cache
                // ({HostCode, GuestCode} pairs, at least MIN_L1_ENTRIES = 8192).
                uint64_t anchor_code = 0;
                if (call == maxps4::DispatchCall::exit_link && !record.link_known && !maxps4_jit_held()) {
                    if (record.callret_known && guard->context->IsAddressInCodeBuffer(thread, record.callret_host))
                        anchor_code = record.callret_host;
                    else if (const uint64_t l1 = thread->CurrentFrame->State.L1Pointer; l1 && readable(l1, 8192 * 16))
                        for (size_t i = 0; i < 8192 && !anchor_code; ++i) {
                            const uint64_t host = reinterpret_cast<const uint64_t*>(l1)[2 * i];
                            if (host && guard->context->IsAddressInCodeBuffer(thread, host)) anchor_code = host;
                        }
                }
                if (anchor_code) {
                    constexpr uint64_t step = 0x4000, limit = uint64_t(1) << 30;
                    const uint64_t anchor = anchor_code & ~(step - 1);
                    record.scan_anchor = anchor_code;
                    uint64_t lo = anchor, hi = anchor + step;
                    while (anchor - lo < limit && lo >= step && guard->context->IsAddressInCodeBuffer(thread, lo - step)) lo -= step;
                    while (hi - anchor < limit && guard->context->IsAddressInCodeBuffer(thread, hi)) hi += step;
                    record.scan_begin = lo;
                    record.scan_end = hi;
                    // Scan each run of readable pages (a code buffer may hold
                    // reserved, unreadable pages).
                    maxps4::NullLinkScan scan;
                    for (uint64_t run = lo; run < hi;) {
                        if (!readable(run, 0x1000)) { run += 0x1000; continue; }
                        uint64_t end = run + 0x1000;
                        while (end < hi && readable(end, 0x1000)) end += 0x1000;
                        record.scan_pages += static_cast<uint32_t>((end - run) / 0x1000);
                        const auto part = maxps4::scan_null_links(run, end);
                        if (part.count && !scan.count) scan = part; else scan.count += part.count;
                        run = end;
                    }
                    record.scan_known = true;
                    record.null_links = scan.count;
                    if (scan.count) {
                        record.null_link_caller = scan.caller;
                        record.null_link_call = scan.call;
                        record.link_known = true;
                        record.link_rip = scan.guest_rip; record.link_host = 0;
                        read_guest(scan.guest_rip, record.link_bytes, record.link_byte_count);
                    }
                }
                // H2/H3: this thread's last ExitFunctionLink as the wrapper saw it.
                // The slot is written only by this thread, so the copy is consistent.
                // Only for a traced thread (opt-in): an untraced fault line has
                // no efl-* field at all, not stale counters of earlier threads.
                if (const auto* slot = exit_link_diag::trace.find(reinterpret_cast<uint64_t>(thread))) {
                    auto& t = exit_link_diag::trace;
                    record.efl_calls = t.calls.load(std::memory_order_relaxed);
                    record.efl_zero = t.zero_results.load(std::memory_order_relaxed);
                    record.efl_overwrites = t.overwrites.load(std::memory_order_relaxed);
                    record.efl_unreadable = t.unreadable.load(std::memory_order_relaxed);
                    maxps4::ExitLinkCall c;
                    if (maxps4::ExitLinkCalls::load(*slot, c)) {
                        record.efl_known = true;
                        record.efl_seq = c.sequence; record.efl_rip = c.guest_rip;
                        record.efl_result = c.result; record.efl_record = c.record;
                        record.efl_state = static_cast<uint8_t>(c.state);
                        record.efl_overwrites_before = c.overwrites_before;
                        record.efl_overwrites_after = c.overwrites_after;
                        // Changed between the call's return and this fault (H3)?
                        if (c.state != maxps4::LinkRecordState::unknown && c.record >= 0x10 &&
                            readable(c.record - 0x10, sizeof(maxps4::JumpThunk))) {
                            maxps4::JumpThunk now;
                            std::memcpy(&now, reinterpret_cast<const void*>(c.record - 0x10), sizeof now);
                            record.efl_now = static_cast<uint8_t>(maxps4::classify_link_record(c.after, now));
                        }
                    }
                }
                // Which branch reached pc=0: the dispatcher's `br x0`, or a JIT
                // inline RET / L1 lookup that matched a {0,0} entry
                // (maxps4_indirect_zero_trace.h). Register roles: FEX f2b679f.
                // Reads only: context registers; this thread's call-ret stack
                // and L1 slot 0 (bounds-checked, then probed); the guest stack
                // through the permission-checked guest view. Anything not read
                // safely stays "na".
                {
                    auto& t = record.indirect;
#if defined(__APPLE__)
                    const auto& ss = machine->uc_mcontext->__ss;
                    t.x0 = ss.__x[0]; t.x1 = ss.__x[1]; t.x8 = ss.__x[8]; t.x25 = ss.__x[25]; t.x28 = ss.__x[28];
#else
                    const auto& regs = machine->uc_mcontext.regs;
                    t.x0 = regs[0]; t.x1 = regs[1]; t.x8 = regs[8]; t.x25 = regs[25]; t.x28 = regs[28];
#endif
                    t.known = true;
                    t.frame = reinterpret_cast<uint64_t>(thread->CurrentFrame);
                    t.state_callret_sp = callret;
                    // The entry a RET just popped: x25 - 0x10, inside the stack.
                    if (t.state_ok() && base && t.x25 >= base + 16 && t.x25 - base <= size && !(t.x25 & 7) &&
                        readable(t.x25 - 16, 16)) {
                        uint64_t e[2];
                        std::memcpy(e, reinterpret_cast<const void*>(t.x25 - 16), sizeof e);
                        t.popped_known = true; t.popped_guest = e[0]; t.popped_host = e[1];
                    }
                    // L1 slot 0, the only slot guest RIP 0 maps to.
                    if (t.state_ok()) {
                        const uint64_t l1 = thread->CurrentFrame->State.L1Pointer;
                        if (l1 && !(l1 & 7) && readable(l1, 16)) {
                            uint64_t e[2];
                            std::memcpy(e, reinterpret_cast<const void*>(l1), sizeof e);
                            t.l1_known = true; t.l1_host = e[0]; t.l1_guest = e[1];
                        }
                    }
                    // Guest return slot a RET popped (RSP already advanced): the
                    // guest view must permit it AND the host page must be readable
                    // (read_guest's direct access, plus the probe).
                    if (t.state_ok() && t.x8 >= 8 && !(t.x8 & 7) && guard->memory_access &&
                        guard->memory_access(t.x8 - 8, 8, 4) && readable(t.x8 - 8, 8)) {
                        std::memcpy(&t.rsp_slot, reinterpret_cast<const void*>(t.x8 - 8), 8);
                        t.rsp_slot_known = true;
                    }
                    maxps4::classify_indirect(t, record.efl_known, record.efl_result != 0);
                }
                if (can_probe) { ::close(probe[0]); ::close(probe[1]); }
                errno = saved_errno;
                // The failing RIP: the linked target when the thunk proves it.
                const uint64_t failed = call == maxps4::DispatchCall::exit_link && record.link_known && !record.link_host
                    ? record.link_rip : rip;
                record.address = failed;
                maxps4::FatalFaultLog::append(record);
                guard->code = maxps4::uncompilable_guest_block;
                guard->address = failed;
                guard->signal.store(SIGILL);
                sp = guard->thread->CurrentFrame->ReturningStackLocation;
                pc = guard->config.ThreadStopHandlerAddressSpillSRA;
                return;
            }
            if (stop) {
                guard->code = number == SIGURG ? 0 : info->si_code;
                guard->address = number == SIGURG ? 0 : reinterpret_cast<uintptr_t>(info->si_addr);
                // Where the host was: in JIT code, the exact guest RIP comes
                // from the host PC (State.rip is only the last block stored).
                if (number != SIGURG) {
                    guard->fault_pc = pc; guard->fault_lr = lr; guard->fault_in_jit = in_jit;
                    guard->fault_rip = in_jit ? guard->context->RestoreRIPFromHostPC(guard->thread, pc) : 0;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
                    // What the CPU saw: exception syndrome, fault address, its
                    // registers and the instruction words around PC (read with
                    // vm_read_overwrite: an unreadable PC fails, never faults).
                    guard->fault_esr = machine->uc_mcontext->__es.__esr;
                    guard->fault_far = machine->uc_mcontext->__es.__far;
                    for (int i = 0; i < 29; ++i) guard->fault_x[i] = machine->uc_mcontext->__ss.__x[i];
                    vm_size_t got = 0;
                    guard->fault_words_read = vm_read_overwrite(mach_task_self(), vm_address_t(pc - 16), sizeof(guard->fault_words),
                        vm_address_t(guard->fault_words), &got) == KERN_SUCCESS && got == sizeof(guard->fault_words);
#endif
                }
                guard->signal.store(number);
                sp = guard->thread->CurrentFrame->ReturningStackLocation;
                pc = stop;
                return;
            }
        }
        // Not contained: the process is about to die on this fault. Record
        // where the host was and who called it (LR), then chain unchanged.
        if (number != SIGURG) {
            maxps4::FatalFault fatal;
            fatal.signal = number;
            fatal.code = info ? info->si_code : 0;
            fatal.address = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
            fatal.pc = pc; fatal.sp = sp;
#if defined(__APPLE__)
            fatal.lr = machine->uc_mcontext->__ss.__lr;
            fatal.fp = machine->uc_mcontext->__ss.__fp;
            for (int i = 0; i < 4; ++i) fatal.x[i] = machine->uc_mcontext->__ss.__x[i];
#else
            fatal.lr = machine->uc_mcontext.regs[30];
            fatal.fp = machine->uc_mcontext.regs[29];
            for (int i = 0; i < 4; ++i) fatal.x[i] = machine->uc_mcontext.regs[i];
#endif
#if __has_feature(ptrauth_calls)
            fatal.lr = uint64_t(reinterpret_cast<uintptr_t>(ptrauth_strip(reinterpret_cast<void*>(fatal.lr), ptrauth_key_return_address)));
#endif
            fatal.frames_from(fatal.fp);
            if (guard) {
                const bool held = maxps4_jit_held();
                auto classify = [&](uint64_t at) {
                    if (!held && guard->context->IsAddressInCodeBuffer(guard->thread, at)) return maxps4::FatalFault::jit;
                    return at >= guard->config.DispatcherBegin && at < guard->config.DispatcherEnd
                        ? maxps4::FatalFault::dispatcher : maxps4::FatalFault::other;
                };
                fatal.pc_where = classify(fatal.pc);
                fatal.lr_where = classify(fatal.lr);
                fatal.guest_thread_known = true;
                fatal.guest_thread = ProbeAddressSpace::guest_thread;
                fatal.guest_rip = fatal.lr_where == maxps4::FatalFault::jit
                    ? guard->context->RestoreRIPFromHostPC(guard->thread, fatal.lr)
                    : guard->thread->CurrentFrame->State.rip;
            }
            maxps4::FatalFaultLog::append(fatal);
        }
#endif
        for (size_t i = 0; i < signals.size(); ++i) if (signals[i] == number) {
            const auto& old = previous[i];
            // SIGURG's default action is to ignore it: keep this handler installed
            // so the watchdog's next signal is still seen.
            if (old.sa_handler == SIG_IGN || (number == SIGURG && old.sa_handler == SIG_DFL)) return;
            if (old.sa_handler == SIG_DFL) {
                ::sigaction(number, &old, nullptr);
                ::raise(number);
            } else if (old.sa_flags & SA_SIGINFO) old.sa_sigaction(number, info, raw);
            else old.sa_handler(number);
            return;
        }
    }
    FEXCore::Context::Context* context;
    FEXCore::Core::InternalThreadState* thread;
    FEXCore::SignalDelegatorConfig config;
    std::function<bool(uint64_t,size_t,uint32_t)> memory_access;
    size_t installed = 0;
    std::thread watchdog;
    std::mutex watch_lock;
    std::condition_variable watch;
    bool finished = false;
};
// A suspension: the thread stops in its signal handler (JIT code) or at the
// end of its HLE call; one inside a call counts at once. After about two
// seconds without either (a thread in FEX's own code all along), the
// registers FEX last stored stand in. A thread does not suspend itself.
int64_t GuestControls::suspend(uint64_t id) {
    using namespace maxps4::ps4;
    std::unique_lock guard(lock);
    GuestControl* control = find(id);
    if (!control) return kernel_error(srch);
    if (control == self || control->requested.fetch_add(1) > 0) return 0;
    control->captured.store(false);
    for (int tries = 0; tries < 4000 && !released.load(); ++tries) {
        if (control->parked.load()) return 0;
        if (!control->fex.load() || control->inside.load()) { from_state(*control); return 0; } // not started / in a call
        const pthread_t host = control->host.load();
        if (GuestFaultGuard::available && host != pthread_t{}) {
            control->kicks.fetch_add(1);
            ::pthread_kill(host, SIGURG);
        }
        guard.unlock();
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        guard.lock();
        if (find(id) != control) return 0; // it ended meanwhile
    }
    from_state(*control);
    return 0;
}
int64_t GuestControls::resume(uint64_t id) {
    std::lock_guard guard(lock);
    GuestControl* control = find(id);
    if (!control) return maxps4::ps4::kernel_error(maxps4::ps4::srch);
    int held = control->requested.load();
    while (held > 0 && !control->requested.compare_exchange_weak(held, held - 1)) {}
    return 0;
}
// pthread_get_user_context_np(thread, ucontext_t*): FreeBSD's 0x500 bytes,
// mcontext at 0x40 (rdi, rsi, rdx, rcx, r8, r9, rax, rbx, rbp, r10-r15 from
// +8, rip +160, cs +168, rflags +176, rsp +184, ss +192). A thread that is
// not suspended (or the caller) gives the registers FEX last stored.
int64_t GuestControls::context(uint64_t id, uint64_t out, maxps4::PS4GuestMemory& memory) {
    using namespace maxps4::ps4;
    namespace x86 = FEXCore::X86State;
    std::lock_guard guard(lock);
    GuestControl* control = find(id);
    if (!control) return kernel_error(srch);
    if (!out) return kernel_error(inval);
    if (control == self || control->requested.load() <= 0 || !control->captured.load(std::memory_order_acquire))
        from_state(*control);
    std::vector<uint8_t> wire(0x500, 0);
    auto put = [&](size_t at, uint64_t value) { std::memcpy(wire.data() + 0x40 + at, &value, 8); };
    const int order[15] = {x86::REG_RDI, x86::REG_RSI, x86::REG_RDX, x86::REG_RCX, x86::REG_R8, x86::REG_R9, x86::REG_RAX,
                           x86::REG_RBX, x86::REG_RBP, x86::REG_R10, x86::REG_R11, x86::REG_R12, x86::REG_R13, x86::REG_R14,
                           x86::REG_R15};
    for (int k = 0; k < 15; ++k) put(8 + 8 * size_t(k), control->gregs[order[k]]);
    put(160, control->rip); put(168, 0x43); put(176, 0x202);
    put(184, control->gregs[x86::REG_RSP]); put(192, 0x3b);
    return memory.write(out, wire.data(), wire.size()) ? 0 : kernel_error(fault);
}
// A guest fault with the registers FEX last stored and the words at RSP.
// `read(address, destination, length)` reads guest memory.
template <class State, class Read>
static maxps4_fex_guest_fault guest_fault(int signal, int code, uint64_t address, const State& state, const Read& read) {
    namespace x86 = FEXCore::X86State;
    maxps4_fex_guest_fault fault {};
    fault.signal = signal; fault.code = code; fault.address = address; fault.rip = state.rip;
    fault.rsp = state.gregs[x86::REG_RSP]; fault.rbp = state.gregs[x86::REG_RBP];
    fault.rax = state.gregs[x86::REG_RAX]; fault.rdi = state.gregs[x86::REG_RDI]; fault.rsi = state.gregs[x86::REG_RSI];
    fault.rbx = state.gregs[x86::REG_RBX]; fault.rcx = state.gregs[x86::REG_RCX]; fault.rdx = state.gregs[x86::REG_RDX];
    fault.r8 = state.gregs[x86::REG_R8]; fault.r9 = state.gregs[x86::REG_R9]; fault.r10 = state.gregs[x86::REG_R10];
    fault.r11 = state.gregs[x86::REG_R11]; fault.r12 = state.gregs[x86::REG_R12]; fault.r13 = state.gregs[x86::REG_R13];
    fault.r14 = state.gregs[x86::REG_R14]; fault.r15 = state.gregs[x86::REG_R15];
    if (fault.rbx && read(fault.rbx, fault.at_rbx, sizeof(fault.at_rbx))) fault.at_words |= 1;
    if (fault.rax && read(fault.rax, fault.at_rax, sizeof(fault.at_rax))) fault.at_words |= 2;
    if (fault.r12 && read(fault.r12, fault.at_r12, sizeof(fault.at_r12))) fault.at_words |= 4;
    for (uint32_t i = 0; i < 16; ++i) {
        uint64_t word = 0;
        if (!read(fault.rsp + 8 * i, &word, sizeof(word))) break;
        fault.stack[i] = word; fault.stack_words = i + 1;
    }
    return fault;
}
// FEX compiles a jump to memory that holds no code into a page fault, and
// with ExitOnHLT that fault only leaves ExecuteThread, as a normal end does.
bool ran_into_no_code(const FEXCore::Core::CpuStateFrame& frame) {
    const auto& fault = frame.SynchronousFaultData;
    return fault.FaultToTopAndGeneratedException && fault.TrapNo == FEXCore::X86State::X86_TRAPNO_PF;
}
// Initial FEX state of one guest thread (main or child): zero integer
// registers, RIP/RSP, FS base, a guarded CALL/RET stack and a GDT holding one
// 64-bit user code segment. Owns that host memory until the thread is gone.
class FEXThreadSetup final {
public:
    static constexpr size_t callret_size = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
    explicit FEXThreadSetup(size_t page) : page(page), callret(callret_size + 2 * page, PROT_NONE) {}
    bool mapped() const { return callret.address != MAP_FAILED; }
    int prepare(FEXCore::Core::InternalThreadState* thread, uint64_t rip, uint64_t rsp, uint64_t fs) {
        if (!mapped()) return -ENOMEM;
        auto* base = static_cast<uint8_t*>(callret.address) + page;
        if (::mprotect(base, callret_size, PROT_READ | PROT_WRITE) != 0) return -errno;
        auto& state = thread->CurrentFrame->State;
        std::fill(std::begin(state.gregs), std::end(state.gregs), uint64_t{});
        state.gregs[FEXCore::X86State::REG_RSP] = rsp;
        state.rip = rip;
        if (fs) state.fs_cached = fs;
        thread->CallRetStackBase = base;
        state.callret_sp = reinterpret_cast<uintptr_t>(base) + callret_size / 4;
        state.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = gdt.data();
        state.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = gdt.data();
        state.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        auto* segment = FEXCore::Core::CPUState::GetSegmentFromIndex(state, state.cs_idx);
        FEXCore::Core::CPUState::SetGDTBase(segment, 0);
        FEXCore::Core::CPUState::SetGDTLimit(segment, 0xF'FFFFU);
        segment->L = 1;
        segment->D = 0;
        state.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*segment);
        if (exit_link_diag::install(thread)) traced = reinterpret_cast<uint64_t>(thread);
        return 0;
    }
    ~FEXThreadSetup() { if (traced) exit_link_diag::trace.release(traced); }
private:
    size_t page;
    uint64_t traced = 0;
    Mapping callret;
    std::array<FEXCore::Core::CPUState::gdt_segment, 32> gdt {};
};
// Child guest threads of one general run (scePthreadCreate). Each runs on its
// own host thread with its own FEX thread state: RIP = entry, RDI = arg, RSP =
// its GuestELF slot's stack top - 8 holding the thread-return trampoline, FS =
// the slot's TCB. Returning from the entry or calling scePthreadExit ends it on
// the trampoline's HLT; scePthreadJoin waits for that and frees the slot.
// The attribute object gives the detach state (a detached thread's slot is
// reused once it ends; scePthreadDetach does the same later) and the stack
// size, which must fit the slot's 1 MiB stack (larger: EAGAIN). Scheduling
// and affinity are not applied. After the main thread's scePthreadExit the run waits for the other
// threads. When the main thread's run ends, every remaining thread is stopped
// (SIGURG, as the watchdog does; without fault containment they are waited
// for) and joined. A contained fault in a child thread, or a child calling the
// entry's exit function, stops the main thread too; a fault becomes the run's
// result.
class GuestThreads final {
public:
    GuestThreads(FEXCore::Context::Context* context, const FEXCore::SignalDelegatorConfig& config,
                 maxps4::GuestELF& image, maxps4::PS4GuestMemory& memory,
                 maxps4::PS4Threads& identities, size_t page)
        : context(context), config(config), image(image), memory(memory), identities(identities),
          page(page), main_thread(::pthread_self()) { identities.resume(); GuestControls::released.store(false); }
    // Locks and waits of a stopping run return EINTR (PS4Threads::interrupt);
    // later runs block normally again.
    ~GuestThreads() { finish(); identities.resume(); }
    // Guest memory for a fault report: mapped memory, else the image (stacks).
    bool guest_read(uint64_t address, void* destination, size_t length) const {
        if (memory.read(address, destination, length)) return true;
        const auto* host = image.translate(address, length, 4);
        if (host) std::memcpy(destination, host, length);
        return host != nullptr;
    }
    GuestThreads(const GuestThreads&) = delete;
    GuestThreads& operator=(const GuestThreads&) = delete;
    // scePthreadCreate(PthreadT* out, attr, entry, arg, name): *out = the new
    // thread's PS4 identity (also what scePthreadSelf returns in it).
    int64_t create(const maxps4::PS4KernelCall& call) {
        using namespace maxps4::ps4;
        if (!call.rdi || !image.translate(call.rdx, 1, 5)) return kernel_error(inval);
        bool detached = false;
        uint64_t stack = 0;
        if (const auto error = identities.thread_attributes(call.rsi, detached, stack)) return kernel_error(error);
        // Every slot has a generalStack stack: a larger request gets it rather
        // than failing (refusing a thread usually ends the game).
        (void)stack;
        std::unique_lock guard(lock);
        if (stopping) return kernel_error(again);
        reap(guard);
        if (stopping) return kernel_error(again);
        const auto slot = std::find_if(threads.begin(), threads.end(), [](const Thread& t) { return !t.used; });
        if (slot == threads.end()) return kernel_error(again);
        // FEX does not check the reservation of the new thread's lookup cache
        // and crashes on it: refuse the thread while that space is missing,
        // with room for a code buffer to grow (FEX allocates it unchecked too).
        constexpr size_t needed = size_t(maxps4::GuestELF::fexLookupCacheBytes) + 32 * 1024 * 1024;
        if (void* spare = ::mmap(nullptr, needed, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); spare != MAP_FAILED)
            ::munmap(spare, needed);
        else
            return kernel_error(again);
        uint64_t top = 0, tp = 0;
        if (!image.prepare_thread(static_cast<size_t>(slot - threads.begin()), top, tp)) return kernel_error(nomem);
        const uint64_t id = identities.attach();
        if (!id) return kernel_error(again);
        uint8_t handle[8], back[8];
        put_le(handle, 0, id, 8);
        put_le(back, 0, image.thread_return(), 8);
        if (!memory.write(call.rdi, handle, sizeof(handle)) || !memory.write(top - 8, back, sizeof(back))) {
            identities.detach(id);
            return kernel_error(fault);
        }
        slot->id = id; slot->entry = call.rdx; slot->arg = call.rcx;
        slot->rsp = top - 8; slot->fs = tp; slot->value = 0;
        slot->finished = slot->joining = slot->ends_process = slot->left = false;
        slot->detached = detached;
        // Shared: the slot may serve another thread before this call returns.
        const auto arrival = std::make_shared<std::atomic<int>>(int(ProbeAddressSpace::thread_starting));
        // Suspendable from now on: before it starts, it waits at its entry.
        slot->control.reset(id, slot->rsp, slot->entry);
        GuestControls::add(&slot->control);
        try {
            slot->host = std::thread([this, thread = &*slot, arrival] {
                ProbeAddressSpace::arrival = arrival.get();
                run(*thread);
                ProbeAddressSpace::arrival = nullptr;
            });
        } catch (const std::system_error&) {
            GuestControls::remove(&slot->control);
            identities.detach(id);
            return kernel_error(again);
        }
        slot->control.host.store(slot->host.native_handle());
        slot->used = true;
        guard.unlock();
        // On a PS4 the new thread runs on another core within microseconds;
        // here FEX first sets it up and compiles its code. Some games count on
        // the former: Sleeping Dogs passes a structure of a stack frame it
        // leaves right after this call, and its loading screen then waited
        // forever for a thread that had read something else. So let the thread
        // reach its first HLE call (or its end), by when it has read its
        // argument. A thread that computes without any call holds its creator
        // up for nothing, a thread not waited for long enough on a loaded
        // device jumps to whatever the stack holds by then: 1 s to start, then
        // 500 ms.
        using Clock = std::chrono::steady_clock;
        auto limit = Clock::now() + std::chrono::seconds(1);
        for (bool running = false; !ending(); ) {
            const int state = arrival->load();
            if (state == ProbeAddressSpace::thread_arrived) break;
            if (state == ProbeAddressSpace::thread_refused) {
                // No guest code ran: the game must not wait for this thread.
                guard.lock();
                if (stopping || !slot->used || slot->id != id) return kernel_error(again);
                slot->used = false;
                std::thread host = std::move(slot->host);
                guard.unlock();
                if (host.joinable()) host.join();
                identities.detach(id);
                return kernel_error(again);
            }
            if (state == ProbeAddressSpace::thread_running && !running) {
                running = true;
                limit = Clock::now() + std::chrono::milliseconds(500);
            }
            if (Clock::now() >= limit) {
                std::fprintf(stderr, "guest thread %llu: no call yet %s, its creator goes on\n", (unsigned long long)id,
                             running ? "500 ms after it started" : "after 1 s, not started");
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        return 0;
    }
    // scePthreadJoin(thread, void** value); pthread_timedjoin_np gives up
    // after `micros` (ETIMEDOUT), the thread still joinable.
    int64_t join(uint64_t id, uint64_t out, int64_t micros = -1) {
        using namespace maxps4::ps4;
        if (id == ProbeAddressSpace::guest_thread) return kernel_error(deadlk);
        std::unique_lock guard(lock);
        const auto target = std::find_if(threads.begin(), threads.end(),
            [id](const Thread& t) { return t.used && t.id == id; });
        if (target == threads.end()) return kernel_error(srch);
        if (target->joining || target->detached) return kernel_error(inval);
        target->joining = true;
        const auto done = [&] { return target->finished || stopping; };
        if (micros < 0) changed.wait(guard, done);
        else if (!changed.wait_for(guard, std::chrono::microseconds(micros), done)) {
            target->joining = false;
            return kernel_error(timedout);
        }
        // Stopping (time limit or a child's fault): return to guest code, where
        // the stop signals land, and leave the thread to finish(). A faulting
        // child only exits once the main run is done, so joining it here would
        // never return.
        if (stopping) { target->joining = false; return kernel_error(intr); }
        // finish() may join hosts too: whoever moves the handle out joins it.
        std::thread host = std::move(target->host);
        const uint64_t value = target->value;
        guard.unlock();
        if (host.joinable()) host.join();
        guard.lock();
        // A thread that still owns a mutex keeps its identity (PS4Threads).
        identities.detach(id);
        target->used = target->joining = false;
        guard.unlock();
        if (!out) return 0;
        uint8_t wire[8];
        put_le(wire, 0, value, 8);
        return memory.write(out, wire, sizeof(wire)) ? 0 : kernel_error(fault);
    }
    // scePthreadDetach(thread): its slot is reused once it ends.
    int64_t detach(uint64_t id) {
        using namespace maxps4::ps4;
        std::unique_lock guard(lock);
        const auto target = std::find_if(threads.begin(), threads.end(),
            [id](const Thread& t) { return t.used && t.id == id; });
        if (target == threads.end()) return kernel_error(srch);
        if (target->joining || target->detached) return kernel_error(inval);
        target->detached = true;
        reap(guard);
        return 0;
    }
    // scePthreadExit(value), or the return of a child's entry: the HLT after
    // the SYSCALL ends the calling thread. On the main thread the process
    // lives on until its other threads end (wait()).
    void exit(uint64_t value) {
        if (current) { current->value = value; current->left = true; return; }
        std::lock_guard guard(lock);
        main_exited = true;
    }
    // The entry's exit function: called from a child thread, that thread ends
    // on the HLT after the SYSCALL and then stops the main run.
    void process_exit() { if (current) current->ends_process = current->left = true; }
    bool main_thread_exited() const {
        std::lock_guard guard(lock);
        return main_exited;
    }
    // After the main thread's scePthreadExit: until every child has ended, or
    // a stop (time limit, fault, exit function) is requested.
    void wait() {
        std::unique_lock guard(lock);
        changed.wait(guard, [&] {
            return stopping || std::none_of(threads.begin(), threads.end(),
                [](const Thread& t) { return t.used && !t.finished; });
        });
    }
    // Time limit expired: wake every join, lock and wait so the stop signals
    // can land.
    void interrupt() {
        { std::lock_guard guard(lock); stopping = timed_out = true; }
        GuestControls::released.store(true); // suspended threads go on to stop
        ending_.store(true, std::memory_order_relaxed);
        changed.notify_all();
        identities.interrupt();
    }
    // Once a stop began: a thread's next return to the guest ends it. The main
    // thread too: it spins on calls like the others, and run_orbis still reports
    // the stop (expired()).
    bool ending() const { return ending_.load(std::memory_order_relaxed); }
    bool expired() const {
        std::lock_guard guard(lock);
        return timed_out;
    }
    // The main thread's run ended: stop and join every child thread.
    void finish() {
        std::unique_lock guard(lock);
        if (main_done) return;
        stopping = main_done = true;
        GuestControls::released.store(true);
        ending_.store(true, std::memory_order_relaxed);
        changed.notify_all();
        identities.interrupt();
        // All at once: a thread spinning in JIT code stops on its signal, and
        // none has to wait for the ones before it.
        for (bool running = true; running; ) {
            running = false;
            for (auto& thread : threads) if (thread.used && !thread.finished) {
                running = true;
                if (GuestFaultGuard::available && thread.host.joinable())
                    ::pthread_kill(thread.host.native_handle(), SIGURG);
            }
            if (running) changed.wait_for(guard, std::chrono::milliseconds(1));
        }
        // Every child has finished, so every join in progress has returned.
        for (auto& thread : threads) {
            if (!thread.used) continue;
            std::thread host = std::move(thread.host);
            guard.unlock();
            if (host.joinable()) host.join();
            guard.lock();
            identities.detach(thread.id);
            thread.used = false;
        }
    }
    std::string fault_detail() const { std::lock_guard guard(lock); return first_detail; }
    bool faulted(maxps4_fex_guest_fault& out) const {
        std::lock_guard guard(lock);
        out = first_fault;
        return first_fault.signal != 0;
    }
    // The host call stack of every live guest thread (main included), read
    // through Mach for a frozen run: each is suspended only while its
    // registers and frame chain are copied; symbols are named after resume.
    std::string host_stacks() {
        std::string out;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
        std::vector<std::pair<uint64_t, pthread_t>> list;
        {
            std::lock_guard guard(lock);
            list.emplace_back(1, main_thread);
            for (auto& thread : threads)
                if (thread.used && !thread.finished && thread.host.joinable())
                    list.emplace_back(thread.id, const_cast<std::thread&>(thread.host).native_handle());
        }
        auto strip = [](uint64_t address) {
#if __has_feature(ptrauth_calls)
            return uint64_t(reinterpret_cast<uintptr_t>(ptrauth_strip(reinterpret_cast<void*>(address), ptrauth_key_return_address)));
#else
            return address;
#endif
        };
        for (const auto& [id, host] : list) {
            if (::pthread_equal(host, ::pthread_self())) continue;
            const thread_act_t port = ::pthread_mach_thread_np(host);
            const auto top = reinterpret_cast<uintptr_t>(::pthread_get_stackaddr_np(host));
            const uintptr_t low = top - ::pthread_get_stacksize_np(host);
            std::array<uint64_t, 8> frames {};
            size_t depth = 0;
            arm_thread_state64_t state {};
            mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
            if (::thread_suspend(port) != KERN_SUCCESS) continue;
            const bool read = ::thread_get_state(port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state), &count) == KERN_SUCCESS;
            if (read) {
                frames[depth++] = strip(arm_thread_state64_get_pc(state));
                uintptr_t fp = arm_thread_state64_get_fp(state);
                while (depth < frames.size() && fp >= low && fp % 16 == 0 && fp <= top - 16) {
                    const auto* frame = reinterpret_cast<const uint64_t*>(fp);
                    if (frame[1]) frames[depth++] = strip(frame[1]);
                    if (frame[0] <= fp) break;
                    fp = frame[0];
                }
            }
            ::thread_resume(port);
            if (!read) continue;
            out += "Pile hôte thread " + std::to_string(id) + " :";
            for (size_t i = 0; i < depth; ++i) {
                Dl_info info {};
                char symbol[160];
                if (::dladdr(reinterpret_cast<void*>(frames[i]), &info) && info.dli_sname)
                    std::snprintf(symbol, sizeof symbol, "%s %s+0x%llx", i ? " <" : "", info.dli_sname,
                                  (unsigned long long)(frames[i] - reinterpret_cast<uintptr_t>(info.dli_saddr)));
                else std::snprintf(symbol, sizeof symbol, "%s 0x%llx", i ? " <" : "", (unsigned long long)frames[i]);
                out += symbol;
            }
            out += "\n";
        }
#endif
        return out;
    }
private:
    struct Thread {
        bool used = false, joining = false, finished = false, ends_process = false, detached = false;
        bool left = false; // It called its exit (or the process's).
        uint64_t id = 0, entry = 0, arg = 0, rsp = 0, fs = 0, value = 0;
        std::thread host;
        GuestControl control; // Listed from create() until run() ends.
    };
    // Gives back the slots of detached threads that have ended. Never while
    // stopping: a thread that stops the main run waits for it to be done.
    void reap(std::unique_lock<std::mutex>& guard) {
        for (auto& thread : threads) {
            if (stopping || !thread.used || !thread.detached || !thread.finished) continue;
            std::thread host = std::move(thread.host);
            const uint64_t id = thread.id;
            thread.used = false;
            guard.unlock();
            if (host.joinable()) host.join(); // It has ended: only returns from run().
            guard.lock();
            identities.detach(id);
        }
    }
    void run(Thread& thread) {
        ProbeAddressSpace::guest_thread = thread.id;
        ProbeAddressSpace::guest_tls = thread.fs;
        current = &thread;
        maxps4_fex_guest_fault fault {};
        std::string detail;
        bool skip = false, entered = false;
        { std::lock_guard guard(lock); skip = stopping; }
        if (!skip) {
            FEXThreadSetup setup(page);
            if (auto* fex = context->CreateThread(thread.entry, thread.rsp)) {
                if (const int error = setup.prepare(fex, thread.entry, thread.rsp, thread.fs)) {
                    std::fprintf(stderr, "guest thread %llu not started: errno=%d\n", (unsigned long long)thread.id, -error);
                } else {
                    entered = true;
                    fex->CurrentFrame->State.gregs[FEXCore::X86State::REG_RDI] = thread.arg;
                    GuestFaultGuard guard(context, fex, config, 0, false, {}, nullptr,
                        [this](uint64_t a,size_t n,uint32_t p) { return memory.permitted(a,n,p); });
                    thread.control.fex.store(fex);
                    GuestControls::self = &thread.control;
                    GuestControls::park_here(); // suspended before it started
                    if (ProbeAddressSpace::arrival) ProbeAddressSpace::arrival->store(ProbeAddressSpace::thread_running);
                    context->ExecuteThread(fex);
                    GuestControls::self = nullptr;
                    { std::lock_guard listed(GuestControls::lock); thread.control.fex.store(nullptr); }
                    int signal = guard.signal.load();
                    if (!signal && ran_into_no_code(*fex->CurrentFrame)) {
                        signal = SIGSEGV;
                        guard.code = SEGV_ACCERR; guard.address = fex->CurrentFrame->State.rip;
                    }
                    // SIGURG only comes from finish(): a stop, not a fault.
                    if (signal && signal != SIGURG) {
                        fault = guest_fault(signal, guard.code, guard.address, fex->CurrentFrame->State,
                            [this](uint64_t a, void* d, size_t n) { return guest_read(a, d, n); });
                        guard.describe(fault);
                        fault.thread_entry = thread.entry; fault.thread_rsp = thread.rsp;
                        detail = guard.host_detail();
                    }
                    // Neither an exit, nor a fault, nor a stop: a HLT.
                    if (!signal && !thread.left && !ending()) {
                        const auto& state = fex->CurrentFrame->State;
                        uint64_t words[4] {};
                        guest_read(thread.arg, words, sizeof words);
                        std::fprintf(stderr, "guest thread %llu ended without exit: entry 0x%llx argument 0x%llx {0x%llx 0x%llx 0x%llx 0x%llx} "
                                     "rip 0x%llx rsp 0x%llx (start 0x%llx) rax 0x%llx rdi 0x%llx\n",
                                     (unsigned long long)thread.id, (unsigned long long)thread.entry, (unsigned long long)thread.arg,
                                     (unsigned long long)words[0], (unsigned long long)words[1], (unsigned long long)words[2], (unsigned long long)words[3],
                                     (unsigned long long)state.rip, (unsigned long long)state.gregs[FEXCore::X86State::REG_RSP],
                                     (unsigned long long)thread.rsp, (unsigned long long)state.gregs[FEXCore::X86State::REG_RAX],
                                     (unsigned long long)state.gregs[FEXCore::X86State::REG_RDI]);
                    }
                }
                context->DestroyThread(fex);
            } else {
                std::fprintf(stderr, "guest thread %llu not started: FEX refused it\n", (unsigned long long)thread.id);
            }
        }
        // It ended, perhaps without any call (or FEX refused it).
        if (auto* arrival = std::exchange(ProbeAddressSpace::arrival, nullptr)) arrival->store(skip || entered ? ProbeAddressSpace::thread_arrived : ProbeAddressSpace::thread_refused);
        current = nullptr;
        GuestControls::remove(&thread.control);
        bool stop_main = false;
        {
            std::lock_guard guard(lock);
            if (fault.signal && !first_fault.signal) { first_fault = fault; first_detail = detail; stop_main = stopping = true; }
            if (thread.ends_process) stop_main = stopping = true;
            if (stop_main) {
                GuestControls::released.store(true);
                ending_.store(true, std::memory_order_relaxed); // The others end at their next call.
            }
            thread.finished = true; // `thread` may be reused from here on.
        }
        changed.notify_all();
        if (!stop_main) return;
        // A faulting or exiting thread ends the process: stop the main thread too.
        identities.interrupt();
        std::unique_lock guard(lock);
        while (!main_done) {
            ::pthread_kill(main_thread, SIGURG);
            changed.wait_for(guard, std::chrono::milliseconds(1));
        }
    }
    FEXCore::Context::Context* context;
    FEXCore::SignalDelegatorConfig config;
    maxps4::GuestELF& image;
    maxps4::PS4GuestMemory& memory;
    maxps4::PS4Threads& identities;
    size_t page;
    pthread_t main_thread;
    mutable std::mutex lock;
    std::condition_variable changed;
    std::array<Thread, maxps4::GuestELF::generalThreads> threads {};
    bool stopping = false, main_done = false, main_exited = false, timed_out = false;
    maxps4_fex_guest_fault first_fault {};
    std::string first_detail; // The first fault's host CPU state (lock).

    static inline thread_local Thread* current = nullptr;
    std::atomic<bool> ending_ {false};
};
bool guest_thread_ending(const GuestThreads& threads) { return threads.ending(); }
std::string guest_thread_host_stacks(GuestThreads& threads) { return threads.host_stacks(); }
int64_t guest_thread_service(GuestThreads& threads, maxps4::PS4KernelService service,
                             const maxps4::PS4KernelCall& call) {
    using maxps4::PS4KernelService;
    switch (service) {
    case PS4KernelService::thread_create: return threads.create(call);
    // sceNpCreateThread(thread*, entry, argument, priority, stack size,
    // affinity, name): scePthreadCreate(thread*, default attributes, entry,
    // argument). Every thread gets the same stack (see create).
    case PS4KernelService::np_thread_create: {
        maxps4::PS4KernelCall created = call;
        created.rsi = 0; created.rdx = call.rsi; created.rcx = call.rdx;
        return threads.create(created);
    }
    case PS4KernelService::thread_join: return threads.join(call.rdi, call.rsi);
    case PS4KernelService::thread_timedjoin:
        if (call.rdx == UINT64_MAX) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
        return threads.join(call.rdi, call.rsi, int64_t(call.rdx));
    case PS4KernelService::thread_exit: threads.exit(call.rdi); return 0;
    case PS4KernelService::thread_detach: return threads.detach(call.rdi);
    case PS4KernelService::process_exit: threads.process_exit(); return 0;
    default: return maxps4::ps4::kernel_error(maxps4::ps4::nosys);
    }
}
}
// CPU profile of the main guest thread (maxps4_fex_engine_set_profiling):
// a host thread suspends it through Mach every 5 ms and records where it
// is: a guest RIP (JIT code, 64-byte buckets), the FEX dispatcher, or a host
// function (HLE services, FEX helpers). Only the registers are read while it
// is suspended: it may hold the JIT pool lock the FEX lookups take (it did,
// compiling Mortal Kombat: Legacy Kollection, and the game and app froze).
struct CPUProfile {
    std::mutex lock;
    uint64_t jit = 0, dispatcher = 0, host = 0;
    std::unordered_map<uint64_t, uint64_t> guest;   // RIP bucket -> samples
    std::unordered_map<uint64_t, uint64_t> symbols; // host symbol start -> samples
    void clear() { std::lock_guard g(lock); jit = dispatcher = host = 0; guest.clear(); symbols.clear(); }
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
    void run(const GuestFaultGuard& guard, const std::atomic<bool>& done) {
        const thread_act_t port = ::pthread_mach_thread_np(guard.host);
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (done.load()) break;
            arm_thread_state64_t state {};
            mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
            if (::thread_suspend(port) != KERN_SUCCESS) break;
            const bool read = ::thread_get_state(port, ARM_THREAD_STATE64,
                reinterpret_cast<thread_state_t>(&state), &count) == KERN_SUCCESS;
            ::thread_resume(port);
            if (!read) continue;
            uint64_t pc = arm_thread_state64_get_pc(state), rip = 0;
#if __has_feature(ptrauth_calls)
            pc = uint64_t(reinterpret_cast<uintptr_t>(ptrauth_strip(reinterpret_cast<void*>(pc), ptrauth_key_return_address)));
#endif
            uint32_t where = 0;
            if (guard.in_jit(pc)) { where = 1; rip = guard.guest_rip(pc); }
            else where = guard.in_dispatcher(pc) ? 2 : 3;
            uint64_t symbol = 0;
            if (where == 3) {
                Dl_info info {};
                if (::dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_saddr)
                    symbol = reinterpret_cast<uintptr_t>(info.dli_saddr);
            }
            std::lock_guard g(lock);
            if (where == 1) { ++jit; ++guest[rip & ~uint64_t{0x3f}]; }
            else if (where == 2) ++dispatcher;
            else { ++host; ++symbols[symbol]; }
        }
    }
#endif
};
struct maxps4_fex_engine {
    // This real FEX configuration holder installs no process signal handlers.
    // It outlives the context. Only admitted no-fault straight-line code executes.
    FEXCore::SignalDelegator signals;
    ProbeAddressSpace probe;
    maxps4::GuestELF staged_ps4;
    // V4 is opt-in and isolated from the stable V3 image/virtual memory.
    maxps4::GuestAddressSpace v4_address_space;
    maxps4::OrbisV4ExecutionGate v4_execution_gate{v4_address_space};
    bool orbis_admitted = false;
    maxps4_fex_cpu_report cpu_report{};
    maxps4_fex_guest_fault last_fault{};
    std::string fault_note; // Set with last_fault: the HLE relay its RIP is in.
    uint32_t time_limit_ms = 0; // 0: no limit.
    std::atomic<bool> stop_requested{false};
    // The running main thread's guard, for sampling; guarded by sample_lock.
    std::mutex sample_lock;
    GuestFaultGuard* main_guard = nullptr;
    CPUProfile profile;
    maxps4::HLETiming hle_timing; // Enabled with profiling.
    std::atomic<bool> profiling{false};
    uint64_t relocation = 0; // Of the loaded game, for relative profile RIPs.
    std::string update_directory; // For load_game (set_update); empty: none.
    std::string launcher_target;  // The /app0 game a launcher eboot.bin LoadExecs, booted instead (empty: none).
    std::string game_patches;     // What maxps4_game_patches.h changed in this run, one line each.
    // Set before load_game when a run's sceSystemServiceLoadExec asked for
    // another executable: its /app0 path and the argv[0] it passed.
    bool exec_set = false;
    std::string exec_path, exec_argument;
    maxps4::GuestFrame frame;
    uint64_t frame_sequence = 0;
    bool frame_code_cached = false;
    maxps4::PS4VirtualMemory dynamic_ps4{staged_ps4};
    maxps4::PS4GuestMemory system_memory{staged_ps4, &dynamic_ps4};
    maxps4::PS4Libkernel libkernel{system_memory, &dynamic_ps4};
    maxps4::PS4DynamicLinker linker;
    bool import_probe = false, import_trace = false;
    // Modules whose exports serve sceKernelDlsym only (variants of one module,
    // maxps4_app_modules.h): set by load_game around one preparation.
    std::set<std::string> private_export_modules;
    std::vector<std::string> missing_imports;
    std::vector<std::atomic<uint32_t>> missing_reported;
    fextl::unique_ptr<FEXCore::Context::Context> context;
    int32_t stage = MAXPS4_FEX_CONTEXT_CREATED;
};
namespace {
// FEX configuration is process-global. This adapter owns it until the last
// engine closes. Future independent FEX consumers must share this ownership.
std::mutex runtime_lock;
size_t engines = 0;
#if TARGET_OS_IPHONE
// The prepared pool contains one dispatcher and one code cache.
maxps4_fex_engine* jit_owner = nullptr;
#endif
void release_config_if_unused() {
    if (engines == 0) FEXCore::Config::Shutdown();
}
}
extern "C" int32_t maxps4_fex_engine_open(maxps4_fex_engine **out) {
    if (!out) return -EINVAL;
    *out = nullptr;
    std::lock_guard lock(runtime_lock);
    auto *engine = new (std::nothrow) maxps4_fex_engine;
    if (!engine) return -ENOMEM;
    if (engines == 0) {
        FEXCore::Config::Initialize();
        FEXCore::Config::Load();
        FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
        FEXCore::Config::Set(FEXCore::Config::CONFIG_DISABLETELEMETRY, "1");
        FEXCore::Config::Set(FEXCore::Config::CONFIG_ENABLECODECACHINGWIP, "0");
#if defined(VIXL_SIMULATOR)
        // The Darwin dependency defaults to native indirect runtime calls.
        // x86 CI's upstream ARM64 simulator must use its real C++ ABI wrappers.
        FEXCore::Config::Set(FEXCore::Config::CONFIG_DISABLE_VIXL_INDIRECT_RUNTIME_CALLS, "0");
        // TSO loads are LDAPUR, which the simulator aborts on when a guest
        // access crosses 16 bytes (hardware faults and FEX fixes it up). Each
        // simulated access is an x86 host access, which keeps TSO ordering
        // between guest threads (scripts/patch-fexcore-simulator-threads.py).
        FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, "0");
        // The simulator offers SVE, which no iPhone has; match the device so
        // that AVX takes the same 128-bit pair path.
        FEXCore::Config::Set(FEXCore::Config::CONFIG_HOSTFEATURES,
            std::to_string(static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLESVE)));
#endif
    }
#if !defined(VIXL_SIMULATOR)
    // Read by the context created below; the simulator always runs without it.
    FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, tso_emulation.load() ? "1" : "0");
#endif
    // Real Darwin sysctl-based feature discovery; never fabricated features.
    const auto features = FEX::FetchHostFeatures();
#if defined(VIXL_SIMULATOR)
    engine->probe.converged_xmm = false; // DISABLESVE above.
#else
    engine->probe.converged_xmm = features.SupportsAVX && features.SupportsSVE256;
#endif
    engine->context = FEXCore::Context::Context::CreateNewContext(features);
    if (!engine->context) {
        delete engine;
        release_config_if_unused();
        return -ENOMEM;
    }
    // InitCore is explicit; opening a context never enables guest execution.
    ++engines;
    *out = engine;
    return 0;
}
extern "C" void maxps4_fex_engine_close(maxps4_fex_engine *engine) {
    if (!engine) return;
    std::lock_guard lock(runtime_lock);
#if TARGET_OS_IPHONE
    const bool owned_pool = jit_owner == engine;
#endif
    delete engine; // Context dies under runtime_lock before another owner opens.
#if TARGET_OS_IPHONE
    if (owned_pool) jit_owner = nullptr;
#endif
    --engines;
    release_config_if_unused();
}
extern "C" int32_t maxps4_fex_engine_initialize(maxps4_fex_engine *engine) {
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    if (engine->stage == MAXPS4_FEX_DISPATCHER_INITIALIZED) return 0;
#if TARGET_OS_IPHONE
    if (jit_owner && jit_owner != engine) return -EBUSY;
    // Verify the current nonce, Mach W^X aliases and native canary before FEX
    // emits code into the prepared dispatcher/cache pool.
    const int32_t prepared = maxps4_jit_prepare();
    if (prepared != 0) {
        std::fprintf(stderr, "MaxPS4 FEX JIT: RX/RW preparation failed (%d).\n", prepared);
        return prepared;
    }
    // Retain ownership even after a partial InitCore failure until close.
    jit_owner = engine;
#endif
    engine->context->SetSignalDelegator(&engine->signals);
    // Only admitted HLT-terminated straight-line programs are exposed.
    engine->context->SetSyscallHandler(&engine->probe);
    engine->context->EnableExitOnHLT();
    errno = 0;
    try {
        if (!engine->context->InitCore()) return -(errno ? errno : ENOMEM);
    } catch (const std::bad_alloc&) { return -ENOMEM; }
    engine->stage = MAXPS4_FEX_DISPATCHER_INITIALIZED;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_stage(const maxps4_fex_engine *engine) {
    std::lock_guard lock(runtime_lock);
    return engine ? engine->stage : 0;
}
extern "C" int32_t maxps4_fex_engine_last_cpu_report(const maxps4_fex_engine* engine,
    maxps4_fex_cpu_report* report) {
    if (!report) return -EINVAL;
    *report = {};
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    *report = engine->cpu_report;
    return report->completed ? 0 : -EAGAIN;
}
extern "C" int32_t maxps4_fex_engine_last_guest_fault(const maxps4_fex_engine* engine,
    maxps4_fex_guest_fault* fault) {
    if (!fault) return -EINVAL;
    *fault = {};
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    *fault = engine->last_fault;
    return fault->signal ? 0 : -ENOENT;
}
extern "C" int32_t maxps4_fex_engine_set_time_limit(maxps4_fex_engine* engine,
    uint32_t milliseconds) {
    if (!engine || milliseconds > 3600 * 1000) return -EINVAL;
    if (milliseconds && !GuestFaultGuard::available) return -ENOTSUP;
    std::lock_guard lock(runtime_lock);
    engine->time_limit_ms = milliseconds;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_request_stop(maxps4_fex_engine* engine) {
    if (!engine) return -EINVAL;
    engine->probe.stop_asked_ns = ProbeAddressSpace::now_ns();
    engine->stop_requested=true;
    engine->libkernel.videoout().interrupt(); // Flip waits end at once.
    return 0;
}
extern "C" int32_t maxps4_fex_engine_cpuid(maxps4_fex_engine *engine,
                                          uint32_t leaf, uint32_t subleaf,
                                          uint32_t out[4]) {
    if (!engine || !out) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    const auto values = engine->context->RunCPUIDFunction(leaf, subleaf);
    out[0] = values.eax;
    out[1] = values.ebx;
    out[2] = values.ecx;
    out[3] = values.edx;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_run(maxps4_fex_engine *engine,
                                        const uint8_t *code, size_t length,
                                        uint32_t budget, uint64_t *result,
                                        uint32_t *backend) {
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (!engine || !code || !length || length > 65536 || !budget ||
        budget > 1000000 || !result || !backend) return -EINVAL;
    if (maxps4_native_guest_x86_run(code, length, budget, result) != 1) {
        *result = 0;
        return -ENOTSUP;
    }
    *backend = MAXPS4_CPU_RESTRICTED_INTERPRETER;
    return 0;
}

extern "C" int32_t maxps4_fex_engine_probe(maxps4_fex_engine *engine,
                                          uint64_t *result, uint32_t *backend) {
    // Compatibility wrapper: even the legacy probe goes through the ELF loader.
    std::array<uint8_t, 131> file {};
    auto put = [&](uint64_t value, size_t at, size_t width) {
        for (size_t i = 0; i < width; ++i) file[at + i] = value >> (i * 8);
    };
    std::memcpy(file.data(), "\177ELF\2\1\1", 7);
    put(2,16,2); put(62,18,2); put(1,20,4); put(0x1000,24,8);
    put(64,32,8); put(64,52,2); put(56,54,2); put(1,56,2);
    put(1,64,4); put(5,68,4); put(120,72,8); put(0x1000,80,8);
    put(11,96,8); put(11,104,8); put(1,112,8);
    constexpr uint8_t code[] = {0xB8,40,0,0,0,0x05,2,0,0,0,0xF4};
    std::memcpy(file.data() + 120, code, sizeof(code));
    uint64_t entry = 0;
    return maxps4_fex_engine_run_elf(engine, file.data(), file.size(), 3, result, backend, &entry);
}

namespace {
struct PM4Request {
    uint64_t address;
    size_t count;
    uint32_t* words;
    size_t* written;
};
int32_t executeImage(maxps4_fex_engine* engine, maxps4::GuestELF& image,
    uint64_t* result, uint32_t* backend, const PM4Request* submission, bool linked = false, bool persistent_frame = false) {
    if (engine->stop_requested.load()) return -ECANCELED;
    if (engine->stage != MAXPS4_FEX_DISPATCHER_INITIALIZED) return -EAGAIN;
    // FEX still uses rebased host addresses for the admitted instruction set.
    // Check the logical PS4 entry via the shared guest-memory contract before
    // giving FEX a host pointer. This is not general address-space translation.
    maxps4::PS4GuestMemory guest_memory(image);
    if (guest_memory.contiguous(image.start(), 1, 5) != 1) return -EFAULT;
    // Fetch a bounded instruction window through the same permission-checked
    // guest contract used by CPU clients. Never cross the executable segment.
    // The decoder still enforces the admitted instruction whitelist.
    std::array<uint8_t, 15> entry_bytes {};
    const size_t fetch_length = guest_memory.contiguous(image.start(), entry_bytes.size(), 5);
    if (!fetch_length || !guest_memory.fetch(image.start(), entry_bytes.data(), fetch_length))
        return -EFAULT;
    const auto* entry_pointer = image.start_pointer();
    if (!entry_pointer) return -EFAULT;
    const long host_page = ::sysconf(_SC_PAGESIZE);
    if (host_page <= 0) return -EIO;
    const size_t page = static_cast<size_t>(host_page);
    Mapping stack(3 * page, PROT_NONE);
    if (stack.address == MAP_FAILED) return -errno;
    FEXThreadSetup setup(page);
    if (!setup.mapped()) return -errno;
    auto* stack_base = static_cast<uint8_t*>(stack.address) + page;
    if (::mprotect(stack_base, page, PROT_READ | PROT_WRITE) != 0) return -errno;
    engine->probe.image = &image;
    engine->probe.linker = linked ? &engine->linker : nullptr;
    // Orbis images with synthesized HLE trampolines also reach libkernel.
    engine->probe.kernel = linked || image.has_hle() ? &engine->libkernel : nullptr;
    engine->probe.memory = linked || image.has_hle() ? &engine->system_memory : nullptr;
    // Probe mode only: stubs report themselves; mode 1 also traces every HLE call.
    engine->probe.missing_imports = engine->import_probe ? &engine->missing_imports : nullptr;
    engine->probe.missing_reported = engine->import_probe ? &engine->missing_reported : nullptr;
    engine->probe.trace = engine->import_trace;
    engine->probe.timing = &engine->hle_timing;
    engine->hle_timing.enable(false);
    engine->hle_timing.clear();
    engine->hle_timing.enable(engine->profiling.load());
    engine->probe.private_stack = reinterpret_cast<uintptr_t>(stack_base);
    engine->probe.private_stack_size = page;
    engine->probe.calls = 0;
    engine->probe.callback_error = 0;
    for (auto& a : engine->probe.activity) { a.thread = 0; a.inside = false; a.returned = 0; a.caller = 0; a.clear_times(); }
    { std::lock_guard<std::mutex> guard(engine->probe.recent_lock); engine->probe.recent_next = 0; }
    struct ClearRange {
        ProbeAddressSpace& space;
        ~ClearRange() {
            space.image = nullptr; space.linker = nullptr; space.kernel = nullptr;
            space.memory = nullptr; space.private_stack = 0; space.private_stack_size = 0;
            space.threads = nullptr; space.missing_imports = nullptr; space.missing_reported = nullptr;
        }
    } clear_range {engine->probe};
    engine->cpu_report = {};
    uint64_t initial_rsp = 0;
    const uint64_t initial_rip = reinterpret_cast<uintptr_t>(entry_pointer);
    // A general image owns its stack inside guest memory, so stack buffers are
    // valid HLE pointer arguments; the bounded paths keep the private page.
    // Its startup stub then lays out the PS4 entry stack from EntryParams at
    // the stack top, as shadPS4 does; the bounded paths keep the SysV auxv.
    const bool ps4_entry = image.general();
    engine->game_patches.clear();
    engine->probe.watches.clear();
    if (ps4_entry) {
        // Per-game patches of the loaded code, before any of it runs.
        uint64_t window = 0, window_size = 0, placement_end = 0;
        if (image.heap(window, window_size))
            engine->game_patches = maxps4::apply_game_patches(image, window, window_size, placement_end, &engine->probe.watches);
        engine->dynamic_ps4.set_placement_end(placement_end);
    }
    if (ps4_entry) {
        // A game booted in place of its launcher (load_game): an empty argv[0].
        // After sceSystemServiceLoadExec: the argv[0] the game passed.
        image.entry_program = engine->exec_set ? engine->exec_argument :
            engine->launcher_target.empty() ? "eboot.bin" : "";
        initial_rsp = image.write_entry_params();
        if (!initial_rsp) return -EFAULT;
    } else {
        size_t guest_stack_size = page;
        uint8_t* guest_stack = image.stack_host(guest_stack_size);
        if (!guest_stack) { guest_stack = stack_base; guest_stack_size = page; }
        const int stack_status = maxps4::initialize_guest_stack(guest_stack, guest_stack_size, initial_rip, page, initial_rsp);
        if (stack_status) return stack_status;
    }
    engine->probe.exited = false;
    engine->probe.exit_status = 0;
    { std::lock_guard<std::mutex> guard(engine->probe.exec_lock); engine->probe.exec_requested = false; }
    auto* thread = engine->context->CreateThread(initial_rip, initial_rsp);
    if (!thread) return -ENOMEM;
    struct DestroyThread {
        FEXCore::Context::Context* context;
        FEXCore::Core::InternalThreadState* thread;
        ~DestroyThread() { context->DestroyThread(thread); }
    } destroy {engine->context.get(), thread};
    auto& state = thread->CurrentFrame->State;
    // Static TLS: FS base is the host address of the image's TCB (variant II).
    const auto* tcb = image.thread_pointer_host();
    if (const int prepared = setup.prepare(thread, initial_rip, initial_rsp, reinterpret_cast<uintptr_t>(tcb)))
        return prepared;
    auto& observed = engine->cpu_report;
    observed.entry = image.entry();
    observed.rsp_alignment = state.gregs[FEXCore::X86State::REG_RSP] & 15;
    observed.entry_matches = state.rip == initial_rip;
    observed.zero_integer_registers = 1;
    for (size_t i = 0; i < std::size(state.gregs); ++i)
        if (i != FEXCore::X86State::REG_RSP && state.gregs[i]) observed.zero_integer_registers = 0;
    if (ps4_entry) {
        uint32_t argc = 0;
        std::memcpy(&argc, reinterpret_cast<const void*>(initial_rsp), sizeof(argc));
        observed.argc = argc; // EntryParams; no SysV argv/envp/auxv.
    } else {
        uint64_t stack_words[9]{};
        std::memcpy(stack_words, reinterpret_cast<const void*>(initial_rsp), sizeof(stack_words));
        observed.argc = stack_words[0];
        observed.argv_env_null = stack_words[1] == 0 && stack_words[2] == 0;
        observed.page_size = stack_words[4];
        observed.auxv_valid = stack_words[3] == 6 && stack_words[5] == 9 &&
            stack_words[6] == state.rip && stack_words[7] == 0 && stack_words[8] == 0;
    }
    // mmap can reuse a previous image's address. The context retains a shared
    // L3 guest-to-host cache across threads: discard those old translations
    // without allocating another iOS JIT buffer. All engine execution is locked.
    if (!persistent_frame || !engine->frame_code_cached) engine->context->ClearCodeCache(thread, false);
    engine->frame_code_cached = persistent_frame;
    engine->last_fault = {};
    {
        // General images may create guest threads; all are joined before the
        // guard (which owns the signal handlers) goes away.
        std::optional<GuestThreads> threads;
        if (ps4_entry && engine->probe.kernel)
            threads.emplace(engine->context.get(), engine->signals.GetConfig(), image,
                            engine->system_memory, engine->libkernel.threads(), page);
        engine->probe.threads = threads ? &*threads : nullptr;
        GuestFaultGuard guard(engine->context.get(), thread, engine->signals.GetConfig(), engine->time_limit_ms,
                              true, [&threads, engine] {
                                  engine->probe.stop_told_ns = ProbeAddressSpace::now_ns();
                                  if (threads) threads->interrupt();
                              }, &engine->stop_requested,
                              [engine,stack_base,page](uint64_t a,size_t n,uint32_t p) {
                                  if (engine->system_memory.permitted(a,n,p)) return true;
                                  const auto low=reinterpret_cast<uintptr_t>(stack_base);
                                  return a>=low && a-low<=page && n<=page-(a-low) && !(p&~6u);
                              });
        { std::lock_guard sampling(engine->sample_lock); engine->main_guard = &guard; }
        std::atomic<bool> profiled {false};
        std::thread profiler;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
        if (engine->profiling.load()) {
            engine->profile.clear();
            profiler = std::thread([engine, &guard, &profiled] { engine->profile.run(guard, profiled); });
        }
#endif
        // The app runs this on a libdispatch worker thread, which blocks SIGURG:
        // the stop (and sampling) signal then never lands in this thread's JIT
        // code, and a game spinning there without HLE calls never stopped.
        sigset_t urgent, saved;
        sigemptyset(&urgent); sigaddset(&urgent, SIGURG);
        ::pthread_sigmask(SIG_UNBLOCK, &urgent, &saved);
        // The main guest thread is suspendable too (GuestControls).
        GuestControl main_control;
        main_control.reset(ProbeAddressSpace::guest_thread, thread->CurrentFrame->State.gregs[FEXCore::X86State::REG_RSP],
                           thread->CurrentFrame->State.rip);
        main_control.host.store(::pthread_self());
        main_control.fex.store(thread);
        GuestControls::add(&main_control);
        GuestControls::self = &main_control;
        engine->context->ExecuteThread(thread);
        GuestControls::self = nullptr;
        GuestControls::remove(&main_control);
        ::pthread_sigmask(SIG_SETMASK, &saved, nullptr);
        // Stopped while this thread (the sampled one) still exists.
        profiled = true;
        if (profiler.joinable()) profiler.join();
        { std::lock_guard sampling(engine->sample_lock); engine->main_guard = nullptr; }
        int signal = guard.signal.load();
        if (!signal && ran_into_no_code(*thread->CurrentFrame)) {
            signal = SIGSEGV;
            guard.code = SEGV_ACCERR; guard.address = state.rip;
        }
        // scePthreadExit on the main thread: the other threads carry on.
        const bool main_exit = threads && !signal && threads->main_thread_exited();
        if (main_exit) threads->wait();
        maxps4_fex_guest_fault child {};
        if (threads) threads->finish();
        engine->probe.threads = nullptr;
        if (main_exit && threads->expired() && !engine->probe.exited) signal = SIGURG;
        // A child's exit function stops the main thread with SIGURG: not a timeout.
        if (signal == SIGURG && engine->probe.exited) signal = 0;
        // RIP is the guest position FEX last stored (block granularity).
        if (threads && threads->faulted(child)) { engine->last_fault = child; signal = child.signal; }
        else if (signal) engine->last_fault = guest_fault(signal, guard.code, guard.address, state,
            [&](uint64_t a, void* d, size_t n) {
                if (engine->system_memory.read(a, d, n)) return true;
                const auto* host = image.translate(a, n, 4); // The image, its stack included.
                if (host) std::memcpy(d, host, n);
                return host != nullptr;
            });
        // A fault RIP inside an HLE relay (the instruction after its SYSCALL is
        // its RET): name the function, whose return went wrong.
        engine->fault_note.clear();
        if (signal && !(threads && child.signal)) { guard.describe(engine->last_fault); engine->fault_note += guard.host_detail(); }
        if (signal && threads && child.signal) engine->fault_note += threads->fault_detail();
        if (signal && engine->last_fault.host_pc) {
            char line[260];
            const auto& f = engine->last_fault;
            std::snprintf(line, sizeof line, "[MaxPS4] faute côté hôte : PC 0x%llx (%s) · LR 0x%llx · RIP invité exact 0x%llx\n",
                          (unsigned long long)f.host_pc, f.host_where == 1 ? "code JIT" : "dispatcher FEX",
                          (unsigned long long)f.host_lr, (unsigned long long)f.exact_rip);
            engine->fault_note += line;
        }
        if (signal && engine->last_fault.thread_entry) {
            char line[200];
            std::snprintf(line, sizeof line, "[MaxPS4] faute dans un thread secondaire : entrée 0x%llx · pile initiale 0x%llx\n",
                          (unsigned long long)engine->last_fault.thread_entry, (unsigned long long)engine->last_fault.thread_rsp);
            engine->fault_note += line;
        }
        if (signal) {
            const uint64_t rip = engine->last_fault.rip;
            auto found = std::upper_bound(image.hle_thunks().begin(), image.hle_thunks().end(), rip,
                [](uint64_t value, const maxps4::OrbisLinker::Thunk& thunk) { return value < thunk.address; });
            if (found != image.hle_thunks().begin() && rip - (--found)->address < maxps4::OrbisLinker::thunkSize) {
                std::string name;
                if (found->token >= maxps4::missing_import_token) {
                    const uint32_t stub = found->token - maxps4::missing_import_token;
                    name = stub < engine->missing_imports.size() ? "(absente) " + engine->missing_imports[stub] : "(absente)";
                } else {
                    const char* known = service_name(static_cast<maxps4::PS4KernelService>(found->token));
                    name = known ? known : "service " + std::to_string(found->token);
                }
                engine->fault_note += "[MaxPS4] RIP dans le relais HLE de " + name + " (au retour de cette fonction)\n";
            }
            engine->fault_note += maxps4::read_game_watches(engine->probe.watches,
                [&](uint64_t at, void* out, size_t n) { return engine->probe.memory && engine->probe.memory->read(at, out, n); });
        }
        if (signal) {
            engine->frame_code_cached = false;
            return signal == SIGURG ? (engine->stop_requested.load() ? -ECANCELED : -ETIMEDOUT) :
                signal == SIGSEGV || signal == SIGBUS ? -EFAULT : -EILSEQ;
        }
        // The last thread ended after the main thread's scePthreadExit: exit(0).
        if (main_exit) engine->probe.exited = true;
    }
    if (engine->probe.callback_error) return engine->probe.callback_error;
    if (submission) {
        const auto snapshot = maxps4::gpu::snapshotPM4(image, submission->address, submission->count);
        if (snapshot.error) return snapshot.error;
        std::memcpy(submission->words, snapshot.words.data(), snapshot.words.size() * sizeof(uint32_t));
        *submission->written = snapshot.words.size();
    }
    *result = state.gregs[FEXCore::X86State::REG_RAX];
    observed.rax = *result;
    observed.exited = engine->probe.exited ? 1 : 0;
    observed.exit_status = engine->probe.exit_status;
    observed.completed = 1;
#if defined(VIXL_SIMULATOR)
    *backend = MAXPS4_CPU_FEX_ARM64_SIMULATOR;
#else
    *backend = MAXPS4_CPU_FEX_ARM64_JIT;
#endif
    return 0;
}
int32_t runELF(maxps4_fex_engine *engine,
    const uint8_t *file, size_t length, uint32_t budget, uint64_t *result,
    uint32_t *backend, uint64_t *entry, const PM4Request* submission) {
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (entry) *entry = 0;
    if (!engine || !result || !backend || !entry) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    // iOS uses the bounded Darwin ELF execution path after verified InitCore.
    try {
    maxps4::GuestELF image;
    const int loaded = image.load(file, length, budget);
    if (loaded) return loaded;
    *entry = image.entry();
    if (submission) {
        if ((submission->address & 3U) ||
            submission->address > UINT64_MAX - submission->count * 4) return -EINVAL;
        if (!image.translate(submission->address, submission->count * 4, 4)) return -EFAULT;
        // The CPU may produce PM4 in initially zero-filled RW data. Interpret
        // only after FEX completes; range/permissions are checked before execution.
    }
    return executeImage(engine, image, result, backend, submission);
    } catch (const std::bad_alloc&) { return -ENOMEM; }
}


} // namespace
extern "C" int32_t maxps4_fex_engine_stage_ps4(maxps4_fex_engine* engine,
    const uint8_t* file, size_t length, uint64_t* entry, uint32_t* segments, uint32_t* blockers) {
    if (entry) *entry = 0;
    if (segments) *segments = 0;
    if (blockers) *blockers = 0;
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->libkernel.reset();
    engine->linker.reset();
    engine->staged_ps4.clear();
    engine->orbis_admitted = false; engine->frame = {}; engine->frame_sequence = 0; engine->frame_code_cached = false;
    if (!entry || !segments || !blockers) return -EINVAL;
    const int error = engine->staged_ps4.stage_ps4(file, length);
    if (error) return error;
    *entry = engine->staged_ps4.entry();
    *segments = static_cast<uint32_t>(engine->staged_ps4.segments().size());
    *blockers = engine->staged_ps4.ps4_blockers();
    std::fprintf(stderr, "MaxPS4 PS4 native staging: entry=0x%llx segments=%u blockers=0x%x; CPU not dispatched\n",
        static_cast<unsigned long long>(*entry), *segments, *blockers);
    return 0;
}
extern "C" int32_t maxps4_fex_engine_link_ps4(maxps4_fex_engine* engine,
    const uint8_t* file, size_t length, uint32_t budget, uint64_t* entry, uint32_t* imports) {
    if (entry) *entry = 0;
    if (imports) *imports = 0;
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->libkernel.reset();
    engine->dynamic_ps4.reset();
    engine->linker.reset();
    engine->staged_ps4.clear();
    engine->orbis_admitted = false; engine->frame = {}; engine->frame_sequence = 0; engine->frame_code_cached = false;
    if (!entry || !imports) return -EINVAL;
    const int error = engine->linker.load(engine->staged_ps4,file,length,budget);
    if (error) return error;
    *entry = engine->staged_ps4.entry();
    *imports = static_cast<uint32_t>(engine->linker.imports().size());
    return 0;
}
extern "C" int32_t maxps4_fex_engine_run_linked_ps4(maxps4_fex_engine* engine,
    uint64_t* result, uint32_t* backend, uint64_t* entry, uint32_t* calls) {
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (entry) *entry = 0;
    if (calls) *calls = 0;
    if (!engine || !result || !backend || !entry || !calls) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    if (engine->linker.imports().empty()) return -EFAULT;
    try {
        const int error = executeImage(engine,engine->staged_ps4,result,backend,nullptr,true);
        if (error) return error;
    } catch (const std::bad_alloc&) { return -ENOMEM; }
    *entry = engine->staged_ps4.entry();
    *calls = engine->probe.calls;
    return 0;
}
namespace {
// Validates the C module table into linker inputs; libkernel is provided by
// HLE: one synthesized trampoline per implemented NID, identity
// libkernel/libkernel version 1 (as resolve_libkernel). Services only general
// images get are offered when `general`; scePthreadExit's trampoline ends
// with HLT: FEX goes on after a SYSCALL whatever the handler sets in RIP.
// A SELF with plaintext blocks (homebrew fSELF) is linked as its plain ELF,
// kept in `plain` until the image is prepared; an encrypted one is refused
// with `why`.
int orbisInputs(const maxps4_orbis_module* modules, size_t count, bool general,
    std::vector<std::vector<uint8_t>>& plain, std::string& why,
    std::vector<maxps4::OrbisLinker::Input>& inputs, std::vector<maxps4::OrbisLinker::HLE>& hle,
    std::vector<std::string>* missing = nullptr, const std::set<std::string>* private_exports = nullptr) {
    for (size_t i=0;i<count;++i) {
        const auto& m = modules[i];
        if (!m.path || !m.bytes || m.dependency_count > 128 ||
            (m.dependency_count && !m.dependencies)) return -EINVAL;
        if (::strnlen(m.path,256)>255 || m.size>maxps4::OrbisMetadata::fileLimit) return -E2BIG;
        const uint8_t* bytes = m.bytes;
        size_t size = m.size;
        std::vector<uint8_t> elf;
        const int unwrapped = maxps4::SelfImage::unwrap(bytes,size,elf,why);
        if (unwrapped < 0) { why = std::string(m.path) + ": " + why; return unwrapped; }
        if (unwrapped) {
            plain.push_back(std::move(elf)); // Moving keeps the buffer where it is.
            bytes = plain.back().data();
            size = plain.back().size();
        }
        maxps4::OrbisLinker::Input in{{{m.path,{}},bytes,size},m.load_bias};
        in.privateExports = private_exports && private_exports->count(m.path);
        for (size_t j=0;j<m.dependency_count;++j) {
            if (!m.dependencies[j] || ::strnlen(m.dependencies[j],256)>255) return -EINVAL;
            in.file.request.dependencies.emplace_back(m.dependencies[j]);
        }
        inputs.push_back(std::move(in));
    }
    size_t exported = 0;
    const auto* kernel_exports = maxps4::libkernel_exports(exported);
    for (size_t i=0;i<exported;++i) {
        const auto& e = kernel_exports[i];
        // Data objects and guest routines serve the libc of general images.
        if (!general && (maxps4::general_only(e.service) || e.data || e.code)) continue;
        maxps4::OrbisLinker::Identity id{e.nid,e.library,e.module ? e.module : e.library,1,1,uint8_t(e.data ? 1 : 2)};
        if (e.data) { hle.push_back({id,0,e.data}); continue; }
        // libScePosix, a library of the libkernel module, exports libkernel's
        // functions under the same NIDs (Unreal Engine games import
        // pthread_mutex_init and others there).
        auto posix_alias = [&](maxps4::OrbisLinker::HLE h) {
            if (std::strcmp(e.library, "libkernel")) return;
            h.identity.library = "libScePosix";
            hle.push_back(std::move(h));
        };
        if (e.code) {
            hle.push_back({id,0,0,false,std::vector<uint8_t>(e.code,e.code+e.code_size)});
            posix_alias(hle.back());
            continue;
        }
        const uint32_t token = static_cast<uint32_t>(e.service) | (e.posix ? maxps4::posix_token : 0) |
            (!e.posix && !std::strncmp(e.name, "pthread_", 8) ? maxps4::pthread_token : 0);
        hle.push_back({id,0,token,e.noreturn || e.service == maxps4::PS4KernelService::thread_exit});
        posix_alias(hle.back());
    }
    if (!missing) return 0;
    // Boot probe: stub what neither the given modules' libraries nor the HLE
    // above provide, with the import's own identity.
    std::vector<maxps4::OrbisMetadata> metadata(count);
    std::set<std::string> exported_libraries;
    for (size_t i=0;i<count;++i) {
        if (!metadata[i].parse(modules[i].bytes,modules[i].size)) {
            why = std::string(modules[i].path) + ": " + metadata[i].error;
            return -ENOEXEC;
        }
        for (const auto& l : metadata[i].libraries) if (l.exported) exported_libraries.insert(l.name);
    }
    // libSceLibcInternal imports that libc.prx exports are linked to it (OrbisLinker).
    std::set<std::string> libc_nids;
    for (const auto& m : metadata)
        for (const auto& s : m.symbols) if (s.defined && s.library == "libc") libc_nids.insert(s.nid);
    // The linker matches library and module: an import the HLE lists under
    // another module still needs its stub.
    std::set<std::tuple<std::string,std::string,std::string>> provided;
    for (const auto& h : hle) provided.insert({h.identity.nid,h.identity.library,h.identity.module});
    std::set<maxps4::OrbisLinker::Identity> stubs;
    for (const auto& m : metadata)
        for (const auto& s : m.symbols)
            if (!s.defined && !s.nid.empty() && (s.kind == 1 || s.kind == 2) &&
                !exported_libraries.count(s.library) && !provided.count({s.nid,s.library,s.module}) &&
                !(s.library == "libSceLibcInternal" && libc_nids.count(s.nid)))
                stubs.insert({s.nid,s.library,s.module,s.libraryVersion,s.moduleVersion,s.kind});
    for (const auto& id : stubs) {
        if (id.type == 1) { hle.push_back({id,0,64}); continue; }
        hle.push_back({id,0,maxps4::missing_import_token + uint32_t(missing->size())});
        missing->push_back(id.library + " " + id.nid);
    }
    return 0;
}
}
extern "C" int32_t maxps4_fex_engine_prepare_orbis_general(maxps4_fex_engine* engine,
    const maxps4_orbis_module* modules, size_t count, const char* root,
    uint64_t* relocation, char* diagnostic, size_t capacity) {
    if (diagnostic && capacity) diagnostic[0] = 0;
    if (relocation) *relocation = 0;
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->libkernel.reset(); engine->dynamic_ps4.reset(); engine->linker.reset();
    engine->staged_ps4.clear(); engine->orbis_admitted = false; engine->frame = {}; engine->frame_sequence = 0; engine->frame_code_cached = false;
    auto message = [&](const std::string& text) {
        if (diagnostic && capacity) std::snprintf(diagnostic,capacity,"%s",text.c_str());
    };
    if (!modules || !count || count > 128 || !root || !relocation || !diagnostic || capacity < 2)
        return -EINVAL;
    if (::strnlen(root,256)>255) return -E2BIG;
    try {
        std::vector<maxps4::OrbisLinker::Input> inputs;
        std::vector<maxps4::OrbisLinker::HLE> hle;
        std::vector<std::vector<uint8_t>> plain;
        std::string why;
        std::vector<std::string> missing;
        const int collected = orbisInputs(modules,count,true,plain,why,inputs,hle,
            engine->import_probe ? &missing : nullptr, &engine->private_export_modules);
        if (collected) { message(why); return collected; }
        engine->missing_imports = std::move(missing);
        engine->missing_reported = std::vector<std::atomic<uint32_t>>(engine->missing_imports.size());
        std::string reason;
        uint64_t moved = 0;
        int status = engine->staged_ps4.prepare_orbis_general(inputs,hle,root,reason,moved);
        if (!status) {
            // HLE data objects (stack guard, __progname, errno cells) and the
            // process parameters libc asks libkernel for.
            size_t exported = 0;
            const auto* kernel_exports = maxps4::libkernel_exports(exported);
            for (const auto& object : engine->staged_ps4.data_objects())
                for (size_t i = 0; i < exported; ++i)
                    if (kernel_exports[i].data && object.nid == kernel_exports[i].nid &&
                        !engine->libkernel.initialize_data(kernel_exports[i].service, object.address, object.size)) {
                        reason = "HLE data object " + object.nid + " could not be initialized";
                        status = -EFAULT;
                    }
            engine->libkernel.set_process_param(engine->staged_ps4.process_param());
            std::vector<maxps4::PS4Libkernel::LoadedModule> loaded;
            for (const auto& record : engine->staged_ps4.module_records()) {
                maxps4::PS4Libkernel::LoadedModule module{record.name, record.base, record.end,
                    record.eh_frame_hdr, record.eh_frame_hdr_size, {}, {}};
                for (const auto& [nid, address] : record.exports) module.exports.emplace(nid, address);
                for (const auto& s : record.segments) module.segments.push_back({s.address, s.size, s.protection});
                loaded.push_back(std::move(module));
            }
            engine->libkernel.set_modules(std::move(loaded));
            // A game's libc writes into the objects behind its mutexes and
            // conditions (PS4Threads::set_object_arena): give them memory.
            constexpr uint64_t arena = 4 * 1024 * 1024;
            uint64_t objects = 0;
            if (!status && engine->dynamic_ps4.place(0, arena, 0, 3, false, objects)) {
                reason = "synchronization object arena could not be mapped";
                status = -ENOMEM;
            }
            if (!status) engine->libkernel.threads().set_object_arena(objects, arena);
            if (status) engine->staged_ps4.clear();
        }
        message(status ? reason : "SCE image linked and identity-mapped; execution not attempted");
        engine->orbis_admitted = status == 0;
        if (!status) *relocation = engine->relocation = moved;
        return status;
    } catch (const std::bad_alloc&) { message("Orbis allocation failed"); return -ENOMEM; }
}
extern "C" int32_t maxps4_fex_engine_set_exit_link_trace(maxps4_fex_engine* engine, uint32_t enabled) {
    if (!engine || enabled > 1) return -EINVAL;
    maxps4::exit_link_trace_enabled().store(enabled != 0, std::memory_order_relaxed);
    return 0;
}
extern "C" int32_t maxps4_fex_engine_set_import_probe(maxps4_fex_engine* engine, uint32_t enabled) {
    if (!engine || enabled > 2) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->import_probe = enabled != 0;
    engine->import_trace = enabled == 1;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_prepare_orbis(maxps4_fex_engine* engine,
    const maxps4_orbis_module* modules, size_t count, const char* root,
    uint32_t budget, char* diagnostic, size_t capacity) {
    if (diagnostic && capacity) diagnostic[0] = 0;
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->libkernel.reset(); engine->dynamic_ps4.reset(); engine->linker.reset();
    engine->staged_ps4.clear(); engine->orbis_admitted = false; engine->frame = {}; engine->frame_sequence = 0; engine->frame_code_cached = false;
    auto message = [&](const std::string& text) {
        if (diagnostic && capacity) std::snprintf(diagnostic,capacity,"%s",text.c_str());
    };
    if (!modules || !count || count > 128 || !root || !diagnostic || capacity < 2)
        return -EINVAL;
    if (::strnlen(root,256)>255) return -E2BIG;
    try {
        std::vector<maxps4::OrbisLinker::Input> inputs;
        std::vector<maxps4::OrbisLinker::HLE> hle;
        std::vector<std::vector<uint8_t>> plain;
        std::string why;
        const int collected = orbisInputs(modules,count,false,plain,why,inputs,hle);
        if (collected) { message(why); return collected; }
        maxps4::OrbisLinker::Image linked;
        std::string reason;
        if (!maxps4::OrbisLinker::link(inputs,hle,linked,reason)) {
            message(reason); return -ENOEXEC;
        }
        const int status = engine->staged_ps4.prepare_orbis(linked,root,budget,reason);
        message(status ? reason : "SCE image linked, mapped and CPU-admitted; execution not attempted");
        engine->orbis_admitted = status == 0;
        return status;
    } catch (const std::bad_alloc&) { message("Orbis allocation failed"); return -ENOMEM; }
}
extern "C" int32_t maxps4_fex_engine_configure_frame(maxps4_fex_engine* engine,
    uint64_t pixels, uint64_t input, uint32_t width, uint32_t height) {
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->frame = {}; engine->frame_sequence = 0; engine->frame_code_cached = false;
    if (!engine->orbis_admitted) return -EFAULT;
    const maxps4::GuestFrame candidate{pixels,input,width,height};
    const int status = candidate.validate(engine->staged_ps4);
    if (!status) engine->frame = candidate;
    return status;
}
extern "C" int32_t maxps4_fex_engine_step_frame(maxps4_fex_engine* engine,
    uint32_t buttons, uint8_t* pixels, size_t capacity, uint64_t* sequence, uint32_t* backend) {
    if (sequence) *sequence = 0;
    if (backend) *backend = 0;
    if (!engine || !pixels || !sequence || !backend) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    if (!engine->orbis_admitted) return -EFAULT;
    // Validate every output before dispatch: failures never publish partial frames.
    const int valid = engine->frame.validate(engine->staged_ps4);
    if (valid) return valid;
    if (capacity != engine->frame.bytes() || (buttons & ~31u)) return -EINVAL;
    if (engine->stage != MAXPS4_FEX_DISPATCHER_INITIALIZED) return -EAGAIN;
    try {
        const int input_status = engine->frame.setInput(engine->staged_ps4,buttons);
        if (input_status) return input_status;
        uint64_t result = 0; uint32_t cpu = 0;
        const int status = executeImage(engine,engine->staged_ps4,&result,&cpu,nullptr,false,true);
        if (status) { engine->orbis_admitted = false; engine->frame = {}; return status; }
        const int copied = engine->frame.snapshot(engine->staged_ps4,pixels,capacity);
        if (copied) return copied;
        *sequence = ++engine->frame_sequence; *backend = cpu;
        return 0;
    } catch (const std::bad_alloc&) {
        engine->orbis_admitted = false; engine->frame = {}; return -ENOMEM;
    }
}
extern "C" int32_t maxps4_fex_engine_v4_preflight(maxps4_fex_engine* engine,
    uint64_t entry, uint64_t stack, size_t stack_bytes) {
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    if (engine->stage != MAXPS4_FEX_DISPATCHER_INITIALIZED) return -EAGAIN;
    const uint8_t* executable = nullptr;
    const uint8_t* writable_stack = nullptr;
    return engine->v4_execution_gate.preflight(entry,stack,stack_bytes,
                                               executable,writable_stack);
}
extern "C" int32_t maxps4_fex_engine_run_orbis(maxps4_fex_engine* engine,
    uint64_t* result, uint32_t* backend, uint64_t* entry) {
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (entry) *entry = 0;
    if (!engine || !result || !backend || !entry) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    if (!engine->orbis_admitted) return -EFAULT;
    try {
        const int status = executeImage(engine,engine->staged_ps4,result,backend,nullptr);
        if (!status) *entry = engine->staged_ps4.entry();
        return status;
    } catch (const std::bad_alloc&) { return -ENOMEM; }
}
extern "C" int32_t maxps4_fex_test_ps4_libkernel(maxps4_ps4_elf_test_report* report) {
    if (!report) return -EINVAL;
    *report = {};
    report->open_status = report->load_status = report->link_status =
        report->initialize_status = report->execute_status = report->read_status =
        report->verification_status = -ECANCELED;
    report->jit_regions_before = maxps4_jit_leases();
    maxps4_fex_engine* engine = nullptr;
    // Scope owns the engine even when fixture construction throws. The public
    // execution APIs remain the sole path to CPU dispatch and kernel services.
    int32_t status = [&]() -> int32_t {
        auto fail = [&](int32_t code, const char* operation, const char* detail = "") {
            std::snprintf(report->error, sizeof(report->error), "%s: %d %s", operation, code, detail);
            return code;
        };
        try {
            const auto file = maxps4_ps4_synthetic::minimal();
            report->open_status = maxps4_fex_engine_open(&engine);
            if (report->open_status) return fail(report->open_status, "open FEX");
            uint32_t blockers = 0;
            report->load_status = maxps4_fex_engine_stage_ps4(engine, file.data(), file.size(),
                &report->entry, &report->segments, &blockers);
            if (report->load_status) return fail(report->load_status, "load Orbis ELF");
            uint64_t linked_entry = 0;
            report->link_status = maxps4_fex_engine_link_ps4(engine, file.data(), file.size(),
                10, &linked_entry, &report->imports);
            {
                std::lock_guard lock(runtime_lock);
                if (report->link_status)
                    return fail(report->link_status, "link NID/RELA", engine->linker.diagnostic().c_str());
                if (engine->linker.imports().size() == 1)
                    report->resolved_service = static_cast<uint32_t>(engine->linker.imports()[0].service);
            }
            const auto self = maxps4_ps4_resolve_libkernel("aI+OeCz8xrQ", "libkernel", "libkernel", 1);
            if (!self || report->resolved_service != self || linked_entry != report->entry)
                return fail(-ENOENT, "resolve scePthreadSelf NID");
            report->initialize_status = maxps4_fex_engine_initialize(engine);
            if (report->initialize_status) return fail(report->initialize_status, "initialize FEX ARM64 JIT");
            uint64_t executed_entry = 0;
            report->execute_status = maxps4_fex_engine_run_linked_ps4(engine,
                &report->rax, &report->backend, &executed_entry, &report->calls);
            if (report->execute_status) return fail(report->execute_status, "execute linked ELF");
            uint8_t output[16]{};
            report->read_status = maxps4_fex_engine_read_ps4(engine,
                maxps4_ps4_synthetic::data + 0x100, output, sizeof(output));
            if (report->read_status) return fail(report->read_status, "read guest memory");
            for (size_t i = 0; i < 8; ++i) {
                report->final_memory |= uint64_t(output[i]) << (8 * i);
                report->kernel_return |= uint64_t(output[8 + i]) << (8 * i);
            }
            // Both stores follow CALL/RET. The second value is observed before
            // ADD, the first after ADD. Neither is assigned by this harness.
            report->resumed = report->calls == 1 && report->kernel_return == 1 &&
                report->final_memory == 2 && report->rax == 2 && executed_entry == report->entry;
            report->verification_status = report->resumed &&
                (report->backend == MAXPS4_CPU_FEX_ARM64_JIT ||
                 report->backend == MAXPS4_CPU_FEX_ARM64_SIMULATOR) ? 0 : -EIO;
            if (report->verification_status) return fail(report->verification_status, "verify call/return/stores");
            return 0;
        } catch (const std::bad_alloc&) { return fail(-ENOMEM, "allocate ELF/FEX"); }
    }();
    if (engine) {
        {
            std::lock_guard lock(runtime_lock);
            engine->libkernel.reset();
            engine->dynamic_ps4.reset();
            engine->linker.reset();
            engine->staged_ps4.clear();
            engine->orbis_admitted = false; engine->frame = {}; engine->frame_sequence = 0; engine->frame_code_cached = false;
            report->guest_segments_after = static_cast<uint32_t>(engine->staged_ps4.segments().size());
        }
        maxps4_fex_engine_close(engine);
    }
    report->jit_regions_after = maxps4_jit_leases();
    if (!status && (report->guest_segments_after || report->jit_regions_after != report->jit_regions_before)) {
        status = -EBUSY;
        std::snprintf(report->error, sizeof(report->error), "cleanup: guest segments=%u, RX/RW leases=%u (before=%u)",
            report->guest_segments_after, report->jit_regions_after, report->jit_regions_before);
    }
    return status;
}
extern "C" int32_t maxps4_fex_engine_run_staged_ps4(maxps4_fex_engine* engine,
    uint32_t budget, uint64_t* result, uint32_t* backend, uint64_t* entry) {
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (entry) *entry = 0;
    if (!engine || !result || !backend || !entry) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    try {
        const int admitted = engine->staged_ps4.admit_staged_cpu(budget);
        if (admitted) return admitted;
        const int status = executeImage(engine, engine->staged_ps4, result, backend, nullptr);
        if (!status) *entry = engine->staged_ps4.entry();
        return status;
    } catch (const std::bad_alloc&) { return -ENOMEM; }
}
extern "C" int64_t maxps4_fex_engine_mount_app0(maxps4_fex_engine* engine, const char* directory) {
    if (!engine) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    std::lock_guard lock(runtime_lock);
    if (engine->staged_ps4.segments().empty()) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    return engine->libkernel.mount_app0(directory);
}
extern "C" int32_t maxps4_fex_engine_set_update(maxps4_fex_engine* engine, const char* directory) {
    if (!engine) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->update_directory = directory ? directory : "";
    return 0;
}
extern "C" int32_t maxps4_fex_engine_load_game(maxps4_fex_engine* engine, const char* directory,
    uint64_t* relocation, char* diagnostic, size_t capacity) {
    if (relocation) *relocation = 0;
    if (diagnostic && capacity) diagnostic[0] = 0;
    if (!engine || !directory) return -EINVAL;
    auto report = [&](const std::string& text) {
        if (diagnostic && capacity) { const size_t n = std::min(capacity - 1, text.size()); std::memcpy(diagnostic, text.data(), n); diagnostic[n] = 0; }
    };
    struct Module { std::string name; std::vector<uint8_t> bytes; maxps4::OrbisMetadata metadata;
                    std::vector<std::string> dependencies; std::vector<const char*> pointers;
                    bool optional = false; };
    try {
        engine->launcher_target.clear();
        const std::filesystem::path root(directory), update(engine->update_directory);
        std::error_code error;
        // PRX files of /app0/sce_module and of the root of /app0 (loaded by the
        // game through sceKernelLoadStartModule, e.g. MK Legacy Kollection's
        // /app0/pancake_libretro_ps4.prx); the update's replace the game's of
        // the same name and add its own (maxps4_app_modules.h).
        struct File { std::filesystem::path path; bool optional; std::string as; };
        std::vector<File> files;
        for (const auto& found : maxps4::discover_app_modules(root, update)) files.push_back({found.path, found.root_level, {}});
        std::filesystem::path eboot = !update.empty() && std::filesystem::exists(update / "eboot.bin", error) ? update / "eboot.bin" : root / "eboot.bin";
        // The executable a previous run's sceSystemServiceLoadExec named.
        if (engine->exec_set) {
            std::string name = engine->exec_path;
            if (name.rfind("/app0/", 0) == 0) name.erase(0, 6);
            const std::filesystem::path relative(name);
            if (name.empty() || name.find("..") != std::string::npos || relative.is_absolute()) {
                if (diagnostic && capacity) std::snprintf(diagnostic, capacity, "sceSystemServiceLoadExec : chemin refusé %s", engine->exec_path.c_str());
                return -ENOENT;
            }
            const auto found = !update.empty() && std::filesystem::is_regular_file(update / relative, error) ? update / relative : root / relative;
            if (!std::filesystem::is_regular_file(found, error)) {
                if (diagnostic && capacity) std::snprintf(diagnostic, capacity, "sceSystemServiceLoadExec : %s introuvable", engine->exec_path.c_str());
                return -ENOENT;
            }
            eboot = found;
        }
        // A launcher eboot that only LoadExecs the real game: boot that game
        // (maxps4_app_modules.h). It keeps the eboot.bin module name.
        if (engine->exec_set) {
            engine->launcher_target = eboot.filename().string();
        } else if (const auto target = maxps4::launcher_target(eboot, root, update); !target.empty()) {
            std::fprintf(stderr, "maxps4: eboot.bin is a launcher (sceSystemServiceLoadExec); booting /app0/%s\n",
                         target.filename().string().c_str());
            engine->launcher_target = target.filename().string();
            eboot = target;
        }
        files.push_back({eboot, false, "eboot.bin"});
        // A root-level file is optional: one that is unreadable, not an ELF/SELF
        // the metadata parser accepts, or not a PRX (0xfe18) is skipped, and the
        // game boots as before. sce_module modules and the eboot stay required.
        std::vector<Module> modules;
        modules.reserve(files.size());
        std::string skipped;
        for (const auto& file : files) {
            Module m;
            m.name = file.as.empty() ? file.path.filename().string() : file.as;
            m.optional = file.optional;
            std::ifstream in(file.path, std::ios::binary);
            if (!in) {
                if (m.optional) { skipped += " " + m.name + " (unreadable)"; continue; }
                report(m.name + ": unreadable"); return -ENOENT;
            }
            m.bytes.assign(std::istreambuf_iterator<char>(in), {});
            if (!m.metadata.parse(m.bytes.data(), m.bytes.size())) {
                if (m.optional) { skipped += " " + m.name + " (" + m.metadata.error + ")"; continue; }
                report(m.name + ": " + m.metadata.error);
                return -ENOEXEC;
            }
            if (m.optional && m.metadata.type != 0xfe18) { skipped += " " + m.name + " (not a PRX)"; continue; }
            modules.push_back(std::move(m));
        }
        // Variants of one module (maxps4_app_modules.h): when nothing imports
        // them, every variant is prepared with private exports and the game's
        // sceKernelLoadStartModule path selects one; otherwise they are not
        // prepared, and LoadStartModule keeps failing for them, as before.
        std::set<std::string> private_exports;
        {
            std::vector<maxps4::ModuleIdentity> identities;
            for (const auto& m : modules) {
                maxps4::ModuleIdentity identity{m.name, {}, m.optional, {}, {}};
                for (const auto& provided : m.metadata.modules) if (provided.exported) { identity.provided = provided.name; break; }
                for (const auto& library : m.metadata.libraries)
                    (library.exported ? identity.exported_libraries : identity.imported_libraries).push_back(library.name);
                identities.push_back(std::move(identity));
            }
            const auto decisions = maxps4::choose_modules(identities);
            std::vector<Module> kept;
            kept.reserve(modules.size());
            for (size_t i = 0; i < modules.size(); ++i) {
                if (decisions[i].choice == maxps4::ModuleChoice::skip) { skipped += " " + modules[i].name + " (" + decisions[i].reason + ")"; continue; }
                if (decisions[i].choice == maxps4::ModuleChoice::private_exports) private_exports.insert(modules[i].name);
                kept.push_back(std::move(modules[i]));
            }
            modules = std::move(kept);
        }
        if (!skipped.empty()) std::fprintf(stderr, "maxps4: /app0 modules skipped:%s\n", skipped.c_str());
        // Providers first: the Orbis linker orders the modules by dependency.
        // 1 MiB aligned, 1 MiB apart, as ps4-orbis-analyze places them.
        auto prepare = [&](bool with_optional) -> int32_t {
            std::vector<Module*> set;
            for (auto& m : modules) if (with_optional || !m.optional) { m.dependencies.clear(); m.pointers.clear(); set.push_back(&m); }
            std::vector<maxps4_orbis_module> table;
            uint64_t bias = 0x400000;
            for (auto* module : set) {
                auto& m = *module;
                for (const auto& needed : m.metadata.needed)
                    for (const auto* other : set)
                        if (other != &m && other->name == needed) m.dependencies.push_back(needed);
                // libSceLibcInternal imports link to libc.prx (OrbisLinker), which
                // must be loaded and initialized first, as the system module is.
                const bool internal = std::any_of(m.metadata.libraries.begin(), m.metadata.libraries.end(),
                    [](const auto& l) { return !l.exported && l.name == "libSceLibcInternal"; });
                if (internal && m.name != "libc.prx" &&
                    std::find(m.dependencies.begin(), m.dependencies.end(), "libc.prx") == m.dependencies.end())
                    for (const auto* other : set)
                        if (other->name == "libc.prx") {
                            // Unless libc.prx needs this module, directly or not (Fios2).
                            std::set<std::string> seen;
                            std::vector<std::string> pending(other->metadata.needed.begin(), other->metadata.needed.end());
                            bool cycle = false;
                            while (!pending.empty() && !cycle) {
                                const std::string name = pending.back(); pending.pop_back();
                                if (!seen.insert(name).second) continue;
                                cycle = name == m.name;
                                for (const auto* next : set)
                                    if (next->name == name) pending.insert(pending.end(), next->metadata.needed.begin(), next->metadata.needed.end());
                            }
                            if (!cycle) m.dependencies.push_back(other->name);
                            break;
                        }
                for (const auto& d : m.dependencies) m.pointers.push_back(d.c_str());
                table.push_back({m.name.c_str(), m.bytes.data(), m.bytes.size(), bias, m.pointers.data(), m.pointers.size()});
                uint64_t end = 0;
                for (const auto& s : m.metadata.segments)
                    if (s.type == 1 || s.type == 0x61000010) end = std::max(end, s.address + s.memsz);
                bias += ((end + 0xfffff) & ~uint64_t{0xfffff}) + 0x100000;
            }
            // Read once by the next preparation, then cleared: other callers of
            // prepare_orbis_general never mark a module.
            engine->private_export_modules = with_optional ? private_exports : std::set<std::string>{};
            const int32_t status = maxps4_fex_engine_prepare_orbis_general(engine, table.data(), table.size(),
                                                                           "eboot.bin", relocation, diagnostic, capacity);
            engine->private_export_modules.clear();
            return status;
        };
        const bool any_optional = std::any_of(modules.begin(), modules.end(), [](const Module& m) { return m.optional; });
        int32_t prepared = prepare(true);
        // A game whose root-level modules do not link still boots as it did
        // before they were loaded (preparation resets the engine first); the
        // reason is kept on stderr. sceKernelLoadStartModule then fails for
        // them, as it always did.
        if (prepared && any_optional) {
            std::fprintf(stderr, "maxps4: /app0 root modules not prepared (%d: %s); retrying without them\n",
                         prepared, diagnostic && capacity ? diagnostic : "");
            prepared = prepare(false);
        }
        if (prepared) return prepared;
        const int64_t mounted = maxps4_fex_engine_mount_app0(engine, root.string().c_str());
        if (mounted) return int32_t(mounted);
        if (!update.empty()) {
            const int64_t overlaid = engine->libkernel.mount_app0_update(update.string().c_str());
            if (overlaid) { report("update: not readable"); return int32_t(overlaid); }
        }
        return 0;
    } catch (const std::bad_alloc&) { return -ENOMEM; }
    catch (const std::filesystem::filesystem_error&) { report("directory not readable"); return -ENOENT; }
}
extern "C" int64_t maxps4_fex_engine_mount(maxps4_fex_engine* engine, const char* guest, const char* directory) {
    if (!engine) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    std::lock_guard lock(runtime_lock);
    if (engine->staged_ps4.segments().empty()) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    return engine->libkernel.mount(guest, directory);
}
extern "C" int32_t maxps4_fex_engine_memory_layout(maxps4_fex_engine* engine, uint64_t* app_area,
    uint64_t* app_area_size, uint64_t* window, uint64_t* window_size, int32_t* app_area_status) {
    if (!engine || !app_area || !app_area_size || !window || !window_size || !app_area_status) return -EINVAL;
    int status = 0;
    maxps4::PS4VirtualMemory::app_area(*app_area, *app_area_size, status);
    *app_area_status = status;
    if (!engine->staged_ps4.heap(*window, *window_size)) *window = *window_size = 0;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_exec_request(maxps4_fex_engine* engine, char* path, size_t path_capacity,
                                                  char* argument, size_t argument_capacity) {
    if (!engine || !path || !path_capacity || !argument || !argument_capacity) return -EINVAL;
    std::lock_guard<std::mutex> guard(engine->probe.exec_lock);
    if (!engine->probe.exec_requested) return 0;
    if (engine->probe.exec_path.size() >= path_capacity || engine->probe.exec_argument.size() >= argument_capacity) return -ENAMETOOLONG;
    std::memcpy(path, engine->probe.exec_path.c_str(), engine->probe.exec_path.size() + 1);
    std::memcpy(argument, engine->probe.exec_argument.c_str(), engine->probe.exec_argument.size() + 1);
    return 1;
}
extern "C" int32_t maxps4_fex_engine_set_exec(maxps4_fex_engine* engine, const char* path, const char* argument) {
    if (!engine) return -EINVAL;
    engine->exec_set = path && *path;
    engine->exec_path = engine->exec_set ? path : "";
    engine->exec_argument = engine->exec_set && argument ? argument : "";
    return 0;
}
extern "C" int32_t maxps4_fex_engine_host_map(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    uint64_t window = 0, window_size = 0;
    if (!engine->staged_ps4.heap(window, window_size)) window = 0;
    // From the PS4 application area to the window: where fixed PS4 mappings go.
    const std::string out = maxps4::PS4VirtualMemory::host_map(maxps4::PS4VirtualMemory::app_area_base,
                                                               window ? window : maxps4::PS4VirtualMemory::app_area_base << 3);
    const size_t n = std::min(out.size(), capacity - 1);
    std::memcpy(text, out.data(), n); text[n] = 0;
    return int32_t(n);
}
extern "C" uint64_t maxps4_fex_engine_spare_address_space(maxps4_fex_engine* engine) {
    return engine ? engine->staged_ps4.spare_address_space() : 0;
}
// argv[0] as the report shows it: its base64 payload ('~' for '=', as CoD's
// launcher writes it) decoded, printable bytes as they are and others as
// \xNN; the raw text when it is not base64.
static std::string readable_argument(const std::string& argument) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string bytes;
    uint32_t bits = 0; int count = 0;
    for (char c : argument) {
        if (c == '~' || c == '=') break;
        const int v = value(c);
        if (v < 0) return argument;
        bits = (bits << 6) | uint32_t(v); count += 6;
        if (count >= 8) { count -= 8; bytes += char((bits >> count) & 0xff); }
    }
    std::string out;
    for (unsigned char c : bytes) {
        if (c >= 0x20 && c < 0x7f) out += char(c);
        else { char hex[5]; std::snprintf(hex, sizeof hex, "\\x%02x", c); out += hex; }
    }
    return out;
}
extern "C" int32_t maxps4_fex_engine_console(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    std::string out = engine->libkernel.console();
    // A launcher eboot.bin booted its game instead (load_game): said first.
    if (!engine->launcher_target.empty())
        out = (engine->exec_set ? "[MaxPS4] relancé par sceSystemServiceLoadExec : /app0/" + engine->launcher_target +
                                  " (argv[0] de " + std::to_string(engine->exec_argument.size()) + " caractères)\n" +
                                  "[MaxPS4] argv[0] décodé : " + readable_argument(engine->exec_argument) + "\n" :
               "[MaxPS4] eboot.bin est un lanceur (sceSystemServiceLoadExec) : démarrage de /app0/" + engine->launcher_target + "\n") +
              engine->game_patches + out;
    else out = engine->game_patches + out;
    out += engine->fault_note;
    {
        // This run asked for a relaunch: why (its argv[0]) and in what state.
        std::lock_guard<std::mutex> guard(engine->probe.exec_lock);
        if (engine->probe.exec_requested)
            out += "[MaxPS4] ce lancement demande à être relancé, argv[0] décodé : " +
                   readable_argument(engine->probe.exec_argument) + "\n" + engine->probe.exec_state;
    }
    if (out.size() >= capacity) out.erase(0, out.size() - (capacity - 1));
    std::memcpy(text, out.data(), out.size()); text[out.size()] = 0;
    return int32_t(out.size());
}
extern "C" int32_t maxps4_fex_engine_moved_mappings(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    std::array<maxps4::PS4VirtualMemory::Moved, maxps4::PS4VirtualMemory::moved_limit> moved {};
    size_t count = 0;
    const size_t total = engine->dynamic_ps4.moved(moved, count);
    std::string out;
    char line[192];
    for (size_t i = 0; i < count; ++i) {
        int used = std::snprintf(line, sizeof(line), "0x%llx + 0x%llx -> 0x%llx (code %d)",
            (unsigned long long)moved[i].hint, (unsigned long long)moved[i].size,
            (unsigned long long)moved[i].result, moved[i].status);
        if (moved[i].window_free || moved[i].host_free)
            used += std::snprintf(line + used, sizeof(line) - size_t(used), " · plus grand trou fenetre %llu Mio, iOS %llu Mio",
                (unsigned long long)(moved[i].window_free >> 20), (unsigned long long)(moved[i].host_free >> 20));
        std::snprintf(line + used, sizeof(line) - size_t(used), "\n");
        if (out.size() + std::strlen(line) >= capacity) break;
        out += line;
    }
    std::memcpy(text, out.data(), out.size()); text[out.size()] = 0;
    return int32_t(std::min<size_t>(total, INT32_MAX));
}
// One call per line, oldest first, from a ring of RecentCall (under recent_lock).
template <size_t N>
static int32_t format_calls(maxps4_fex_engine* engine, const std::array<ProbeAddressSpace::RecentCall, N>& ring,
                            uint64_t next, char* text, size_t capacity) {
    const uint64_t count = std::min<uint64_t>(next, N);
    std::string out;
    char line[256];
    for (uint64_t i = next - count; i < next; ++i) {
        const auto& c = ring[i % N];
        const auto service = static_cast<maxps4::PS4KernelService>(c.service);
        std::string name;
        if (c.service >= maxps4::missing_import_token) {
            const uint32_t stub = c.service - maxps4::missing_import_token;
            name = stub < engine->missing_imports.size() ? "(absente) " + engine->missing_imports[stub] : "(absente)";
        } else {
            const char* known = service_name(service);
            name = known ? known : "service " + std::to_string(c.service);
            if (c.posix) name += " [POSIX: -1 + errno]";
        }
        std::snprintf(line, sizeof(line), "t%llu %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) = 0x%llx%s%s%s\n",
            (unsigned long long)c.thread, name.c_str(), (unsigned long long)c.a0, (unsigned long long)c.a1,
            (unsigned long long)c.a2, (unsigned long long)c.a3, (unsigned long long)c.result,
            c.path[0] ? " \"" : "", c.path, c.path[0] ? "\"" : "");
        if (out.size() + std::strlen(line) >= capacity) break;
        out += line;
    }
    std::memcpy(text, out.data(), out.size()); text[out.size()] = 0;
    return int32_t(count);
}
extern "C" int32_t maxps4_fex_engine_recent_calls(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    std::lock_guard<std::mutex> guard(engine->probe.recent_lock);
    return format_calls(engine, engine->probe.recent, engine->probe.recent_next, text, capacity);
}
extern "C" int32_t maxps4_fex_engine_failed_calls(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    std::lock_guard<std::mutex> guard(engine->probe.recent_lock);
    return format_calls(engine, engine->probe.failed, engine->probe.failed_next, text, capacity);
}
extern "C" int32_t maxps4_fex_engine_opened_files(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    std::lock_guard<std::mutex> guard(engine->probe.recent_lock);
    return format_calls(engine, engine->probe.opened, engine->probe.opened_next, text, capacity);
}
extern "C" int32_t maxps4_fex_engine_missing_imports(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || (!text && capacity)) return -EINVAL;
    // Immutable once loaded; the counts are atomics the running game bumps.
    std::vector<std::pair<uint32_t, size_t>> order;
    for (size_t i = 0; i < engine->missing_imports.size(); ++i)
        order.push_back({engine->missing_reported[i].load(std::memory_order_relaxed), i});
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string out;
    for (const auto& [calls, i] : order) {
        const std::string line = engine->missing_imports[i] + " " + std::to_string(calls) + "\n";
        if (out.size() + line.size() >= capacity) break;
        out += line;
    }
    if (capacity) { std::memcpy(text, out.data(), out.size()); text[out.size()] = 0; }
    return int32_t(order.size());
}
extern "C" int64_t maxps4_fex_engine_add_addcont(maxps4_fex_engine* engine, const char* label, const char* directory) {
    if (!engine) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    std::lock_guard lock(runtime_lock);
    return engine->libkernel.add_addcont(label, directory);
}
extern "C" int32_t maxps4_fex_engine_set_system_language(maxps4_fex_engine* engine, int32_t language) {
    if (!engine || language < 0 || language > 30) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    engine->libkernel.set_system_language(language);
    return 0;
}
extern "C" int64_t maxps4_fex_engine_set_savedata_root(maxps4_fex_engine* engine, const char* directory) {
    if (!engine) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    std::lock_guard lock(runtime_lock);
    if (engine->staged_ps4.segments().empty()) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    return engine->libkernel.set_savedata_root(directory);
}
extern "C" int64_t maxps4_fex_engine_call_libkernel(maxps4_fex_engine* engine, uint32_t service,
    const maxps4_ps4_kernel_call* call, uint64_t guest_thread) {
    if (!engine || !call) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    std::lock_guard lock(runtime_lock);
    if (engine->staged_ps4.segments().empty()) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    const maxps4::PS4KernelCall registers{call->rdi, call->rsi, call->rdx, call->rcx,
        call->r8, call->r9, call->rsp};
    return engine->libkernel.invoke(static_cast<maxps4::PS4KernelService>(service), registers, guest_thread);
}
extern "C" int64_t maxps4_fex_engine_graphics_event_ticket(maxps4_fex_engine* engine,
    uint64_t queue, uint64_t id, uint64_t* ticket) {
    if (ticket) *ticket = 0;
    if (!engine || !ticket) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    return maxps4::ps4::kernel_error(engine->libkernel.threads().graphics_event_ticket(queue, id, *ticket));
}
extern "C" int64_t maxps4_fex_engine_complete_graphics_event(maxps4_fex_engine* engine,
    uint64_t ticket) {
    if (!engine) return maxps4::ps4::kernel_error(maxps4::ps4::inval);
    // Never take runtime_lock: the guest may hold it while waiting for this
    // notification. PS4Threads protects its registration table independently;
    // completion touches no guest memory and no renderer or host pointer.
    return maxps4::ps4::kernel_error(engine->libkernel.threads().graphics_event_complete(ticket));
}
extern "C" int32_t maxps4_fex_engine_videoout_snapshot(maxps4_fex_engine* engine,
    maxps4_videoout_frame* frame, uint8_t* pixels, size_t capacity) {
    if (frame) *frame = {};
    if (!engine || !frame) return -EINVAL;
    return engine->libkernel.videoout().snapshot(*frame, pixels, capacity);
}
extern "C" int32_t maxps4_fex_engine_gnm_backend(maxps4_fex_engine* engine, uint32_t enabled) {
    if (!engine) return -EINVAL;
    return engine->libkernel.graphics().backend(enabled);
}
extern "C" int32_t maxps4_fex_engine_gnm_host_consumer(maxps4_fex_engine* engine,
    void* context, maxps4_gnm_host_consumer consumer) {
    if (!engine) return -EINVAL;
    return engine->libkernel.graphics().host_consumer(context,consumer);
}
extern "C" int32_t maxps4_fex_engine_read_memory(maxps4_fex_engine* engine,
    uint64_t address, void* destination, size_t bytes) {
    if (!engine || !destination || !bytes || bytes > (256ull << 20)) return -EINVAL;
    return engine->system_memory.read(address,destination,bytes) ? 0 : -EFAULT;
}
extern "C" int32_t maxps4_fex_engine_write_memory(maxps4_fex_engine* engine,
    uint64_t address, const void* source, size_t bytes, uint64_t* failed_address) {
    if (failed_address) *failed_address = address;
    if (!engine || !source || !bytes || bytes > (256ull << 20)) return -EINVAL;
    if (failed_address) *failed_address = 0;
    return engine->system_memory.write_gpu_result(address,source,bytes);
}
extern "C" int32_t maxps4_fex_engine_gpu_view(maxps4_fex_engine* engine,
    uint64_t address, size_t bytes, const void** pointer) {
    if (pointer) *pointer=nullptr;
    if (!engine || !pointer || !bytes) return -EINVAL;
    *pointer=engine->system_memory.gpu_view(address,bytes);
    return *pointer ? 0 : -EFAULT;
}
extern "C" int32_t maxps4_fex_engine_videoout_target(maxps4_fex_engine* engine,
    maxps4_videoout_frame* frame, uint64_t* address) {
    if (frame) *frame={};
    if (address) *address=0;
    if (!engine || !frame || !address) return -EINVAL;
    return engine->libkernel.videoout().target(*frame,*address);
}
extern "C" int32_t maxps4_fex_engine_gnm_snapshot(maxps4_fex_engine* engine,
    maxps4_gnm_submission* submission, uint32_t* words, size_t capacity) {
    if (submission) *submission={};
    if (!engine || !submission) return -EINVAL;
    return engine->libkernel.graphics().snapshot(*submission,words,capacity);
}
extern "C" int32_t maxps4_fex_engine_gnm_complete(maxps4_fex_engine* engine, uint64_t ticket, uint32_t success) {
    if (!engine || success>1) return -EINVAL;
    return engine->libkernel.graphics().complete(ticket,success!=0);
}
extern "C" int32_t maxps4_fex_engine_gnm_capture(maxps4_fex_engine* engine, const char* path, uint32_t frames) {
    if (!engine || !path) return -EINVAL;
    return engine->libkernel.graphics().capture_start(path, frames);
}
extern "C" int32_t maxps4_fex_engine_gnm_capture_flip(maxps4_fex_engine* engine, uint64_t address,
    uint32_t width, uint32_t height, char* state, size_t capacity) {
    if (!engine) return -EINVAL;
    const std::string text = engine->libkernel.graphics().capture_flip(address, width, height);
    if (state && capacity) {
        const size_t n = std::min(capacity - 1, text.size());
        std::memcpy(state, text.data(), n);
        state[n] = 0;
    }
    return 0;
}
extern "C" int32_t maxps4_fex_engine_gnm_software_status(maxps4_fex_engine* engine, uint32_t* draws,
    uint32_t* rendered, uint32_t* failed, char* error, size_t capacity) {
    if (!engine) return -EINVAL;
    const auto stats = engine->libkernel.graphics().software_stats();
    if (draws) *draws = stats.draws;
    if (rendered) *rendered = stats.rendered;
    if (failed) *failed = stats.failed;
    if (error && capacity) {
        // Compute dispatches run of those met, then every kind of failure, with its count.
        std::string report;
        if (stats.dispatches) report = "calculs " + std::to_string(stats.dispatchesRun) + "/" + std::to_string(stats.dispatches);
        const std::string failures = stats.failureReport();
        if (!failures.empty()) report += (report.empty() ? "" : " · ") + failures;
        const size_t n = std::min(capacity - 1, report.size());
        std::memcpy(error, report.data(), n);
        error[n] = 0;
    }
    return 0;
}
extern "C" void maxps4_fex_engine_pad_latency(maxps4_fex_engine* engine, uint64_t* reads, uint64_t* total_us, uint64_t* most_us) {
    if (engine && reads && total_us && most_us) engine->libkernel.pad().latency(*reads, *total_us, *most_us);
}
extern "C" int32_t maxps4_fex_engine_pad_update(maxps4_fex_engine* engine, uint32_t buttons,
    uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2, uint8_t r2, uint32_t connected) {
    if (!engine || connected > 1) return -EINVAL;
    return engine->libkernel.pad().update(buttons, {{lx, ly, rx, ry}}, l2, r2, connected != 0);
}
extern "C" int32_t maxps4_fex_engine_pad_status(maxps4_fex_engine* engine, uint32_t player, maxps4_pad_player_status* status) {
    if (!engine || !status || player >= maxps4::PS4Pad::players) return -EINVAL;
    const auto s = engine->libkernel.pad().status(player);
    *status = {s.logged_in ? 1u : 0u, s.connected ? 1u : 0u, s.handle, s.buttons, s.reads, s.connections};
    return 0;
}
extern "C" int32_t maxps4_fex_engine_pad_update_player(maxps4_fex_engine* engine, uint32_t player, uint32_t buttons,
    uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2, uint8_t r2, uint32_t connected) {
    if (!engine || connected > 1 || player >= maxps4::PS4Pad::players) return -EINVAL;
    return engine->libkernel.pad().update_player(player, buttons, {{lx, ly, rx, ry}}, l2, r2, connected != 0);
}
extern "C" int32_t maxps4_fex_engine_audio_read(maxps4_fex_engine* engine, float* samples, uint32_t frames) {
    if (!engine || !samples || frames > 16384) return -EINVAL;
    return int32_t(engine->libkernel.audio().read(samples, frames));
}
extern "C" int32_t maxps4_fex_engine_ajm_status(maxps4_fex_engine* engine, uint64_t* jobs, uint64_t* samples) {
    if (!engine || !jobs || !samples) return -EINVAL;
    *jobs = engine->libkernel.ajm().jobs(); *samples = engine->libkernel.ajm().samples();
    return 0;
}
extern "C" int32_t maxps4_fex_engine_ajm_note(maxps4_fex_engine* engine, char* text, size_t size) {
    if (!engine || !text || !size) return -EINVAL;
    std::string note = engine->libkernel.ajm().note();
    const auto audio3d = engine->libkernel.audio3d().stats();
    if (audio3d.mixes || audio3d.ports) {
        char line[160];
        std::snprintf(line, sizeof line, " · Audio3d : %u ports, %llu mixages, %llu joués (%llu beds, %llu objets)", audio3d.ports,
                      (unsigned long long)audio3d.mixes, (unsigned long long)audio3d.played, (unsigned long long)audio3d.beds,
                      (unsigned long long)audio3d.objects);
        note += line;
    }
    std::snprintf(text, size, "%s", note.c_str());
    return 0;
}
extern "C" int32_t maxps4_fex_engine_audio_status(maxps4_fex_engine* engine, uint64_t* outputs,
    uint64_t* written, uint64_t* dropped, uint64_t* silent, uint32_t* ports, uint64_t* audible) {
    if (!engine) return -EINVAL;
    const auto stats = engine->libkernel.audio().stats();
    if (audible) *audible = stats.audible;
    if (outputs) *outputs = stats.outputs;
    if (written) *written = stats.written;
    if (dropped) *dropped = stats.dropped;
    if (silent) *silent = stats.silent;
    if (ports) *ports = stats.ports;
    return 0;
}
extern "C" int64_t maxps4_fex_engine_videoout_complete(maxps4_fex_engine* engine,
    uint64_t ticket, uint32_t presented) {
    if (!engine || presented > 1) return maxps4::PS4VideoOut::error(1);
    return engine->libkernel.videoout().complete(ticket, presented != 0);
}
extern "C" uint64_t maxps4_fex_engine_videoout_dropped(maxps4_fex_engine* engine) {
    return engine ? engine->libkernel.videoout().dropped() : 0;
}
extern "C" int32_t maxps4_fex_engine_videoout_output(maxps4_fex_engine* engine, uint32_t width, uint32_t height) {
    if (!engine) return -EINVAL;
    return engine->libkernel.videoout().set_output(width, height) ? 0 : -EINVAL;
}
extern "C" int32_t maxps4_fex_engine_videoout_unlock_rate(maxps4_fex_engine* engine, uint32_t unlocked) {
    if (!engine || unlocked > 1) return -EINVAL;
    engine->libkernel.videoout().set_rate_unlocked(unlocked != 0);
    return 0;
}
extern "C" uint64_t maxps4_fex_engine_videoout_requested(maxps4_fex_engine* engine) {
    return engine ? engine->libkernel.videoout().requested() : 0;
}
extern "C" void maxps4_fex_engine_videoout_pause(maxps4_fex_engine* engine, uint32_t paused) {
    if (!engine) return;
    engine->libkernel.videoout().set_paused(paused != 0);
    engine->libkernel.audio().set_paused(paused != 0);
}
extern "C" int64_t maxps4_fex_engine_videoout_vblank(maxps4_fex_engine* engine, uint64_t port) {
    if (!engine) return maxps4::PS4VideoOut::error(11);
    return engine->libkernel.videoout().vblank(port);
}
extern "C" int32_t maxps4_fex_engine_sample_main_thread(maxps4_fex_engine* engine, maxps4_fex_thread_sample* out) {
    if (!engine || !out) return -EINVAL;
    *out = {};
    if (!GuestFaultGuard::available) return -ENOTSUP;
    // SIGURG would interrupt the host syscalls of an HLE call: sample only
    // while the main guest thread runs outside HLE. A sample costs the game
    // up to ~70 ms (signal retries, then 16 suspensions) and the caller holds
    // its session lock meanwhile: only when no HLE call returned for 2 s,
    // never while the game runs normally.
    const uint64_t now = ProbeAddressSpace::now_ns();
    for (const auto& a : engine->probe.activity)
        if (a.thread.load() == 1 && (a.inside.load() || now - std::min(now, a.since.load()) < 2000000000ULL))
            return -EBUSY;
    std::lock_guard lock(engine->sample_lock);
    auto* guard = engine->main_guard;
    if (!guard) return -ESRCH;
    // The run's own thread (the main guest thread's host thread, once
    // run_orbis returned) would suspend itself and never resume.
    if (::pthread_equal(guard->host, ::pthread_self())) return -EDEADLK;
    const uint32_t before = guard->sample_sequence.load(std::memory_order_acquire);
    guard->sample_request = true;
    for (int i = 0; i < 50 && guard->sample_sequence.load(std::memory_order_acquire) == before; ++i) {
        ::pthread_kill(guard->host, SIGURG);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto name = [](uint64_t address, char* text, size_t capacity) {
        Dl_info info {};
        if (!::dladdr(reinterpret_cast<void*>(address), &info) || !info.dli_sname) return false;
        std::snprintf(text, capacity, "%s+0x%llx", info.dli_sname,
            (unsigned long long)(address - reinterpret_cast<uintptr_t>(info.dli_saddr)));
        return true;
    };
    if (guard->sample_sequence.load(std::memory_order_acquire) == before) {
        guard->sample_request = false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && !defined(VIXL_SIMULATOR)
        // The signal was not taken: read the suspended thread instead. Nothing
        // that may lock (allocation, FEX lookups, dladdr) runs while it is
        // suspended, since it may hold that lock.
        const thread_act_t port = ::pthread_mach_thread_np(guard->host);
        const auto top = reinterpret_cast<uintptr_t>(::pthread_get_stackaddr_np(guard->host));
        const uintptr_t low = top - ::pthread_get_stacksize_np(guard->host);
        auto strip = [](uint64_t address) {
#if __has_feature(ptrauth_calls)
            return uint64_t(reinterpret_cast<uintptr_t>(ptrauth_strip(reinterpret_cast<void*>(address), ptrauth_key_return_address)));
#else
            return address;
#endif
        };
        std::array<uint64_t, 16> frames {};
        size_t depth = 0;
        // Several reads 1 ms apart: a waiting loop shows up as a few guest
        // addresses. FEX's stored RIP only moves when a block leaves JIT code,
        // so JIT positions are translated back from the host PC (after resume).
        constexpr int reads = 16;
        for (int k = 0; k < reads; ++k) {
            if (k) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            arm_thread_state64_t state {};
            mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
            if (::thread_suspend(port) != KERN_SUCCESS) break;
            const kern_return_t read = ::thread_get_state(port, ARM_THREAD_STATE64,
                reinterpret_cast<thread_state_t>(&state), &count);
            if (read == KERN_SUCCESS && !k) {
                out->host_pc = strip(arm_thread_state64_get_pc(state));
                out->host_lr = strip(arm_thread_state64_get_lr(state));
                for (size_t r = 0; r < 29; ++r) out->registers[r] = state.__x[r];
                // JIT code may use x29 as a scratch register: only follow frames
                // that stay inside this thread's stack and move up it.
                uintptr_t fp = arm_thread_state64_get_fp(state);
                while (depth < frames.size() && fp >= low && fp % 16 == 0 && fp <= top - 16) {
                    const auto* frame = reinterpret_cast<const uint64_t*>(fp);
                    if (frame[1]) frames[depth++] = strip(frame[1]);
                    if (frame[0] <= fp) break;
                    fp = frame[0];
                }
                out->guest_rip = guard->stored_rip();
            }
            ::thread_resume(port);
            if (read != KERN_SUCCESS) break;
            if (!k) out->method = 1;
            const uint64_t pc = strip(arm_thread_state64_get_pc(state));
            if (!guard->in_jit(pc)) continue;
            const uint64_t rip = guard->guest_rip(pc);
            if (!k) out->guest_rip = rip;
            bool seen = false;
            for (uint32_t i = 0; i < out->rip_count; ++i) seen = seen || out->rips[i] == rip;
            if (!seen && out->rip_count < 8) out->rips[out->rip_count++] = rip;
        }
        if (out->method != 1) return -ETIMEDOUT;
        const uint64_t pc = out->host_pc;
        const bool dispatcher = guard->in_dispatcher(pc);
        const bool named = name(pc, out->symbol, sizeof out->symbol);
        out->location = guard->in_jit(pc) ? 1 : dispatcher ? 2 : named ? 3 : 1;
        name(out->host_lr, out->caller, sizeof out->caller);
        size_t used = 0;
        for (size_t i = 0; i < depth && used + 1 < sizeof out->backtrace; ++i) {
            char symbol[128] {};
            if (!name(frames[i], symbol, sizeof symbol))
                std::snprintf(symbol, sizeof symbol, "0x%llx", (unsigned long long)frames[i]);
            const int n = std::snprintf(out->backtrace + used, sizeof out->backtrace - used, "%s%s", i ? " < " : "", symbol);
            if (n < 0) break;
            used = std::min(sizeof out->backtrace - 1, used + size_t(n));
        }
        return 0;
#else
        return -ETIMEDOUT;
#endif
    }
    const auto sample = guard->sample;
    out->host_pc = sample.pc; out->host_lr = sample.lr; out->guest_rip = sample.rip; out->location = sample.where;
    name(sample.pc, out->symbol, sizeof out->symbol);
    name(sample.lr, out->caller, sizeof out->caller);
    return 0;
}
extern "C" int32_t maxps4_fex_engine_host_stacks(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    text[0] = 0;
    std::lock_guard lock(engine->sample_lock);
    auto* threads = engine->probe.threads;
    if (!threads) return -ESRCH;
    const std::string stacks = guest_thread_host_stacks(*threads);
    std::snprintf(text, capacity, "%s", stacks.c_str());
    return 0;
}
extern "C" int32_t maxps4_fex_engine_set_profiling(maxps4_fex_engine* engine, uint32_t enabled) {
    if (!engine || enabled > 1) return -EINVAL;
    engine->profiling = enabled != 0; return 0;
}
extern "C" int32_t maxps4_fex_engine_profile_report(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    text[0] = 0;
    auto& p = engine->profile;
    std::vector<std::pair<uint64_t, uint64_t>> guest, symbols;
    uint64_t jit, dispatcher, host;
    {
        std::lock_guard g(p.lock);
        jit = p.jit; dispatcher = p.dispatcher; host = p.host;
        guest.assign(p.guest.begin(), p.guest.end());
        symbols.assign(p.symbols.begin(), p.symbols.end());
    }
    const uint64_t total = jit + dispatcher + host;
    const std::string timing = engine->hle_timing.report([](uint32_t id) {
        const char* known = service_name(static_cast<maxps4::PS4KernelService>(id));
        return known ? known : "?";
    });
    auto emit = [&](const std::string& out) {
        const size_t n = std::min(capacity - 1, out.size());
        std::memcpy(text, out.data(), n);
        text[n] = 0;
    };
    if (!total) { emit(timing); return 0; }
    auto by_count = [](const auto& a, const auto& b) { return a.second > b.second; };
    std::sort(guest.begin(), guest.end(), by_count);
    std::sort(symbols.begin(), symbols.end(), by_count);
    auto percent = [total](uint64_t n) { return 100.0 * double(n) / double(total); };
    char line[256];
    std::snprintf(line, sizeof line, "Profil thread 1 (%llu échantillons) : code du jeu %.0f %% · répartiteur FEX %.0f %% · émulateur %.0f %%\n",
        (unsigned long long)total, percent(jit), percent(dispatcher), percent(host));
    std::string out = line;
    out += "Code du jeu (RIP relatif) :";
    for (size_t i = 0; i < std::min<size_t>(10, guest.size()); ++i) {
        const uint64_t rip = guest[i].first >= engine->relocation ? guest[i].first - engine->relocation : guest[i].first;
        std::snprintf(line, sizeof line, " 0x%llx %.1f %%", (unsigned long long)rip, percent(guest[i].second));
        out += line;
    }
    out += "\nÉmulateur :";
    for (size_t i = 0; i < std::min<size_t>(8, symbols.size()); ++i) {
        Dl_info info {};
        const char* name = symbols[i].first && ::dladdr(reinterpret_cast<void*>(symbols[i].first), &info) && info.dli_sname
            ? info.dli_sname : "?";
        std::snprintf(line, sizeof line, " %.60s %.1f %%", name, percent(symbols[i].second));
        out += line;
    }
    out += "\n";
    emit(out + timing);
    return 0;
}
extern "C" int32_t maxps4_fex_set_tso_emulation(uint32_t enabled) {
    if (enabled > 1) return -EINVAL;
    tso_emulation = enabled != 0; return 0;
}
// Where each thread's time went since its first HLE call (Activity::account),
// busiest threads first: the game's emulated code, then HLE calls by service.
// A thread that ended stops at its exit call.
template <class Activities> static std::string thread_times(const Activities& activity, uint64_t now) {
    struct Row { uint64_t thread, guest, hle; std::string detail; };
    std::vector<Row> rows;
    uint64_t guest_total = 0, hle_total = 0;
    for (const auto& a : activity) {
        const uint64_t thread = a.thread.load(), first = a.first.load();
        if (!thread || !first) continue;
        const uint32_t last = a.service.load();
        const bool ended = !a.inside.load() && (last == uint32_t(maxps4::PS4KernelService::thread_exit) ||
                                                last == uint32_t(maxps4::PS4KernelService::process_exit));
        const uint64_t end = ended ? a.since.load() : now, hle = a.hle_ns.load();
        const uint64_t span = end - std::min(end, first);
        // The call in progress counts as HLE time too.
        const uint64_t current = a.inside.load() ? now - std::min(now, a.since.load()) : 0;
        const uint64_t in_hle = std::min(span, hle + current), guest = span - in_hle;
        std::vector<std::pair<uint64_t, uint32_t>> services;
        for (unsigned k = 0; k < a.tops; ++k) if (const uint64_t ns = a.top_ns[k].load()) services.push_back({ns, a.top_service[k].load()});
        std::sort(services.rbegin(), services.rend());
        std::string detail;
        char part[96];
        for (std::size_t k = 0; k < services.size() && k < 4; ++k) {
            const uint32_t raw = services[k].second;
            const char* name = raw >= maxps4::missing_import_token ? "import manquant" : service_name(static_cast<maxps4::PS4KernelService>(raw));
            std::snprintf(part, sizeof part, "%s %s %.1f s", k ? "," : " :", name ? name : "?", double(services[k].first) / 1e9);
            detail += part;
        }
        if (const uint64_t other = a.other_ns.load()) { std::snprintf(part, sizeof part, ", autres %.1f s", double(other) / 1e9); detail += part; }
        if (ended) detail += " (terminé)";
        rows.push_back({thread, guest, in_hle, detail});
        guest_total += guest; hle_total += in_hle;
    }
    if (rows.empty()) return {};
    std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.guest > y.guest; });
    char line[256];
    std::snprintf(line, sizeof line, "Temps des threads PS4 (depuis leur premier appel ; code du jeu = émulé par FEX, compilation JIT comprise ; HLE = appels système, attentes et rendu Metal compris) : %.1f s de code du jeu, %.1f s en HLE\n",
                  double(guest_total) / 1e9, double(hle_total) / 1e9);
    std::string out = line;
    for (std::size_t k = 0; k < rows.size() && k < 12; ++k) {
        const Row& r = rows[k];
        const double total = double(r.guest + r.hle);
        std::snprintf(line, sizeof line, "  thread %llu : code du jeu %.1f s (%.0f %%), HLE %.1f s",
                      (unsigned long long)r.thread, double(r.guest) / 1e9, total > 0 ? 100.0 * double(r.guest) / total : 0.0, double(r.hle) / 1e9);
        out += line + r.detail + "\n";
    }
    if (rows.size() > 12) out += "  … " + std::to_string(rows.size() - 12) + " autres threads\n";
    return out;
}
extern "C" int32_t maxps4_fex_engine_thread_activity(maxps4_fex_engine* engine, char* text, size_t capacity) {
    if (!engine || !text || !capacity) return -EINVAL;
    char header[160];
    std::snprintf(header, sizeof header, "TSO %s · réparations d'alignement %llu (dernier PC hôte 0x%llx)\n",
        tso_emulation.load() ? "émulé" : "désactivé", (unsigned long long)alignment_repairs.load(),
        (unsigned long long)last_repair_pc.load());
    std::string out = header;
    out += engine->libkernel.graphics().submit_activity();
    if (const uint64_t spans = engine->libkernel.graphics().compute_spans_run()) {
        char line[96];
        std::snprintf(line, sizeof line, "Files de calcul asynchrones : %llu tranches exécutées\n", (unsigned long long)spans);
        out += line;
    }
    out += engine->libkernel.videoout().submit_activity();
    out += engine->libkernel.videoout().flip_activity();
    const uint64_t now = ProbeAddressSpace::now_ns();
    if (const uint64_t asked = engine->probe.stop_asked_ns.load()) {
        const uint64_t told = engine->probe.stop_told_ns.load();
        char stop[160];
        std::snprintf(stop, sizeof stop, "Arrêt demandé depuis %.1f s · threads prévenus %s%.1f s · %u terminés à leur appel\n",
            double(now - std::min(now, asked)) / 1e9, told ? "depuis " : "NON, attente ", double(now - std::min(now, told ? told : asked)) / 1e9,
            engine->probe.stop_exits.load());
        out += stop;
    }
    // Curtain-to-black-screen triage (#296): summarize the state of all guest
    // threads at the same instant as the detailed per-thread lines below.
    // These are observations, not proof of a deadlock: a guest can legitimately
    // wait for an event, and a thread outside HLE may still be spinning.
    uint32_t waiting_hle = 0, executing_guest = 0, long_hle = 0;
    for (const auto& a : engine->probe.activity) {
        if (!a.thread.load()) continue;
        if (a.inside.load()) {
            ++waiting_hle;
            const uint64_t since = a.since.load();
            if (now - std::min(now, since) >= 2000000000ULL) ++long_hle;
        } else {
            ++executing_guest;
        }
    }
    char summary[192];
    std::snprintf(summary, sizeof summary,
        "Threads PS4 : %u dans un service HLE (%u depuis au moins 2 s) · %u hors HLE ; état instantané, blocage non confirmé\n",
        waiting_hle, long_hle, executing_guest);
    out += summary;
    for (const auto& a : engine->probe.activity) {
        const uint64_t thread = a.thread.load();
        if (!thread) continue;
        const uint32_t raw = a.service.load();
        const char* name = raw >= maxps4::missing_import_token ? "import manquant" :
            service_name(static_cast<maxps4::PS4KernelService>(raw));
        const double seconds = double(now - std::min(now, a.since.load())) / 1e9;
        const auto returned = (unsigned long long)a.returned.load();
        char line[192];
        if (a.inside.load()) {
            std::snprintf(line, sizeof line, "thread %llu : dans %s depuis %.1f s (%llu appels)",
                (unsigned long long)thread, name, seconds, returned);
            // A wait on a mutex or a condition: which one, and who holds it.
            std::string detail;
            const uint64_t argument = a.argument.load();
            if (seconds >= 2 && (raw == uint32_t(maxps4::PS4KernelService::mutex_lock) ||
                                 raw == uint32_t(maxps4::PS4KernelService::cond_wait))) {
                char where[64];
                std::snprintf(where, sizeof where, " · objet 0x%llx", (unsigned long long)argument);
                detail = where;
                if (raw == uint32_t(maxps4::PS4KernelService::mutex_lock)) {
                    const std::string held = engine->libkernel.threads().describe_mutex(argument);
                    detail += held.empty() ? " (verrou inconnu)" : " " + held;
                }
            }
            if (seconds >= 2 && raw == uint32_t(maxps4::PS4KernelService::sema_wait)) {
                const std::string state = engine->libkernel.threads().describe_sema(argument);
                char where[64];
                std::snprintf(where, sizeof where, " · sémaphore 0x%llx ", (unsigned long long)argument);
                detail = where + (state.empty() ? std::string("inconnu") : state);
            }
            if (seconds >= 2 && raw == uint32_t(maxps4::PS4KernelService::flag_wait)) {
                const std::string state = engine->libkernel.threads().describe_flag(argument);
                char where[64];
                std::snprintf(where, sizeof where, " · event flag 0x%llx ", (unsigned long long)argument);
                detail = where + (state.empty() ? std::string("inconnu") : state);
            }
            if (seconds >= 2 && raw == uint32_t(maxps4::PS4KernelService::equeue_wait)) {
                const std::string state = engine->libkernel.threads().describe_equeue(argument);
                char where[64];
                std::snprintf(where, sizeof where, " · file 0x%llx ", (unsigned long long)argument);
                detail = where + (state.empty() ? std::string("inconnue") : state);
            }
            if (const uint64_t caller = a.caller.load()) {
                char from[48];
                std::snprintf(from, sizeof from, " ← 0x%llx", (unsigned long long)caller);
                detail += from;
            }
            out += line + detail + "\n";
            continue;
        }
        else
            std::snprintf(line, sizeof line, "thread %llu : code du jeu depuis %.1f s, dernier %s (%llu appels) ← 0x%llx\n",
                (unsigned long long)thread, seconds, name, returned, (unsigned long long)a.caller.load());
        out += line;
    }
    // A thread that keeps calling sceKernelUsleep (a polling loop: Sleeping
    // Dogs' render thread at a load that never ends) waits on memory: its
    // saved registers, the code around the call and what they point to show
    // which value it waits for.
    if (const auto* guest = engine->probe.memory) {
        unsigned shown = 0;
        // One thread per loop: a pool of idle workers shares one return
        // address and would otherwise fill the report before the thread
        // that matters (Sleeping Dogs' five task workers hid its render thread).
        std::array<uint64_t, 8> loops {};
        auto hex = [](const uint8_t* bytes, size_t n) {
            std::string text; char item[4];
            for (size_t i = 0; i < n; ++i) { std::snprintf(item, sizeof item, "%02x", bytes[i]); text += item; }
            return text;
        };
        for (const auto& a : engine->probe.activity) {
            const uint64_t thread = a.thread.load();
            if (!thread || shown >= loops.size() || a.service.load() != uint32_t(maxps4::PS4KernelService::usleep) ||
                a.returned.load() < 10000) continue;
            const uint64_t loop = a.caller.load();
            if (std::find(loops.begin(), loops.begin() + shown, loop) != loops.begin() + shown) continue;
            loops[shown++] = loop;
            uint64_t regs[7];
            for (size_t k = 0; k < 7; ++k) regs[k] = a.spin_registers[k].load(std::memory_order_relaxed);
            const uint64_t caller = a.caller.load();
            char head[384];
            std::snprintf(head, sizeof head,
                "Boucle d'attente du thread %llu (sceKernelUsleep, %llu appels, retour 0x%llx) : rbx 0x%llx rbp 0x%llx r12 0x%llx r13 0x%llx r14 0x%llx r15 0x%llx rsp 0x%llx\n",
                (unsigned long long)thread, (unsigned long long)a.returned.load(), (unsigned long long)caller,
                (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3],
                (unsigned long long)regs[4], (unsigned long long)regs[5], (unsigned long long)regs[6]);
            out += head;
            uint8_t code[128];
            if (caller > 64 && guest->read(caller - 64, code, sizeof code)) {
                char at[48]; std::snprintf(at, sizeof at, "  code depuis 0x%llx : ", (unsigned long long)(caller - 64));
                out += at + hex(code, sizeof code) + "\n";
            }
            uint8_t stack[96];
            if (regs[6] && guest->read(regs[6] + 8, stack, sizeof stack)) {
                char at[48]; std::snprintf(at, sizeof at, "  pile depuis 0x%llx : ", (unsigned long long)(regs[6] + 8));
                out += at + hex(stack, sizeof stack) + "\n";
            }
            static constexpr const char* names[] = {"rbx", "rbp", "r12", "r13", "r14", "r15"};
            std::string pointed;
            for (size_t k = 0; k < 6; ++k) {
                uint8_t bytes[32];
                if (regs[k] < 0x10000 || !guest->read(regs[k], bytes, sizeof bytes)) continue;
                pointed += std::string(pointed.empty() ? "" : " · ") + names[k] + " → " + hex(bytes, sizeof bytes);
            }
            if (!pointed.empty()) out += "  mémoire pointée : " + pointed + "\n";
            // The loop's own loads replayed from the saved registers (rbx, rbp,
            // r12-r15, rsp): the address and value it waits on, and whether
            // the GPU ever wrote there.
            std::array<uint64_t, 16> known_regs {};
            std::array<bool, 16> known {};
            static constexpr unsigned order[] = {3, 5, 12, 13, 14, 15, 4};
            for (size_t k = 0; k < 7; ++k) { known_regs[order[k]] = regs[k]; known[order[k]] = regs[k] != 0 || k < 6; }
            const auto reads = maxps4::trace_spin(caller, known_regs, known,
                [&](uint64_t at, void* into, size_t bytes) { return at >= 0x10000 && guest->read(at, into, bytes); });
            if (!reads.empty()) {
                out += "  accès de la boucle : " + maxps4::describe_spin(reads) + "\n";
                const uint64_t now_us = maxps4::PS4GpuLabels::now();
                for (const auto& r : reads) {
                    if (!r.read) continue;
                    maxps4::PS4GpuLabels::Entry entry;
                    char at[64]; std::snprintf(at, sizeof at, "    0x%llx : ", (unsigned long long)r.address);
                    if (maxps4::gpu_labels().find(r.address, r.bytes, entry))
                        out += at + std::string("écrit par le GPU, ") + maxps4::PS4GpuLabels::line(entry, now_us,
                            [&](uint64_t a, void* into, size_t bytes) { return guest->read(a, into, bytes); }) + "\n";
                    else if (r.compare) out += at + std::string("jamais écrit par le GPU depuis le début de la partie\n");
                    // The packets that name this address: the one meant to
                    // write it (unhandled), or a GPU wait on it.
                    if (const std::string named = maxps4::gpu_labels().describe_references(r.address, r.bytes, now_us); !named.empty())
                        out += at + std::string("cité par ") + named + "\n";
                }
            }
        }
        out += maxps4::gpu_labels().describe_recent(8, maxps4::PS4GpuLabels::now(),
            [&](uint64_t a, void* into, size_t bytes) { return guest->read(a, into, bytes); });
    }
    // Every live event flag: a game whose threads all wait on flags nobody
    // sets (a loading screen that never ends) shows which one and who set it last.
    out += engine->libkernel.videoout().rate_report();
    out += engine->libkernel.videoout().refused_report();
    if (const std::string flags = engine->libkernel.threads().describe_flags(); !flags.empty())
        out += "Event flags (motif, attentes, dernière modification) :\n" + flags;
    out += thread_times(engine->probe.activity, now);
    const size_t n = std::min(capacity - 1, out.size());
    std::memcpy(text, out.data(), n);
    text[n] = 0;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_read_ps4(maxps4_fex_engine* engine,
    uint64_t address, uint8_t* output, size_t length) {
    if (!engine || !output || !length || length > 1024 * 1024) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    auto& memory = engine->system_memory;
    return memory.read(address, output, length) ? 0 : -EFAULT;
}
extern "C" int32_t maxps4_fex_engine_fetch_ps4(maxps4_fex_engine* engine,
    uint64_t address, uint8_t* output, size_t length) {
    if (!engine || !output || !length || length > 1024 * 1024) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    auto& memory = engine->system_memory;
    return memory.fetch(address, output, length) ? 0 : -EFAULT;
}
extern "C" int32_t maxps4_fex_engine_write_ps4(maxps4_fex_engine* engine,
    uint64_t address, const uint8_t* input, size_t length) {
    if (!engine || !input || !length || length > 1024 * 1024) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    auto& memory = engine->system_memory;
    return memory.write(address, input, length) ? 0 : -EFAULT;
}
extern "C" int32_t maxps4_fex_engine_query_ps4(maxps4_fex_engine* engine,
    uint64_t address, size_t length, uint32_t permissions, uint32_t* permitted) {
    if (permitted) *permitted = 0;
    if (!engine || !permitted || !length || length > 1024 * 1024 ||
        !permissions || (permissions & ~7U)) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    auto& memory = engine->system_memory;
    *permitted = memory.permitted(address, length, permissions) ? 1U : 0U;
    return 0;
}
extern "C" int32_t maxps4_fex_engine_contiguous_ps4(maxps4_fex_engine* engine,
    uint64_t address, size_t limit, uint32_t permissions, size_t* available) {
    if (available) *available = 0;
    if (!engine || !available || !limit || limit > 1024 * 1024 ||
        !permissions || (permissions & ~7U)) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    auto& memory = engine->system_memory;
    *available = memory.contiguous(address, limit, permissions);
    return 0;
}
extern "C" int32_t maxps4_fex_engine_run_elf(maxps4_fex_engine* engine,
    const uint8_t* file, size_t length, uint32_t budget, uint64_t* result,
    uint32_t* backend, uint64_t* entry) {
    return runELF(engine, file, length, budget, result, backend, entry, nullptr);
}
extern "C" int32_t maxps4_fex_engine_run_elf_pm4(maxps4_fex_engine* engine,
    const uint8_t* file, size_t length, uint32_t budget, uint64_t address, size_t count,
    uint32_t* words, size_t capacity, size_t* written, uint64_t* result,
    uint32_t* backend, uint64_t* entry) {
    if (written) *written = 0;
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (entry) *entry = 0;
    if (!written || !words || !count || count > maxps4::gpu::kMaxSubmissionWords || capacity < count)
        return -EINVAL;
    const PM4Request request {address, count, words, written};
    return runELF(engine, file, length, budget, result, backend, entry, &request);
}


extern "C" int32_t maxps4_fex_engine_interpret_elf(maxps4_fex_engine* engine,
    const uint8_t* file, size_t length, uint32_t budget, uint64_t* result,
    uint32_t* backend, uint64_t* entry, uint64_t* rip, uint32_t* instructions) {
    if (result) *result = 0;
    if (backend) *backend = 0;
    if (entry) *entry = 0;
    if (rip) *rip = 0;
    if (instructions) *instructions = 0;
    if (!engine || !result || !backend || !entry || !rip || !instructions) return -EINVAL;
    std::lock_guard lock(runtime_lock);
    try {
        maxps4::GuestELF image;
        const int loaded = image.load(file, length, budget);
        if (loaded) return loaded;
        *entry = image.entry();
        maxps4::GuestELF::Execution execution;
        const int status = image.interpret(budget, execution);
        *result = execution.rax;
        *rip = execution.rip;
        *instructions = execution.instructions;
        *backend = MAXPS4_CPU_RESTRICTED_INTERPRETER;
        return status;
    } catch (const std::bad_alloc&) { return -ENOMEM; }
}


