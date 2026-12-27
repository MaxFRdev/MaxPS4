#!/usr/bin/env python3
"""Nested MAP_JIT write windows on macOS, for the Mac app.

On macOS, FEXCore writes JIT code into MAP_JIT memory inside a
ScopedJITWriteProtect, which turns the thread's write access on and, when it
ends, back off. The guards nest: CompileCode holds one, and when the code
buffer is full it clears the cache, whose block delinkers take their own.
The inner guard's end turned writing off while CompileCode still wrote the
new buffer's detection string: SIGBUS in Arm64JITCore::ClearCache (Sleeping
Dogs, a few seconds in, on an M-series Mac). The guard now counts its depth
per thread and only the outermost one turns writing back off.

The unaligned-atomic SIGBUS handler (HandleUnalignedAccess) backpatches the
faulting JIT code and takes the block's spin lock, which lives in the code
buffer too, with no write window at all: a thread running JIT code has
writing off, so the patch itself faulted inside the handler (second Sleeping
Dogs crash: fatal SIGBUS at an unaligned guest address, pc in JIT code). It
now opens one around the backpatch.

macOS also starts with the largest code buffer (128 MiB instead of 16 MiB
doubling up to it): each growth moves a thread to a new buffer that the
other threads' signal handling does not know yet, and re-JITs everything.

iOS uses dual RW/RX mappings and never this guard. Validated before writing;
applying twice changes nothing.
"""
from pathlib import Path
import sys

TAG = '// MaxPS4: nested JIT write windows'
HOOKS = 'FEXCore/include/FEXCore/Utils/AllocatorHooks.h'
OLD = '''  ScopedJITWriteProtect() {
    pthread_jit_write_protect_np(0);
  }
  ScopedJITWriteProtect(const ScopedJITWriteProtect&) = delete;
  ScopedJITWriteProtect& operator=(const ScopedJITWriteProtect&) = delete;
  ~ScopedJITWriteProtect() {
    pthread_jit_write_protect_np(1);
  }'''
NEW = '''  ''' + TAG + ''': only the outermost guard of a thread turns
  // writing back off, so a guard taken inside CompileCode (block delinkers
  // while the cache is cleared) cannot end CompileCode's own write window.
  ScopedJITWriteProtect() {
    if (Depth()++ == 0) pthread_jit_write_protect_np(0);
  }
  ScopedJITWriteProtect(const ScopedJITWriteProtect&) = delete;
  ScopedJITWriteProtect& operator=(const ScopedJITWriteProtect&) = delete;
  ~ScopedJITWriteProtect() {
    if (--Depth() == 0) pthread_jit_write_protect_np(1);
  }
private:
  static unsigned& Depth() {
    static thread_local unsigned Value = 0;
    return Value;
  }'''

ARM64 = 'FEXCore/Source/Utils/ArchHelpers/Arm64.cpp'
LOCK = '  FEXCore::Utils::SpinWaitLock::UniqueSpinMutex lk(&InlineTail->SpinLockFutex);\n'
GUARDED = """  // MaxPS4: write window for the backpatch below (MAP_JIT on macOS). Taken
  // before the spin lock, which lives in the code buffer and is released first.
#if defined(__APPLE__)
  FEXCore::Allocator::ScopedJITWriteProtect BackpatchWriteGuard;
#endif
""" + LOCK


def patch(path: Path, tag: str, old: str, new: str) -> None:
    text = path.read_text()
    if tag in text:
        return
    if text.count(old) != 1:
        raise SystemExit(f'Unexpected context in {path}')
    path.write_text(text.replace(old, new, 1))


BACKEND = 'FEXCore/Source/Interface/Core/CPUBackend.cpp'
INITIAL = '  static constexpr size_t INITIAL_CODE_SIZE = 1024 * 1024 * 16;\n'
INITIAL_MAC = """#if defined(__APPLE__) && !TARGET_OS_IPHONE
  // MaxPS4 macOS: the largest buffer at once, never a growth step.
  static constexpr size_t INITIAL_CODE_SIZE = 1024 * 1024 * 128;
#else
""" + INITIAL + "#endif\n"


def main() -> int:
    root = Path(sys.argv[1])
    patch(root / HOOKS, TAG, OLD, NEW)
    patch(root / BACKEND, 'MaxPS4 macOS: the largest buffer', INITIAL, INITIAL_MAC)
    patch(root / ARM64, 'MaxPS4: write window for the backpatch', LOCK, GUARDED)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
