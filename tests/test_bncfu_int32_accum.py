#!/usr/bin/env python3
"""Sanitized exact-INT32/cancellation regressions for production BNCFU kernels.

From hw/VexiiMico: python -B sw/tests/test_bncfu_int32_accum.py
Uses GCC and temporary binary fixtures, never the shared Makefile/build outputs.
INT64 arithmetic is confined to the host-only C oracle. This instruction model
checks software scheduling, not RTL/cache behavior or RV32 cycle performance.
"""
from array import array
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SW = Path(__file__).resolve().parents[1]
TESTS = SW / "tests"
KERNEL = SW / "MiCo-Lib/targets/vexii_soc/bncfu"
CONFIGS = ((32, 2), (256, 5), (512, 8))
CHUNK = 32768
spec = importlib.util.spec_from_file_location("bncfu_int32_weight_recode", KERNEL / "weight_recode.py")
recode = importlib.util.module_from_spec(spec)
spec.loader.exec_module(recode)


def repeated(pattern, length):
    return (pattern * ((length + len(pattern) - 1) // len(pattern)))[:length]


def fixtures(directory):
    """Write each raw X/W once; reuse it for every VLEN and both recodings."""
    cases = []

    def add(name, x, w, *, bits=8, m=1, n=1, unaligned=1, modes=(False, True)):
        assert len(x) % m == 0
        k = len(x) // m
        assert len(w) == n * k
        xp, wp = f"{name}.x", f"{name}.w"
        (directory / xp).write_bytes(x)
        (directory / wp).write_bytes(w)
        cases.append(dict(name=name, bits=bits, m=m, n=n, k=k,
                          unaligned=unaligned, modes=modes, xp=xp, wp=wp))

    def segments(name, parts, expected, **kwargs):
        assert sum(count * activation * weight for count, activation, weight in parts) == expected
        x = b"".join(bytes([activation & 255]) * count for count, activation, _ in parts)
        w = b"".join(bytes([weight & 255]) * count for count, _, weight in parts)
        add(name, x, w, **kwargs)

    # The C oracle independently checks every output. Nine columns exceed all
    # tested reuse depths, and odd K gives unaligned later rows and true tails.
    for bits in (4, 8):
        for index, k in enumerate((CHUNK - 1, CHUNK, CHUNK + 1,
                                   2 * CHUNK - 1, 2 * CHUNK, 2 * CHUNK + 1)):
            m, n = (2, 9) if index == 2 else (1, 2)
            x = b"".join(repeated(bytes((i * 37 + row * 11) & 255 for i in range(256)), k)
                         for row in range(m))
            limit = 1 << (bits - 1)
            w = b"".join(repeated(bytes(((i * 13 + col * 7) % (2 * limit) - limit) & 255
                                                for i in range(2 * limit)), k)
                         for col in range(n))
            add(f"seam_w{bits}_{k}", x, w, bits=bits, m=m, n=n, unaligned=index % 2)

    positive = [(131072, -128, -128)]
    negative = [(132104, -128, 127), (1, -128, 8)]
    segments("intmax_plus_one", positive, 1 << 31)
    segments("intmax", positive + [(1, 1, -1)], (1 << 31) - 1)
    segments("intmax_minus_one", positive + [(1, 1, -2)], (1 << 31) - 2)
    segments("intmin", negative, -(1 << 31))
    segments("intmin_minus_one", negative + [(1, -1, 1)], -(1 << 31) - 1)
    segments("intmin_plus_one", negative + [(1, 1, 1)], -(1 << 31) + 1)
    segments("positive_modulo_zero", [(262144, -128, -128)], 1 << 32)
    segments("negative_modulo_zero", [(264208, -128, 127), (2, -128, 8)], -(1 << 32))
    segments("positive_excursion_cancel", positive + negative, 0)
    segments("negative_excursion_cancel", negative + positive, 0)
    segments("ternary_reconstruction_intermediate", [(100000, -128, 127)], -1625600000)
    segments("radix_reconstruction_intermediate",
             [(131073, -128, -128), (2, -128, 127)], 2147467520)
    segments("radix_zero_correction_overflow", [(500000, -128, 0)], 0, modes=(False,))

    # Previous row and first column succeed; second column fails. At depths5/8
    # the fitting and rejected columns share a bank block. Nothing after the
    # rejected output may be written, even if its computed result would fit.
    k = 131072
    add("partial_output", bytes(k) + bytes([128]) * k,
        bytes(k) + bytes([128]) * k + bytes(k), m=2, n=3)
    return cases


def manifest(directory, cases, vlen):
    lines = []
    for case in cases:
        raw = array("b", (directory / case["wp"]).read_bytes())
        weights = [raw[col * case["k"]:(col + 1) * case["k"]] for col in range(case["n"])]
        for ternary in case["modes"]:
            mode = "1.5b" if ternary else "2b"
            packed_name = f"{case['name']}.v{vlen}.t{int(ternary)}.packed"
            encoded = recode.pack_weights(weights, case["bits"], vlen, qtype=mode)
            (directory / packed_name).write_bytes(encoded)
            lines.append(" ".join(map(str, (case["name"], int(ternary), case["bits"],
                         case["m"], case["n"], case["k"], case["unaligned"],
                         case["xp"], case["wp"], packed_name))))
    path = directory / f"fixtures-v{vlen}.manifest"
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path, len(lines)


class Int32AccumulationTests(unittest.TestCase):
    def command(self, args, directory, timeout=180):
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=1",
                   UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        result = subprocess.run(list(map(str, args)), cwd=directory, env=env,
                                text=True, capture_output=True, timeout=timeout, check=False)
        self.assertEqual(result.returncode, 0,
                         " ".join(map(str, args)) + "\n" + result.stdout + result.stderr)
        return result.stdout

    def test_exact_range_and_cancellation(self):
        with tempfile.TemporaryDirectory(prefix="bncfu-int32-accum-") as temporary:
            directory = Path(temporary)
            cases = fixtures(directory)
            for vlen, depth in CONFIGS:
                with self.subTest(vlen=vlen, depth=depth):
                    binary = directory / f"test-v{vlen}-d{depth}"
                    self.command([
                        os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-g",
                        "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-fno-omit-frame-pointer", "-no-pie",
                        "-DBNCFU_RADIX4_TEST_BACKEND", "-DBNCFU_WITH_Q2=1",
                        f"-DVLEN={vlen}", f"-DBNCFU_REG_DEPTH={depth}",
                        f"-I{KERNEL}", f"-I{TESTS}",
                        TESTS / "bncfu_int32_accum_test.c", TESTS / "bncfu_radix4_model.c",
                        KERNEL / "bitnet_cfu_radix4.c", KERNEL / "bitnet_cfu_ternary3.c",
                        "-o", binary,
                    ], directory, timeout=60)
                    path, count = manifest(directory, cases, vlen)
                    output = self.command([binary, path], directory)
                    self.assertIn("carry helper PASS", output)
                    self.assertIn(f"BNCFU INT32 accumulation PASS: {count} fixtures", output)
                    print(output.splitlines()[-1], flush=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
