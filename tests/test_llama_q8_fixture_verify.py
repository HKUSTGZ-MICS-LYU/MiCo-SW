#!/usr/bin/env python3
"""Native tests of the real estimator's synthetic Q8 preflight.

Run: python -B sw/tests/test_llama_q8_fixture_verify.py -v
Only temporary native GCC builds are used: no RTL, model staging, or make.
The instruction model is NOT a cache, timing, or hardware simulation.
"""
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SW = Path(__file__).resolve().parents[1]
VEXII = SW.parent
KERNEL = SW / 'MiCo-Lib/targets/vexii_soc/bncfu'
SPEC = importlib.util.spec_from_file_location('llama_fixture_generator', VEXII / 'tools/bncfu_llama_fixtures.py')
GEN = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GEN)


def model_bytes(config=(32, 64, 1, 4, 4, 129, 16), all_w8=False):
    dim, _, layers, _, _, _, _ = config
    offset = 256 + (layers * dim * 2 + dim) * 4
    result = bytearray(offset + layers * 14)
    struct.pack_into('<II7i', result, 0, 0x616B3432, 1, *config)
    result[offset:] = bytes(([8 if all_w8 else 2, 8] * layers) * 7)
    return bytes(result)


class FixtureVerifierTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which(os.environ.get('CC', 'gcc')):
            raise unittest.SkipTest('native GCC unavailable')
        cls.temp = tempfile.TemporaryDirectory(prefix='llama-q8-native-')
        cls.root = Path(cls.temp.name)
        cls.counter = 0
        cls.stats = {'positive_binaries': 0, 'integer_output_elements': 0,
                     'negative_runtime_cases': 0, 'compile_guard_rejections': 0,
                     'measured_entrypoint_smokes': 0}
        cls.observed = [SW / 'llama2_perf_est.c', SW / 'llama2_q8_fixture_verify.h',
                        SW / 'model.h', SW / 'model.bin', VEXII / 'soc.h',
                        VEXII / 'tools/bncfu_llama_fixtures.py']
        cls.before = {p: hashlib.sha256(p.read_bytes()).hexdigest()
                      for p in cls.observed if p.exists()}

    @classmethod
    def tearDownClass(cls):
        try:
            for path, digest in cls.before.items():
                if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
                    raise AssertionError(f'External source/staging changed during tests: {path}')
            print('LLAMA_Q8_NATIVE_TEST_COUNTS ' + repr(cls.stats), flush=True)
        finally:
            cls.temp.cleanup()

    def workspace(self):
        type(self).counter += 1
        path = self.root / str(self.counter)
        path.mkdir()
        return path

    def run_command(self, command, *, success=True):
        result = subprocess.run(list(map(str, command)), text=True, capture_output=True,
                                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'},
                                timeout=180)
        self.assertNotRegex(result.stderr, r'runtime error:|ERROR: AddressSanitizer|UndefinedBehaviorSanitizer')
        if success:
            self.assertEqual(result.returncode, 0, ' '.join(map(str, command)) + '\n' + result.stdout + result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, 'command unexpectedly succeeded: ' + ' '.join(map(str, command)))
        return result

    def inputs(self, raw=None):
        directory = self.workspace()
        raw = model_bytes() if raw is None else raw
        (directory / 'model.bin').write_bytes(raw)
        header, blob, metadata = GEN.generate_fixtures(raw, vlen=256, qtype='1.5b',
                                                      binary_path=str(directory / 'fixtures.bin'))
        (directory / 'llama_q8_fixtures.h').write_text(header)
        (directory / 'fixtures.bin').write_bytes(blob)
        return directory, header, metadata

    def flags(self, packed=True, verify=True):
        values = {'USE_HOST': '1', 'MICO_ALIGN': '32', 'VLEN': '256',
                  'BNCFU_REG_DEPTH': '3', 'BNCFU_WITH_Q2': '0',
                  'BNCFU_INT8_MATMUL': str(int(packed)),
                  'LLAMA_Q8_FIXTURE_VERIFY': str(int(verify))}
        if packed:
            values.update(MICO_BNCFU_Q8_OVERRIDE='1', LLAMA_BNCFU_PACKED_FIXTURES='1')
        return values

    def compile(self, directory, packed=True, verify=True, require_q8_symbol=True, measured=False):
        # Include the production estimator, preserving its exact Config/QScheme,
        # load_model_meta(), fill_qbytes(), and inclusion order. Unused estimator
        # paths are dropped by section GC; no replacement allocator or Q8 shim.
        source = directory / 'host.c'
        source.write_text('''#define main llama_estimator_original_main
#include "llama2_perf_est.c"
#undef main
#ifdef BNCFU_RADIX4_TEST_BACKEND
#include "bncfu_radix4_test_backend.h"
#endif
#ifdef LLAMA_Q8_NATIVE_MEASURED_SMOKE
#include "mico_runtime.h"
extern MiCoRuntime MiCo_runtime;
static void check_measured_entrypoint(void) {
    float activation[32]; qbyte quantized[32];
    fill_float(activation, 32);
    Tensor2D_F32 x = {.shape = {1, 32}, .data = activation};
    Tensor2D_Q8 qx = {.shape = {1, 32}, .data = quantized, .wq = 8};
    MiCo_2D_quant(&qx, &x, 8);
    int64_t dot = 0;
    for (size_t k = 0; k < 32; ++k)
        dot += (int32_t)quantized[k] * ((int)((k * 17u) % 127u) - 63);
    float expected = (float)dot * (0.02f * qx.scale);
    if (!isfinite(expected) || fabsf(expected) < 1e-6f)
        die("Invalid independent measured-path reference");
    if (MiCo_runtime.matmul_matrix[qlog(8)][qlog(8)] != MiCo_Q8_MatMul)
        die("Measured path runtime table does not select Q8 MatMul");
    size_t dots_before = bncfu_model_dots;
    float sink_before = profile_sink;
    const Profile *first = profile_matmul(32, 129, 8, 8);
    float observed = profile_sink - sink_before;
    size_t dots_after = bncfu_model_dots;
    size_t expected_dots = BNCFU_INT8_MATMUL ? 129u * 6u * PROFILE_REPEATS : 0;
    if (dots_after - dots_before != expected_dots)
        die("Measured path CFU instruction count mismatch");
    if (!isfinite(observed) || fabsf(observed - expected) > 1e-5f * (1.f + fabsf(expected)))
        die("Measured path FP32 output disagrees with independent scalar reference");
    float sink_after = profile_sink;
    const Profile *second = profile_matmul(32, 129, 8, 8);
    if (first != second || bncfu_model_dots != dots_after || profile_sink != sink_after)
        die("Measured path repeated key did not reuse profile cache");
    printf("MEASURED_ENTRYPOINT n=32 d=129 observed=%.9g expected=%.9g new_dots=%zu cache_dots=0 status=PASS\\n",
           (double)observed, (double)expected, dots_after - dots_before);
}
#endif
int main(int argc, char **argv) {
#if LLAMA_Q8_FIXTURE_VERIFY
    Config cfg = {0}; QScheme qs = {{0}};
    load_model_meta(&cfg, &qs);
    if (argc > 1 && !strcmp(argv[1], "cfg")) cfg.seq_len++;
    if (argc > 1 && !strcmp(argv[1], "layers")) cfg.n_layers++;
    if (argc > 1 && !strcmp(argv[1], "heads")) cfg.n_heads = 0;
    if (argc > 1 && !strcmp(argv[1], "kvheads")) cfg.n_kv_heads = 3;
    if (argc > 1 && !strcmp(argv[1], "qs")) qs.ops[0][0] = 4;
#if BNCFU_INT8_MATMUL
    if (argc > 1 && !strcmp(argv[1], "lookup")) {
        (void)llama_q8_fixture_lookup(cfg.dim, cfg.vocab_size);
        return 0;
    }
#endif
    llama_q8_preflight(&cfg, &qs);
#ifdef BNCFU_RADIX4_TEST_BACKEND
    printf("NATIVE_MODEL_DOTS=%zu\\n", bncfu_model_dots);
#endif
#ifdef LLAMA_Q8_NATIVE_MEASURED_SMOKE
    check_measured_entrypoint();
#endif
    qscheme_free(&qs);
#else
    (void)argc; (void)argv;
    puts("LLAMA_Q8_VERIFY_COMPILED_OUT");
#endif
    return 0;
}
''')
        binary = directory / 'host'
        args = [os.environ.get('CC', 'gcc'), '-std=gnu11', '-O1', '-g',
                '-Wall', '-Wextra', '-Wno-sign-compare', '-Wno-unused-function',
                '-Werror=implicit-function-declaration', '-fno-inline',
                '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                '-fno-omit-frame-pointer', '-no-pie',
                f'-DLLAMA2_BIN="{directory / "model.bin"}"']
        args += [f'-D{k}={v}' for k, v in self.flags(packed, verify).items()]
        args += [f'-I{p}' for p in (directory, SW, SW / 'tests', KERNEL, SW / 'MiCo-Lib/include')]
        args += [source, SW / 'MiCo-Lib/src/utils.c', SW / 'MiCo-Lib/src/profile.c',
                 SW / 'MiCo-Lib/src/profilers.c', SW / 'MiCo-Lib/src/mico/qmatmul.c']
        if packed or measured:
            args += ['-DBNCFU_RADIX4_TEST_BACKEND', SW / 'tests/bncfu_radix4_model.c']
        if packed:
            args += [KERNEL / 'bitnet_cfu_ternary3.c', KERNEL / 'bitnet_cfu_q8_matmul.c']
        if measured:
            args += ['-DLLAMA_Q8_NATIVE_MEASURED_SMOKE=1']
            args += [SW / 'MiCo-Lib/src/mico' / name for name in
                     ('bitlinear.c', 'mico_runtime.c', 'quant.c', 'qbuffer.c')]
        args += ['-lm', '-o', binary]
        self.run_command(args)
        nm = self.run_command([os.environ.get('NM', 'nm'), '--defined-only', binary]).stdout
        parsed = {p[-1]: p[-2] for line in nm.splitlines() if len(p := line.split()) >= 3}
        if verify and require_q8_symbol:
            self.assertEqual(parsed.get('MiCo_Q8_MatMul'), 'T' if packed else 'W')
            if packed:
                self.assertEqual(parsed.get('bncfu_ternary3_gemm'), 'T')
                self.assertFalse(any(n.startswith('bncfu_radix4_') for n in parsed))
        elif not verify:
            self.assertFalse(any(n.startswith('llama_q8_') for n in parsed))
        return binary

    def positive(self, raw, expected_shapes=None):
        directory, _, metadata = self.inputs(raw)
        shapes = {(f['n'], f['d']) for f in metadata['fixtures']}
        if expected_shapes is not None:
            self.assertEqual(shapes, set(expected_shapes))
        for packed in (False, True):
            with self.subTest(packed=packed, shapes=shapes):
                binary = self.compile(directory, packed=packed)
                output = self.run_command([binary]).stdout
                matches = re.findall(r'LLAMA_Q8_FIXTURE_VERIFY n=(\d+) d=(\d+) elements=(\d+) status=PASS format=(\S+)', output)
                self.assertEqual({(int(n), int(d)) for n, d, _, _ in matches}, shapes)
                self.assertEqual(len(matches), len(shapes))
                self.assertTrue(all(int(d) == int(count) for _, d, count, _ in matches))
                self.assertTrue(all(fmt == ('bncfu-ternary3-v1' if packed else 'raw-int8') for *_, fmt in matches))
                if packed:
                    expected_dots = sum(d * (n // 32) * 6 for n, d in shapes)
                    self.assertIn(f'NATIVE_MODEL_DOTS={expected_dots}', output)
                self.stats['positive_binaries'] += 1
                self.stats['integer_output_elements'] += sum(d for _, d in shapes)
                print('PASS native ' + ('packed' if packed else 'raw') + ' shapes=' + repr(sorted(shapes)), flush=True)

    def test_01_phase_wrap_raw_and_real_packed(self):
        self.positive(model_bytes(), {(32, 129)})

    def test_02_all_w8_deduplicated_shape_coverage(self):
        self.positive(model_bytes(all_w8=True), {(32, 32), (32, 64), (64, 32), (32, 129)})

    def test_03_actual_model_head_shapes(self):
        for filename, shape in [('llama_3M_W2A8.bin', (256, 4096)),
                                ('llama_28M_W2A8.bin', (512, 4096))]:
            path = SW / 'llama2' / filename
            if not path.exists():
                self.skipTest(f'actual metadata unavailable: {path}')
            # Only metadata is consumed. Never claim real model weights packed.
            metadata = GEN.parse_model_metadata(path.read_bytes())
            length = metadata['qscheme_offset'] + metadata['qscheme_bytes']
            with path.open('rb') as stream:
                raw = stream.read(length)
            with self.subTest(model=filename):
                self.positive(raw, {shape})

    def test_04_input_metadata_mismatch(self):
        directory, _, _ = self.inputs()
        binary = self.compile(directory)
        for mode, message in [('cfg', 'model configuration mismatch'),
                              ('layers', 'model configuration mismatch'),
                              ('heads', 'Invalid Q8 fixture model configuration'),
                              ('kvheads', 'Invalid Q8 fixture model configuration'),
                              ('qs', 'qscheme mismatch')]:
            with self.subTest(mode=mode):
                result = self.run_command([binary, mode], success=False)
                self.assertIn(message, result.stdout + result.stderr)
                self.stats['negative_runtime_cases'] += 1

    def test_05_malformed_fixture_declarations(self):
        for kind, message in [('missing', 'Missing packed Q8 fixture'),
                              ('duplicate', 'Duplicate packed Q8 fixture'),
                              ('capacity', 'capacity mismatch'),
                              ('alignment', 'alignment/bounds mismatch'),
                              ('bounds', 'alignment/bounds mismatch'),
                              ('qscheme_capacity', 'qscheme capacity mismatch'),
                              ('coverage', 'coverage mismatch')]:
            with self.subTest(kind=kind):
                directory, header, metadata = self.inputs()
                mode = 'lookup'
                if kind == 'missing':
                    header = header.replace('.n = 32, .d = 129', '.n = 64, .d = 129')
                elif kind == 'duplicate':
                    line = next(line for line in header.splitlines() if '.n = 32, .d = 129' in line)
                    header = header.replace(line, line + '\n' + line)
                    header = header.replace('#define LLAMA_Q8_FIXTURE_COUNT 1', '#define LLAMA_Q8_FIXTURE_COUNT 2')
                elif kind == 'capacity':
                    size = metadata['fixtures'][0]['packed_bytes']
                    header = header.replace(f'.packed_bytes = {size}u', f'.packed_bytes = {size - 1}u')
                elif kind == 'alignment':
                    header = header.replace('llama_q8_fixture_blob_data + 0u', 'llama_q8_fixture_blob_data + 1u')
                elif kind == 'bounds':
                    header = header.replace('llama_q8_fixture_blob_data + 0u',
                                            f'llama_q8_fixture_blob_data + {len((directory / "fixtures.bin").read_bytes())}u')
                elif kind == 'qscheme_capacity':
                    header = header.replace('static const uint8_t llama_q8_fixture_qscheme[] = {',
                                            'static const uint8_t llama_q8_fixture_qscheme[] = { 2,')
                    mode = 'preflight'
                elif kind == 'coverage':
                    header = header.replace('#define LLAMA_Q8_FIXTURE_COUNT 1', '#define LLAMA_Q8_FIXTURE_COUNT 0')
                    mode = 'preflight'
                (directory / 'llama_q8_fixtures.h').write_text(header)
                # Constant-invalid declarations may prove die() inevitable, so
                # section GC can legitimately remove the unreachable Q8 kernel.
                binary = self.compile(directory, require_q8_symbol=False)
                result = self.run_command([binary, mode], success=False)
                self.assertIn(message, result.stdout + result.stderr)
                self.stats['negative_runtime_cases'] += 1

    def test_06_corrupt_packed_blob_numerical_rejection(self):
        directory, _, _ = self.inputs()
        payload = bytearray((directory / 'fixtures.bin').read_bytes())
        payload[0] ^= 1
        (directory / 'fixtures.bin').write_bytes(payload)
        binary = self.compile(directory)
        result = self.run_command([binary], success=False)
        self.assertIn('LLAMA_Q8_FIXTURE_MISMATCH', result.stdout + result.stderr)
        self.stats['negative_runtime_cases'] += 1

    def test_07_raw_default_verification_compiled_out(self):
        directory = self.workspace()
        binary = self.compile(directory, packed=False, verify=False)
        self.assertIn('LLAMA_Q8_VERIFY_COMPILED_OUT', self.run_command([binary]).stdout)

    def test_08_preprocessor_guards(self):
        directory, _, _ = self.inputs()
        source = directory / 'guard.c'
        source.write_text('#include "llama2_q8_fixture_verify.h"\n')
        base = self.flags()
        base['QUANTIZED'] = '1'
        cases = [({'BNCFU_INT8_MATMUL': '0'}, 'raw Q8 kernel'),
                 ({'LLAMA_BNCFU_PACKED_FIXTURES': None}, 'requires Python-prepacked'),
                 ({'LLAMA_Q8_FIXTURE_VERIFY': '0'}, 'require preflight'),
                 ({'QUANTIZED': None}, 'requires QUANTIZED'),
                 ({'MICO_BNCFU_Q8_OVERRIDE': None}, 'require the BNCFU Q8 override'),
                 ({'VLEN': '128'}, 'VLEN mismatch'),
                 ({'BNCFU_WITH_Q2': '1'}, 'format mismatch'),
                 ({'MICO_ALIGN': '16'}, 'vector aligned'),
                 ({'USE_ALT_LAYOUT': '1'}, 'require [N,K] layout')]
        for changes, message in cases:
            values = {**base, **changes}
            args = [os.environ.get('CC', 'gcc'), '-E', '-x', 'c']
            args += [f'-D{k}={v}' for k, v in values.items() if v is not None]
            args += [f'-I{p}' for p in (directory, SW, SW / 'MiCo-Lib/include')]
            with self.subTest(changes=changes):
                result = self.run_command(args + [source], success=False)
                self.assertIn(message, result.stderr)
                self.stats['compile_guard_rejections'] += 1

    def test_09_full_raw_loaders_reject_packed_switch(self):
        for filename in ('llama2.c', 'llama2_benchmark.c'):
            for defines in ('-DBNCFU_INT8_MATMUL=1', '-DMICO_BNCFU_Q8_OVERRIDE=1'):
                with self.subTest(source=filename, guard=defines):
                    result = self.run_command([os.environ.get('CC', 'gcc'), '-E', '-DUSE_HOST', defines,
                                               f'-I{SW / "MiCo-Lib/include"}', SW / filename], success=False)
                    self.assertIn('Full LLM raw-weight loader does not support packed Q8', result.stderr)
                    self.stats['compile_guard_rejections'] += 1

    def test_10_measured_entrypoint_and_profile_cache(self):
        directory, _, _ = self.inputs()
        for packed in (False, True):
            with self.subTest(packed=packed):
                binary = self.compile(directory, packed=packed, measured=True)
                output = self.run_command([binary]).stdout
                self.assertEqual(len(re.findall(r'^MATMUL_SAMPLE n=32 d=129 wq=8 aq=8 ', output, re.M)), 1)
                self.assertEqual(len(re.findall(r'LLAMA_Q8_FIXTURE_VERIFY n=32 d=129 elements=129 status=PASS', output)), 1)
                dots = 774 if packed else 0
                self.assertIn(f'new_dots={dots} cache_dots=0 status=PASS', output)
                record = next(line for line in output.splitlines() if line.startswith('MEASURED_ENTRYPOINT '))
                print(('packed ' if packed else 'raw ') + record, flush=True)
                self.stats['positive_binaries'] += 1
                self.stats['integer_output_elements'] += 129
                self.stats['measured_entrypoint_smokes'] += 1


if __name__ == '__main__':
    unittest.main(verbosity=2)
