"""python -m unittest tools.recomp.test_localize: what the localising pass writes back, and when."""
import unittest

from tools.recomp import localize

HEAD = """#include "recomp_funcs.h"
void sub_00010000(void)
{
    uint32_t ebp = 0;

loc_00010000: ;
"""


def body(*lines):
    """The rewritten statements of a function made of these, one string each."""
    text = localize.rewrite(HEAD + "\n".join("    " + x for x in lines) + "\n}\n")
    return [x.strip() for x in text.split("loc_00010000: ;\n")[1].split("\n}")[0].split("\n")]


class Localize(unittest.TestCase):
    def test_registers_are_written_back_before_a_call_and_read_after(self):
        out = body("eax = ecx + 1;", "PUSH32(esp, 0x1u); sub_00020000();", "MEM32(ebx) = eax;", "esp += 4; return;")
        call = next(i for i, x in enumerate(out) if "sub_00020000" in x)
        self.assertIn("l_eax = l_ecx + 1;", out[:call])
        self.assertIn("g_eax = l_eax;", out[call - 1])
        self.assertNotIn("g_ebx = l_ebx;", out[call - 1])       # not changed: nothing to write
        self.assertIn("l_eax = g_eax;", out[call + 1])
        self.assertIn("l_ebx = g_ebx;", out[call + 1])
        self.assertIn("g_esp = l_esp;", out[-1])

    def test_a_register_dirty_on_one_path_is_written_at_the_join(self):
        out = body("if (CMP_EQ(edx, 0)) goto loc_00010010;", "eax = 1;", "", "loc_00010010: ;", "return;")
        self.assertIn("g_eax = l_eax;", out[-1])
        text = localize.rewrite(HEAD + "    if (CMP_EQ(edx, 0)) goto loc_00010010;\n    eax = 1;\nloc_00010010: ;\n    return;\n}\n")
        self.assertIn("l_eax = g_eax;", text.split("loc_00010000: ;")[0])   # the other path writes back what it read

    def test_x87_slots_become_locals_and_the_top_follows(self):
        out = body("fp_push(MEMF(esi));", "fp_push(1.0);", "fp_st1() = RECOMP_FP_PC(fp_st1() + fp_top()); fp_pop();", "return;")
        self.assertIn("f7 = (double)(MEMF(l_esi));", out)
        self.assertIn("RECOMP_FP_PC_L(f7 + f6)", " ".join(out))
        self.assertIn("g_fp_stack[(ft + 7u) & 7u] = f7; g_fp_top = (ft + 7u) & 7u;", out[-1])

    def test_what_it_cannot_follow_stays(self):
        for line in ("if (setjmp(b)) return;", "if (sub_x()) goto loc_00010000;"):
            source = HEAD + "    eax = 1;\n    " + line + "\n    return;\n}\n"
            self.assertEqual(localize.rewrite(source), source)

    def test_constant_apu_registers_are_called_not_faulted(self):
        f = localize.direct_apu
        self.assertEqual(f("    MEM32(-25033992) = edx;"), "    recomp_apu_write32(0xFE8202F8u, edx);")
        self.assertEqual(f("    edx = MEM32(0xFE820010u);"), "    edx = recomp_apu_read32(0xFE820010u);")
        self.assertEqual(f("    MEM32(-17825468) = edx;"), "    MEM32(-17825468) = edx;")      # another device
        self.assertEqual(f("    MEM32(-25033992) |= 1;"), "    MEM32(-25033992) |= 1;")


if __name__ == "__main__":
    unittest.main()
