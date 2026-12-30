# Needle 3 host baseline

For the shared Needle/Whistle/Mirage bare-metal entry, see
`doc/CACTUS_VEXII.md` in the parent MiCo-python checkout. `MAIN=cactus` uses
the same decoder with a separate generated input and a build-local ELF.
It uses `MiCo_Q8_MatMul` for signed Q.K dots, **not** for CQ indices.
For `TARGET=vexii_soc`, use `SPRAM=1 RAM_SIZE=256K SPARSE_RAM_SIZE=64M
MARCH=rv32imafc_zifencei` with either `OPT=cfu VLEN=128` (VpuCfu, not
BitNet) or `OPT=simd`. Keep the two `BUILD` directories separate. See
`doc/CACTUS_CFU.md` in the parent checkout for the SoC simulator and the
isolated `tests/cactus_planes_test` experiment; it is not a decoder mode.

For the opt-in per-head path set `CACTUS_QK_BATCH=1` with `OPT=cfu` and
`VPU_SCHEDULE=1` (query reuse) or `2` (prefetch with at least four vector
registers). `VLEN=128`, `256` and `512` are supported for this profile. The
wider builds zero-extend the 48-dimensional queries to 64 bytes and ensure
the corresponding K read stays within allocated memory. Padding never
changes the normalization dimension. Masks and ring wraps split the batch.
`TARGET=host OPT=ref` supports the same batch logic for testing. See the
parent `doc/MICO_VPU.md` for RTL modes, build examples and measurements.

Run the commands below from the **MiCo-python root** with its matching `project`
and `project/MiCo-Lib` revisions checked out. The generators require Python and
NumPy, not the Cactus SDK or network access. Use a host GCC toolchain with GNU
Make and assembler `.incbin` support. Use separate `BUILD` directories for each
flag set; run commands with the same `MAIN` **serially**, since the final ELF
is shared even when the object directories differ.

## Offline, synthetic fixtures

```sh
export OMP_NUM_THREADS=2 OPENBLAS_NUM_THREADS=2 PYTHONDONTWRITEBYTECODE=1
PY=${PY:-python}  # e.g. in the mico_env environment
"$PY" examples/needle_gen_cq_golden.py
"$PY" examples/needle_make_fixture.py
"$PY" examples/needle_make_fixture.py --windowed

make -C project -j4 TARGET=host MAIN=tests/cq_matmul_test BUILD=build/cq OPT=ref \
    EXTRA_CFLAGS='-Wall -Wextra' run-host
make -C project -j4 TARGET=host MAIN=tests/matmul_regression BUILD=build/cq OPT=ref \
    EXTRA_CFLAGS='-Wall -Wextra' run-host
make -C project -j4 TARGET=host MAIN=tests/needle_forward_test BUILD=build/needle_tiny \
    NEEDLE_CACT=tests/data/needle_tiny.cact NEEDLE_GOLDEN=tests/data/needle_tiny_golden.h \
    EXTRA_CFLAGS='-Wall -Wextra' run-host
make -C project -j4 TARGET=host MAIN=tests/needle_forward_test BUILD=build/needle_tiny_windowed \
    NEEDLE_CACT=tests/data/needle_tiny_windowed.cact \
    NEEDLE_GOLDEN=tests/data/needle_tiny_windowed_golden.h EXTRA_CFLAGS='-Wall -Wextra' run-host
```

The ignored `project/tests/data/` archives and C headers are regenerated, not
versioned. The CQ suite covers the LUT and scalar kernels, CQ3 cross-byte
indices, padded and zero groups, multiple output tiles, FWHT, FP16 conversion
and zero-centred RMSNorm (113 checks). The regular integer MatMul regression
also needs `OPT=ref` and compares 16 kernel pairs.

The two 5-token fixtures use seeded synthetic weights, asymmetric Monarch
factors and a placeholder RAW attachment. They take token IDs directly, not
text. The original tiny archive has SHA-256
`3d8574e4e63c10bb6b315e661c6d2a7738cb1bf42faed1ef37a0eb77557b32b6`.
The second uses 48-wide keys and 64-wide values, with a 3-key local window
in layer 0 and global attention in layer 1, with a CQ2 embedding and probe
matrix and a CQ4 query projection in layer 1. Both produce **two** NumPy
references using `quant=True` (row-wise A8): `kv_quant=True` models the C
per-head INT8 cache; `kv_quant=False` is the Python default. Both references
are independently reloaded and checked. The C test checks every KV8 logit,
argmax, cached K/V, layer output and intermediate extrema at all positions;
KV-off is a **negative control**, not another supported C cache mode. Both
fixtures pass 118 checks each. For the original tiny fixture the observed
maximum absolute logit errors are 5.72e-6 (KV8) and 0.0807519 (KV-off), even
though both predict the same argmax at every position.

ROW and DEQUANT fake-quantize **before** the FP32 dot, rounding halfway cases
to even under the default floating-point rounding mode. Post-scaling an
otherwise identical sum changed a later activation from −11.500017 to
−11.499993, sufficient to flip A8 and downstream token rankings in a real
16-layer search result. Exercise this contract without a model download:

```sh
make -C project -j4 MAIN=tests/cactus_quant_test TARGET=host BUILD=build/cx-quant \
    EXTRA_CFLAGS=-ffp-contract=off compile run-host
```

## Pinned real archive (requires local weights)

Use only the verified Needle 3 release below; passing a path embeds its bytes
into the executable. Neither that executable nor generated headers containing
real matrices should be distributed. Missing or wrong weights are errors.

```sh
set -eu
W="$PWD/data/needle/needle3.cact"
printf '%s  %s\n' c9d915eca282ed42d1a09b143b592adb4cc6744ffe2d294adf5cfc5548170c38 "$W" | sha256sum -c -
"$PY" examples/needle_gen_cq_golden.py --archive "$W"
make -C project -j4 TARGET=host MAIN=tests/cq_matmul_test BUILD=build/cq OPT=ref \
    EXTRA_CFLAGS='-Wall -Wextra' run-host
make -C project -j4 TARGET=host MAIN=tests/needle_cact_parse_test BUILD=build/needle \
    NEEDLE_CACT="$W" EXTRA_CFLAGS='-Wall -Wextra' run-host
make -C project -j4 TARGET=host MAIN=needle BUILD=build/needle NEEDLE_CACT="$W" \
    EXTRA_CFLAGS='-Wall -Wextra' needle.elf
./project/needle.elf --selftest
./project/needle.elf --tokens 2,10,20,30,40 --max-new 5
```

The expanded CQ suite includes the original K, V and confidence query
matrices (147 checks total). Parsing checks 581 records (2,285 assertions).
At context 512 the static arena needs 5,948,032 B of 8,388,608 B; that is not
peak process RAM. The default **ROW** policy produced `gen: 455 8110 624 1770 511`.

To compare the MiCo-Lib LUT implementation, run the following **separately**.
It quantizes rotated activations per group, not the original activation row.
Its observed `gen: 455 8110 38 15 38` diverges on token 3. This is a diagnostic,
not a replacement for ROW. Re-run the preceding `MAIN=needle` command to restore ROW.

```sh
make -C project -j4 TARGET=host MAIN=needle BUILD=build/needle-lut NEEDLE_CACT="$W" \
    EXTRA_CFLAGS='-DNEEDLE_CQ_MICO -Wall -Wextra' needle.elf
./project/needle.elf --tokens 2,10,20,30,40 --max-new 5
```

Scope: pinned text architecture, per-record CQ2/CQ4, confidence-head records present but not
executed, token-level inference only. The C runtime caps attention by the
archive's `kv_window` and applies `sliding_window` to non-global layers.
The synthetic test crosses a short local window, not the real 256-token KV
window. No claim of official engine, grammar, tool-use or hardware equivalence.
