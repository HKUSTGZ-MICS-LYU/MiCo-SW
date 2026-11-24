#!/usr/bin/env python3
"""Check the real Makefile's Q8 switch, host arithmetic, and rebuild stamps.

No RTL simulation: packed arithmetic uses the existing CFU instruction model.
"""
import ctypes
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_bncfu_radix4_host import TensorQ8, artifact, recode, tensor

SW = Path(__file__).resolve().parents[1]
LIB = SW / "MiCo-Lib"
KERNEL = LIB / "targets/vexii_soc/bncfu"
WRAPPER = "MiCo-Lib/targets/vexii_soc/bncfu/bitnet_cfu_q8_matmul.c"
DUMP = """
.PHONY: __print_int8_switch
__print_int8_switch:
	@printf '%s\\n' '$(MICO_SOURCES)' '$(CFLAGS)' '$(.DEFAULT_GOAL)'
"""


class SwitchTests(unittest.TestCase):
    def run_command(self, args, **kwargs):
        result = subprocess.run(args, cwd=SW, text=True, capture_output=True, **kwargs)
        self.assertEqual(result.returncode, 0, str(args) + "\n" + result.stdout + result.stderr)
        return result.stdout

    def selection(self, switch=None, opt="bncfu", q2=0, quant=0, target="vexii_soc"):
        args = ["make", "-s", "-f", "Makefile", "-f", "-", "__print_int8_switch",
                f"TARGET={target}", f"OPT={opt}", "SPRAM=1", "VLEN=256",
                "MARCH=rv32imafc_zifencei", "BNCFU_REG_DEPTH=3",
                f"BNCFU_WITH_Q2={q2}", f"BNCFU_Q8={quant}"]
        if switch is not None:
            args.append(f"BNCFU_INT8_MATMUL={switch}")
        lines = self.run_command(args, input=DUMP).splitlines()
        self.assertEqual(len(lines), 3)
        return lines[0].split(), lines[1].split(), lines[2]

    def test_make_source_and_macro_selection(self):
        for switch in (None, 0, 1):
            for opt in ("bncfu", "bncfu unroll"):
                for q2 in (0, 1):
                    for quant in (0, 1):
                        with self.subTest(switch=switch, opt=opt, q2=q2, quant=quant):
                            sources, flags, goal = self.selection(switch, opt, q2, quant)
                            enabled = switch == 1
                            self.assertEqual(WRAPPER in sources, enabled)
                            self.assertEqual("-DMICO_BNCFU_Q8_OVERRIDE" in flags, enabled)
                            self.assertIn(f"-DBNCFU_INT8_MATMUL={int(enabled)}", flags)
                            self.assertIn(f"-DBNCFU_WITH_Q2={q2}", flags)
                            self.assertEqual("-DBNCFU_Q8" in flags, quant == 1)
                            self.assertIn("-DKIVI_BNCFU_INT8_BDOT", flags)
                            for name in ("bitnet_cfu_matmul.c", "bitnet_cfu_radix4.c",
                                         "bitnet_cfu_ternary3.c", "kivi_attention.c"):
                                self.assertIn(f"MiCo-Lib/targets/vexii_soc/bncfu/{name}", sources)
                            self.assertEqual("MiCo-Lib/src/mico_unrolled/qmatmul.c" in sources,
                                             "unroll" in opt)
                            self.assertEqual(goal, "main.elf")

    def test_other_backends_do_not_select_packed_q8(self):
        for target, opt in (("host", ""), ("host", "unroll"), ("vexii_soc", "")):
            sources, flags, _ = self.selection(1, target=target, opt=opt)
            self.assertNotIn(WRAPPER, sources)
            self.assertNotIn("-DMICO_BNCFU_Q8_OVERRIDE", flags)

    def test_invalid_switch_is_rejected(self):
        result = subprocess.run(["make", "-n", "TARGET=vexii_soc", "OPT=bncfu",
                                 "BNCFU_INT8_MATMUL=2", "compile"], cwd=SW,
                                text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("BNCFU_INT8_MATMUL must be 0 or 1", result.stderr)

    def test_selected_raw_and_packed_arithmetic(self):
        with tempfile.TemporaryDirectory(prefix="bncfu-int8-switch-") as directory:
            for switch in (None, 0, 1):
                for unroll in (False, True):
                    for q2 in (0, 1):
                        with self.subTest(switch=switch, unroll=unroll, q2=q2):
                            selected, _, _ = self.selection(switch, "bncfu unroll" if unroll else "bncfu", q2)
                            enabled = WRAPPER in selected
                            output = Path(directory) / f"q8-{switch}-{unroll}-{q2}.so"
                            args = [os.environ.get("CC", "gcc"), "-shared", "-fPIC", "-O2", "-std=c11",
                                    "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare", "-DREF",
                                    f"-I{LIB / 'include'}", f"-I{KERNEL}", f"-I{SW / 'tests'}",
                                    str(LIB / "src/mico/qmatmul.c"), str(LIB / "src/utils.c")]
                            if unroll:
                                args.append(str(LIB / "src/mico_unrolled/qmatmul.c"))
                            if enabled:
                                args += ["-DMICO_BNCFU_Q8_OVERRIDE", "-DBNCFU_INT8_MATMUL=1",
                                         "-DBNCFU_RADIX4_TEST_BACKEND", "-DBNCFU_RADIX4_MICO_TEST",
                                         f"-DBNCFU_WITH_Q2={q2}", "-DVLEN=256", "-DBNCFU_REG_DEPTH=3",
                                         str(SW / "tests/bncfu_radix4_model.c"),
                                         str(KERNEL / "bitnet_cfu_radix4.c"),
                                         str(KERNEL / "bitnet_cfu_ternary3.c"), str(SW / WRAPPER)]
                            args += ["-o", str(output)]
                            self.run_command(args)
                            symbols = self.run_command(["nm", "--defined-only", str(output)])
                            q8_symbols = [line.split()[-2:] for line in symbols.splitlines()
                                          if line.split() and line.split()[-1] == "MiCo_Q8_MatMul"]
                            self.assertEqual(q8_symbols, [["T" if enabled or unroll else "W", "MiCo_Q8_MatMul"]])
                            lib = ctypes.CDLL(str(output))
                            lib.MiCo_Q8_MatMul.argtypes = [ctypes.c_void_p, ctypes.POINTER(TensorQ8), ctypes.POINTER(TensorQ8)]
                            for m, n, k in ((2, 3, 9), (1, 16, 512)):
                                values = [((i * 67) % 256) - 128 for i in range(m * k)]
                                weights = [[((i * 31 + c * 17) % 256) - 128 for i in range(k)] for c in range(n)]
                                x = (ctypes.c_int8 * len(values))(*values)
                                if enabled:
                                    encoded = recode.pack_weights(weights, 8, 256, qtype="2b" if q2 else "1.5b")
                                    storage, address = artifact(encoded, 32)
                                else:
                                    storage = (ctypes.c_int8 * (n * k))(*(v for row in weights for v in row))
                                    address = ctypes.addressof(storage)
                                tx, tw = tensor(m, k, x), tensor(n, k, address)
                                expected = [sum(values[row*k+i] * weight[i] for i in range(k))
                                            for row in range(m) for weight in weights]
                                for _ in range(2):
                                    # Historical raw unroll accumulates into O; do not change that ABI here.
                                    out = (ctypes.c_int32 * (m * n))()
                                    lib.MiCo_Q8_MatMul(out, ctypes.byref(tx), ctypes.byref(tw))
                                    self.assertEqual(list(out), expected)
                                self.assertIsNotNone(storage)

    def test_make_rebuilds_on_toggle_and_build_directory_change(self):
        # Native compiler overrides only exercise cache mechanics here; the
        # untouched production source/macro selection is tested separately above.
        with tempfile.TemporaryDirectory(prefix="bncfu-int8-rebuild-") as directory:
            root = Path(directory)
            main = root / "main"
            main.with_suffix(".c").write_text("int main(void) { return 0; }\n")
            def build(switch, subdir="a"):
                return self.run_command([
                    "make", "-s", "compile", "TARGET=vexii_soc", "OPT=bncfu",
                    f"MAIN={main}", f"BUILD={root / subdir}", f"BNCFU_INT8_MATMUL={switch}",
                    "MICO_SOURCES=MiCo-Lib/src/mico/qmatmul.c", "RISCV_SOURCE=",
                    f"CC={os.environ.get('CC', 'gcc')}", "OBJDUMP=objdump",
                    "CFLAGS=-O1 -ffunction-sections -fdata-sections",
                    "LDFLAGS=-Wl,--gc-sections -lm"])
            for switch in (0, 1, 0):
                changed = build(switch)
                self.assertIn("Compiling Source File", changed)
                self.assertIn("Linking Executable", changed)
                unchanged = build(switch)
                self.assertNotIn("Compiling Source File", unchanged)
                self.assertNotIn("Linking Executable", unchanged)
            self.assertIn("Linking Executable", build(1, "b"))
            self.assertIn("Linking Executable", build(0, "a"))
            self.assertNotIn("Linking Executable", build(0, "a"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
