#!/usr/bin/env python3
"""Exercise Python-packed Q2/radix4 and Q1.58/ternary3 production kernels.

Run in mico_env: python -B sw/tests/test_bncfu_radix4_host.py
This host instruction model is not an RTL/cache/cycle-timing simulation.
"""
import ctypes
import importlib.util
import os
from pathlib import Path
import random
import subprocess
import tempfile
import unittest

from gen_bncfu_radix4_fixtures import generate

SW = Path(__file__).resolve().parents[1]
KERNEL = SW / "MiCo-Lib/targets/vexii_soc/bncfu"
SPECS = ((32, 2), (64, 3), (128, 5), (256, 2), (256, 5), (256, 8), (512, 5))
spec = importlib.util.spec_from_file_location("weight_recode", KERNEL / "weight_recode.py")
recode = importlib.util.module_from_spec(spec)
spec.loader.exec_module(recode)


class TensorQ8(ctypes.Structure):
    _fields_ = [("shape", ctypes.c_size_t * 2), ("data", ctypes.c_void_p),
                ("scale", ctypes.c_float), ("wq", ctypes.c_uint8)]


def tensor(m, k, data):
    return TensorQ8((m, k), None if data is None else ctypes.cast(data, ctypes.c_void_p).value,
                    0.25, 8)


def artifact(encoded, b):
    storage = ctypes.create_string_buffer(len(encoded) + b)
    address = (ctypes.addressof(storage) + b - 1) // b * b
    ctypes.memmove(address, encoded, len(encoded))
    return storage, address


def mode(q2):
    return "2b" if q2 else "1.5b"


class HostTests(unittest.TestCase):
    def command(self, args):
        result = subprocess.run(args, text=True, capture_output=True, check=False)
        self.assertEqual(result.returncode, 0, " ".join(map(str, args)) + "\n" + result.stdout + result.stderr)
        return result.stdout

    def compile(self, output, vlen, depth, shared=False, q2=True, alt=False, unroll=False):
        args = [os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-Wno-sign-compare",  # Existing generic MiCo tensor printers use int indices.
                "-DBNCFU_RADIX4_TEST_BACKEND", "-DBNCFU_RADIX4_MICO_TEST", "-DREF",
                f"-DBNCFU_WITH_Q2={int(q2)}", f"-DVLEN={vlen}", f"-DBNCFU_REG_DEPTH={depth}",
                f"-I{SW}", f"-I{SW / 'tests'}", f"-I{KERNEL}", f"-I{SW / 'MiCo-Lib/include'}"]
        if alt:
            args += ["-DUSE_ALT_LAYOUT"]
        if unroll:
            args += ["-DMICO_BNCFU_Q8_OVERRIDE", str(SW / "MiCo-Lib/src/mico_unrolled/qmatmul.c")]
        if shared:
            args += ["-shared", "-fPIC"]
        else:
            fixtures = output.parent / f"fixtures-{vlen}-q2{int(q2)}"
            generate(fixtures / "bncfu_radix4_fixtures.h", vlen, mode(q2))
            args += [f"-I{fixtures}", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie",
                     "-DBNCFU_RADIX4_NO_HEAP", str(SW / "tests/bncfu_radix4_test.c")]
            args += [f"-Wl,--wrap={name}" for name in
                     ("MiCo_alloc", "malloc", "calloc", "realloc", "aligned_alloc",
                      "bncfu_enable", "bncfu_config", "bncfu_dma_fence")]
        args += [str(SW / "tests/bncfu_radix4_model.c"), str(KERNEL / "bitnet_cfu_radix4.c"),
                 str(KERNEL / "bitnet_cfu_ternary3.c"), str(KERNEL / "bitnet_cfu_q8_matmul.c"),
                 str(SW / "MiCo-Lib/src/utils.c"), str(SW / "MiCo-Lib/src/mico/qmatmul.c"),
                 str(SW / "MiCo-Lib/src/mico/qmatmul_ref.c"), "-o", str(output)]
        self.command(args)
        symbols = self.command([os.environ.get("NM", "nm"), "--defined-only", str(output)])
        names = [line.split()[-1] for line in symbols.splitlines() if line.split()]
        for name in ("bncfu_radix4_pack", "bncfu_ternary3_pack"):
            self.assertNotIn(name, names)

    def bind(self, library, q2=True):
        lib = ctypes.CDLL(str(library))
        for prefix in ("bncfu_radix4", "bncfu_ternary3"):
            self.assertFalse(hasattr(lib, prefix + "_pack"))
            size, gemm, gemv = (getattr(lib, prefix + suffix) for suffix in ("_packed_size", "_gemm", "_gemv"))
            size.argtypes = [ctypes.c_size_t, ctypes.c_size_t, ctypes.c_uint]
            size.restype = ctypes.c_size_t
            gemm.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                            ctypes.c_size_t, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_uint]
            gemm.restype = ctypes.c_int
            gemv.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                            ctypes.c_size_t, ctypes.c_size_t, ctypes.c_uint]
            gemv.restype = ctypes.c_int
        prefix = "bncfu_radix4" if q2 else "bncfu_ternary3"
        lib.packed_size = getattr(lib, prefix + "_packed_size")
        lib.gemm = getattr(lib, prefix + "_gemm")
        lib.gemv = getattr(lib, prefix + "_gemv")
        lib.MiCo_Q8_MatMul.argtypes = [ctypes.c_void_p, ctypes.POINTER(TensorQ8), ctypes.POINTER(TensorQ8)]
        lib.MiCo_Q8_MatMul.restype = None
        return lib

    def test_sanitized_instruction_model(self):
        with tempfile.TemporaryDirectory(prefix="bncfu-prepacked-test-") as directory:
            for q2 in (True, False):
                for vlen, depth in SPECS:
                    with self.subTest(qtype=mode(q2), vlen=vlen, depth=depth):
                        binary = Path(directory) / f"test-{vlen}-{depth}-q2{int(q2)}"
                        self.compile(binary, vlen, depth, q2=q2)
                        self.assertIn("test PASS", self.command([str(binary)]))

    def test_mico_alt_rejection_and_empty(self):
        with tempfile.TemporaryDirectory(prefix="bncfu-prepacked-alt-") as directory:
            for q2 in (True, False):
                with self.subTest(qtype=mode(q2)):
                    binary = Path(directory) / f"test-q2{int(q2)}-alt"
                    self.compile(binary, 256, 5, q2=q2, alt=True)
                    self.assertIn("empty test PASS", self.command([str(binary), "empty"]))
                    result = subprocess.run([str(binary), "reject"], text=True, capture_output=True, check=False)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("USE_ALT_LAYOUT", result.stdout + result.stderr)
                    self.assertNotIn("AddressSanitizer", result.stderr)

    def test_mico_unroll_backend_precedence(self):
        with tempfile.TemporaryDirectory(prefix="bncfu-prepacked-unroll-") as directory:
            for q2 in (True, False):
                binary = Path(directory) / f"test-unroll-q2{int(q2)}"
                self.compile(binary, 256, 5, q2=q2, unroll=True)
                self.assertIn("test PASS", self.command([str(binary)]))

    def test_python_artifact_lowlevel_and_mico_consumers(self):
        rng = random.Random(0xB8A4)
        with tempfile.TemporaryDirectory(prefix="bncfu-prepacked-cross-") as directory:
            for q2 in (True, False):
                for vlen in (32, 64, 128, 256, 512):
                    library = Path(directory) / f"lib-{vlen}-q2{int(q2)}.so"
                    self.compile(library, vlen, 5, shared=True, q2=q2)
                    lib = self.bind(library, q2)
                    for bits in (4, 8):
                        b = vlen // 8
                        for k in (0, 1, 3, b - 1, b, b + 1, 2*b - 1, 2*b, 2*b + 3,
                                  3*b, 3*b + 1, 4*b, 4*b + 1, 257):
                            with self.subTest(qtype=mode(q2), vlen=vlen, bits=bits, k=k):
                                m, n = 3, 7
                                limit = 1 << (bits - 1)
                                weights = [[rng.randrange(-limit, limit) for _ in range(k)] for _ in range(n)]
                                encoded = recode.pack_weights(weights, bits, vlen, qtype=mode(q2))
                                self.assertEqual(lib.packed_size(n, k, bits), len(encoded))
                                storage, address = artifact(encoded, b)
                                x = [[rng.randrange(-128, 128) for _ in range(k)] for _ in range(m)]
                                activation_raw = ctypes.create_string_buffer(m * k + b + 1)
                                x_address = (ctypes.addressof(activation_raw) + b - 1) // b * b + 1
                                ctypes.memmove(x_address, bytes(v & 255 for row in x for v in row), m * k)
                                output = (ctypes.c_int32 * (m * n))()
                                expected = [sum(a * w for a, w in zip(row, weight)) for row in x for weight in weights]
                                tx, tw = tensor(m, k, x_address), tensor(n, k, address)
                                for _ in range(2):
                                    self.assertEqual(lib.gemm(output, x_address, address, len(encoded), m, n, k, bits), 0)
                                    self.assertEqual(list(output), expected)
                                    self.assertEqual(lib.gemv(output, x_address, address, len(encoded), n, k, bits), 0)
                                    self.assertEqual(list(output)[:n], expected[:n])
                                    if bits == 8:
                                        lib.MiCo_Q8_MatMul(output, ctypes.byref(tx), ctypes.byref(tw))
                                        self.assertEqual(list(output), expected)
                                        self.assertEqual(tw.data, address)
                                    self.assertEqual(ctypes.string_at(address, len(encoded)), encoded)
                                self.assertGreaterEqual(ctypes.sizeof(storage), len(encoded))

    def test_python_artifact_overflow(self):
        k = 140000
        with tempfile.TemporaryDirectory(prefix="bncfu-prepacked-overflow-") as directory:
            for q2 in (True, False):
                for vlen in (32, 64, 128, 256, 512):
                    library = Path(directory) / f"overflow-{vlen}-q2{int(q2)}.so"
                    self.compile(library, vlen, 5, shared=True, q2=q2)
                    lib = self.bind(library, q2)
                    activation = (ctypes.c_int8 * k)(*([-128] * k))
                    for weight in (-128, 127, 0):
                        with self.subTest(qtype=mode(q2), vlen=vlen, weight=weight):
                            encoded = recode.pack_weights([[weight] * k], 8, vlen, qtype=mode(q2))
                            storage, address = artifact(encoded, vlen // 8)
                            self.assertEqual(lib.packed_size(1, k, 8), len(encoded))
                            out = ctypes.c_int32(123)
                            status = lib.gemv(ctypes.byref(out), activation, address, len(encoded), 1, k, 8)
                            self.assertEqual(status, 0 if weight == 0 else -3)
                            if weight == 0:
                                self.assertEqual(out.value, 0)
                                tx, tw = tensor(1, k, activation), tensor(1, k, address)
                                lib.MiCo_Q8_MatMul(ctypes.byref(out), ctypes.byref(tx), ctypes.byref(tw))
                                self.assertEqual(out.value, 0)
                            else:
                                child = ("import ctypes, runpy; "
                                         f"ns=runpy.run_path({str(Path(__file__).resolve())!r}, run_name='bncfu_child'); "
                                         f"lib=ctypes.CDLL({str(library)!r}); "
                                         f"x=(ctypes.c_int8*{k})(*([-128]*{k})); "
                                         f"blob=ns['recode'].pack_weights([[{weight}]*{k}],8,{vlen},qtype={mode(q2)!r}); "
                                         f"storage,addr=ns['artifact'](blob,{vlen // 8}); "
                                         f"tx=ns['tensor'](1,{k},x); tw=ns['tensor'](1,{k},addr); "
                                         "out=ctypes.c_int32(); "
                                         "lib.MiCo_Q8_MatMul(ctypes.byref(out),ctypes.byref(tx),ctypes.byref(tw))")
                                result = subprocess.run([os.sys.executable, "-B", "-c", child], text=True,
                                                        capture_output=True, check=False,
                                                        env={**os.environ, "PYTHONPATH": str(SW / "tests")})
                                self.assertNotEqual(result.returncode, 0)
                                self.assertIn("INT32", result.stdout + result.stderr)
                            self.assertEqual(ctypes.string_at(address, len(encoded)), encoded)
                            self.assertGreaterEqual(ctypes.sizeof(storage), len(encoded))

    def test_runtime_qtype_switching(self):
        # A Q2-capable device supports both explicit kernels. CONFIG must reset
        # every cursor when alternating radix4 / ternary3 computations.
        with tempfile.TemporaryDirectory(prefix="bncfu-prepacked-modes-") as directory:
            library = Path(directory) / "modes.so"
            self.compile(library, 256, 5, shared=True, q2=True)
            lib = self.bind(library)
            k, n = 99, 5
            weights = [[((i * 31 + c * 17) % 256) - 128 for i in range(k)] for c in range(n)]
            values = [(i % 256) - 128 for i in range(k)]
            x = (ctypes.c_int8 * k)(*values)
            expected = [sum(a*w for a, w in zip(values, row)) for row in weights]
            artifacts = {}
            for q2 in (True, False):
                encoded = recode.pack_weights(weights, 8, 256, qtype=mode(q2))
                artifacts[q2] = (encoded, *artifact(encoded, 32))
            for q2 in (True, False, False, True, False, True):
                encoded, storage, address = artifacts[q2]
                out = (ctypes.c_int32 * n)()
                prefix = "bncfu_radix4" if q2 else "bncfu_ternary3"
                self.assertEqual(getattr(lib, prefix + "_gemv")(out, x, address, len(encoded), n, k, 8), 0)
                self.assertEqual(list(out), expected)
                self.assertEqual(ctypes.string_at(address, len(encoded)), encoded)
                self.assertGreaterEqual(ctypes.sizeof(storage), len(encoded))


if __name__ == "__main__":
    unittest.main(verbosity=2)
