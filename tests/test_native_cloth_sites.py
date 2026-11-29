"""Exercise the native cloth lift hook installation without game files."""

import importlib.util
from pathlib import Path
import sys
from types import SimpleNamespace
from unittest import TestCase, main, mock


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("oot_native_cloth", ROOT / "nx2/oot_native_cloth.py")
cloth = importlib.util.module_from_spec(SPEC)


class Lifter:
    def __init__(self):
        self.funcs = {}
        self.before, self.entry_hooks, self.no_local = {}, {}, set()

    def dead_flags(self, body, pcs, texts):
        return {"original": True}

    def emit_function(self, entry, texts):
        self.cur = entry
        flags = self.dead_flags({}, [], texts)
        lines = [f"L_{pc:08x}:;\n" for pc in sorted(self.funcs[entry][1])]
        return "".join(lines), flags


with mock.patch.dict(sys.modules, {"a64_lift": SimpleNamespace(Lifter=Lifter)}):
    SPEC.loader.exec_module(cloth)


class ClothSites(TestCase):
    def setUp(self):
        self.lifter = Lifter()
        self.words = {}
        for entry, offset, target, _, signatures in cloth.SITES:
            body, labels = self.lifter.funcs.setdefault(entry, ({}, set()))
            body[entry + offset] = None
            if target is not None:
                body[entry + target] = None
            for offset, signature in signatures:
                for i, token in enumerate(signature.split()):
                    self.words[entry + offset + 4 * i] = int(token.split("/")[0], 16)
        self.image = SimpleNamespace(word=lambda address: self.words.get(address, 0))

    def test_guard_failure_leaves_the_lift_untouched(self):
        self.words[next(iter(self.words))] ^= 1
        self.assertEqual(cloth.install(self.lifter, self.image, cloth.BUILD_ID), 0)
        self.assertFalse(self.lifter.before or self.lifter.entry_hooks or self.lifter.no_local)

    def test_hooks_preserve_the_guest_context_and_branch_targets(self):
        self.assertEqual(cloth.install(self.lifter, self.image, cloth.BUILD_ID), len(cloth.SITES))
        cloth.install_emitter()
        for entry, offset, target, callback, _ in cloth.SITES:
            self.assertIn(entry, self.lifter.no_local)
            if offset == 0:
                self.assertIn(callback, self.lifter.entry_hooks[entry])
                continue
            text, flags = self.lifter.emit_function(entry, {})
            self.assertFalse(flags)
            self.assertIn(f"L_{entry + offset:08x}:;\n{{ extern int {callback}", text)
            if target is not None:
                self.assertIn(f"goto L_{entry + target:08x};", text)
                self.assertIn(f"L_{entry + target:08x}:;", text)


if __name__ == "__main__":
    main()
