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


def main() -> int:
    root = Path(sys.argv[1])
    path = root / HOOKS
    text = path.read_text()
    if TAG in text:
        return 0
    if text.count(OLD) != 1:
        raise SystemExit(f'Unexpected ScopedJITWriteProtect in {HOOKS}')
    path.write_text(text.replace(OLD, NEW, 1))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
