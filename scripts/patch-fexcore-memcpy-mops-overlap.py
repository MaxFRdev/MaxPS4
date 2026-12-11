#!/usr/bin/env python3
"""Overlapping rep movs{w,d,q} copied in the right direction with FEAT_MOPS.

On hosts with FEAT_MOPS (and always under the VIXL simulator, which forces
it on), the pinned MemCpy backend takes the fast cpyf* path unless the
distance dst - src is below the length. It compared that distance in bytes
with the length in elements, so a rep movsq of n elements whose regions
overlap by 8n - (dst - src) bytes was copied forward with cpyf: the source
was overwritten before it was read. Sleeping Dogs' libc memmove shifts its
sorted class registry by one slot this way (std; rep movsq), which repeated
an entry in place of the next ones; 51 classes went missing and the node
parser called through a NULL object. This patch compares with the length
in bytes. Validated before writing; applying twice changes nothing.
"""
from pathlib import Path
import sys

TAG = '// MaxPS4: compare the distance with the length in bytes, not elements'
OPS = 'FEXCore/Source/Interface/Core/JIT/MemoryOps.cpp'
OLD = '''        sub(ARMEmitter::Size::i64Bit, TMP1, TMP2, TMP3);
        cmp(ARMEmitter::Size::i64Bit, TMP1, Length.X());
        mov(TMP1, Length.X());'''
NEW = '''        sub(ARMEmitter::Size::i64Bit, TMP1, TMP2, TMP3);
        ''' + TAG + '''
        cmp(ARMEmitter::Size::i64Bit, TMP1, Length.X(), ARMEmitter::ShiftType::LSL, FEXCore::ilog2(Size));
        mov(TMP1, Length.X());'''


def adapt(root):
    path = root / OPS
    text = path.read_text()
    if TAG in text:
        if text.count(NEW) != 1:
            raise ValueError('Applied MOPS overlap patch diverged')
        return
    if text.count(OLD) != 1:
        raise ValueError('Pinned MOPS overlap check diverged')
    path.write_text(text.replace(OLD, NEW, 1))


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('Usage: patch-fexcore-memcpy-mops-overlap.py FEX_SOURCE')
    adapt(Path(sys.argv[1]))
