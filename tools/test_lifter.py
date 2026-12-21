#!/usr/bin/env python3
"""Unit tests for tools/lift.py instruction lifting & EH codegen."""

import os
import sys
import unittest

import capstone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lift  # noqa: E402


class TestLifter(unittest.TestCase):
    def _lift_bytes(self, code: bytes, base: int = 0x10001000) -> str:
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        md.detail = True
        insns = {ins.address: ins for ins in md.disasm(code, base)}
        disc = {
            "insns": insns,
            "func_entries": {base},
            "iat_map": {},
            "jump_tables_by_jmp_va": {},
            "text_lo": base,
            "text_hi": base + 0x1000,
            "eh_stub_to_funcinfo": {},
            "funcinfo_try_handlers": {},
            "catch_continuations": {},
        }
        lifter = lift.Lifter(disc)
        src, cnt = lifter.lift_function(base)
        self.assertEqual(lifter.unhandled, {})
        self.assertEqual(cnt, len(insns))
        return src

    def test_alu_and_x87(self):
        # push ebp; mov ebp, esp; fld1; fadd st(0), st(0); fstp dword ptr [esp]; leave; ret
        code = bytes.fromhex("55 8b ec d9 e8 d8 c0 d9 1c 24 c9 c3")
        src = self._lift_bytes(code)
        self.assertIn("fpu_push(ctx, 1.0);", src)
        self.assertIn("mem_wr_f32", src)
        self.assertIn("(void)pop32(ctx); return;", src)

    def test_eh_try_frame_wrapper(self):
        # mov eax, 0x10002000 (eh_stub); push ebp; mov ebp, esp; xor eax, eax; pop ebp; ret
        base = 0x10001000
        code = bytes.fromhex("b8 00 20 00 10 55 8b ec 33 c0 5d c3")
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        md.detail = True
        insns = {ins.address: ins for ins in md.disasm(code, base)}
        cont_va = base + 8  # xor eax, eax
        disc = {
            "insns": insns,
            "func_entries": {base},
            "iat_map": {},
            "jump_tables_by_jmp_va": {},
            "text_lo": base,
            "text_hi": base + 0x2000,
            "eh_stub_to_funcinfo": {0x10002000: 0x10150000},
            "funcinfo_try_handlers": {0x10150000: [0x10001500]},
            "catch_continuations": {0x10150000: {cont_va}},
        }
        lifter = lift.Lifter(disc)
        src, _ = lifter.lift_function(base)
        self.assertIn("recomp_try_push(ctx, &_eh_frame);", src)
        self.assertIn(f"case 0x{cont_va:08x}u: goto L_{cont_va:08x};", src)
        self.assertIn("recomp_try_pop(ctx, &_eh_frame); return;", src)


if __name__ == "__main__":
    unittest.main()
