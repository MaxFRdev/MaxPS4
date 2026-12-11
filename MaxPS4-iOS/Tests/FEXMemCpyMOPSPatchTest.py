"""Use pristine pinned Darwin sources, never a fabricated MemCpy fixture."""
import importlib.util
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

source = Path(sys.argv.pop(1))
script = Path(__file__).resolve().parents[2] / 'scripts/patch-fexcore-memcpy-mops-overlap.py'
spec = importlib.util.spec_from_file_location('mops_patch', script)
patch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(patch)


class MOPSOverlapPatchTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name) / patch.OPS
        self.path.parent.mkdir(parents=True)
        shutil.copyfile(source / patch.OPS, self.path)

    def test_scales_compare_once(self):
        patch.adapt(Path(self.temp.name))
        text = self.path.read_text()
        self.assertEqual(text.count('cmp(ARMEmitter::Size::i64Bit, TMP1, Length.X(), ARMEmitter::ShiftType::LSL, FEXCore::ilog2(Size));'), 1)
        self.assertNotIn('cmp(ARMEmitter::Size::i64Bit, TMP1, Length.X());', text)

    def test_idempotent(self):
        patch.adapt(Path(self.temp.name))
        before = self.path.read_text()
        patch.adapt(Path(self.temp.name))
        self.assertEqual(before, self.path.read_text())

    def test_divergence_has_no_partial_writes(self):
        self.path.write_text(self.path.read_text().replace('mov(TMP1, Length.X());', 'mov(TMP1, Changed);'))
        before = self.path.read_text()
        with self.assertRaises(ValueError):
            patch.adapt(Path(self.temp.name))
        self.assertEqual(before, self.path.read_text())

    def test_modified_applied_patch_rejected(self):
        patch.adapt(Path(self.temp.name))
        self.path.write_text(self.path.read_text().replace('FEXCore::ilog2(Size));\n        mov', '0);\n        mov'))
        before = self.path.read_text()
        with self.assertRaises(ValueError):
            patch.adapt(Path(self.temp.name))
        self.assertEqual(before, self.path.read_text())


unittest.main()
