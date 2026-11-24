/*
 * Single-K INT8 MatMul comparison harness: one shape, one whole-API cycle
 * measurement, the same raw signed INT8 inputs on both accelerators.
 *
 * Everything below is plain C. There are no RVV intrinsics in this file, so
 * the exact same source builds for
 *   - the Vicuna2 RVV build, where MiCo_Q8_MatMul comes from
 *     sw/MiCo-Lib/targets/rvv/qmatmul.c, and
 *   - the BNCFU build, where BNCFU_INT8_MATMUL=1 compiles in the packed-weight
 *     override sw/MiCo-Lib/targets/vexii_soc/bncfu/bitnet_cfu_q8_matmul.c.
 *
 * Data contract (identical on both sides):
 *   A is raw contiguous signed INT8 [M,K]  (activations)
 *   W is raw contiguous signed INT8 [N,K]  (weights, logical row per output)
 *   O is INT32 [M,N], O[m,n] = sum_k A[m,k] * W[n,k]
 * The reference below is scalar: int32 products accumulated in int64.
 *
 * BNCFU packed weights
 * --------------------
 * The accelerated BNCFU MiCo_Q8_MatMul override cannot consume raw W:
 * bitnet_cfu_q8_matmul.c requires Python-packed, VLEN-bound W8 data. The
 * packing is exact (it reproduces the original signed INT8 values), it is
 * *not* a lossy low-bit approximation:
 *   - BNCFU_WITH_Q2=0, the paper qtype 1.5b configuration, uses
 *     bncfu-ternary3-v1 with bits=8: every weight is exactly
 *     sum(d[p] * 3^p) for p=0..5 with d[p] in {-1,0,+1}. Six balanced ternary
 *     digits cover [-364,364], so every value in [-128,127] is exact.
 *   - BNCFU_WITH_Q2=1 uses bncfu-radix4-v1 with bits=8 and a +42 correction.
 * Both formats are produced by
 *   sw/MiCo-Lib/targets/vexii_soc/bncfu/weight_recode.py
 * and this file re-implements the same two byte layouts so the harness stays
 * self-contained (no data files, no generated header, no heap). The packers
 * are pure setup: they run once, before the timed call, mirroring the offline
 * Python preparation. They are byte-verified against weight_recode.py by
 * `tools/run_q8_single_k_compare.sh --verify-packing` (both formats, several
 * K, byte-identical plus exact decoder round-trip).
 *
 * Quantization width does not enter this path. BNCFU_QUANT_WIDTH only sizes the
 * FP32 -> INT8 Q8 quant lane (BNCFU_QUANT_ELEMS/CHUNKS, BitNetCfu.scala
 * quantLanes = quantWidth/32); the Q8 MatMul override uses VLEN only, for
 * B = VLEN/8. The paper point is V256W128Q64 = VLEN 256, BDOT_WIDTH 128,
 * QUANT_WIDTH 64 (paper/Main.txt:296; the trailing 64 is not the bus width),
 * so the harness is built and simulated with BNCFU_QUANT_WIDTH=64 /
 * --bitnet-cfu-quant-width 64 and a 64-bit --bitnet-cfu-bus-width.
 *
 * Timer
 * -----
 * rdtime reads the CLINT mtime, which advances exactly one tick per clock
 * cycle in this SoC (ext/SpinalHDL/lib/src/main/scala/spinal/lib/misc/Clint.scala
 * `time := time + 1`). rdtime is only decoded when the SoC enables Zicntr
 * (PrivilegedPlugin: `withRdTime = extension.withRdTime`, and
 * `withRdTime = check("zicntr")`), which MiCoSocSim selects with
 * `--with-rdtime`. Run the simulator with that flag or the first rdtime traps:
 * sim_soc_bncfu.sh does not pass it by itself. rdcycle needs exactly the same
 * flag (the cycle counter is also gated on Zicntr), so rdtime costs nothing
 * extra and matches the requested measurement.
 *
 * Measurement
 * -----------
 * Exactly one MiCo_Q8_MatMul call, with the timer read before and after it and
 * nothing else inside. Both builds therefore pay the same one cold call (cold
 * i-cache, cold data, CFU CONFIG/enable included on the BNCFU side).
 *
 * Output is exactly two lines, both starting with Q8_SINGLE_K so a strict
 * parser cannot confuse them with another test:
 *   Q8_SINGLE_K M=8 K=1024 N=8 cycles=<n> checksum=<8 hex digits> failures=<n>
 *   Q8_SINGLE_K PASS            (or Q8_SINGLE_K FAIL)
 * A setup failure prints Q8_SINGLE_K SETUP_MISMATCH ... and then FAIL.
 */

#include <limits.h>
#include <stdint.h>
#include <string.h>

#include "mico_qnn.h"

#ifdef RISCV_VEXII
#include "sim_stdlib.h"
#else
#include <stdio.h>
#endif

/* ------------------------------------------------------------------- shape */
#ifndef Q8_M
#define Q8_M 8
#endif
#ifndef Q8_N
#define Q8_N 8
#endif
#ifndef Q8_K
#define Q8_K 1024
#endif

#define Q8_INPUTS  (Q8_M * Q8_K)
#define Q8_WEIGHTS (Q8_N * Q8_K)
#define Q8_OUTPUTS (Q8_M * Q8_N)

/* Inputs/outputs live in fast on-chip RAM, like sw/tests/vicuna2_q8_smoke.c.
 * aligned(64) is a multiple of every supported BNCFU packed alignment
 * (VLEN/8 <= 64). */
#ifdef RISCV_VEXII
#define Q8_ONCHIP __attribute__((section(".onchip"), aligned(64)))
#else
#define Q8_ONCHIP __attribute__((aligned(64)))
#endif

/* --------------------------------------------------------------- data buffers */
static int8_t A[Q8_INPUTS] Q8_ONCHIP;
static int8_t W[Q8_WEIGHTS] Q8_ONCHIP;
static int32_t O[Q8_OUTPUTS + 1] Q8_ONCHIP; /* one trailing guard word */
static int32_t O_ref[Q8_OUTPUTS + 1] Q8_ONCHIP;
/* Q8x2 (W2A8): the scalar reference wants a row-major bit stream, the
 * accelerators want their own packing, so both are prepared. */
static uint8_t W2_ref[(Q8_N * Q8_K + 3) / 4] Q8_ONCHIP;
static uint8_t W2_acc[Q8_N * Q8_K] Q8_ONCHIP;
static int32_t O2[Q8_OUTPUTS + 1] Q8_ONCHIP;
static int32_t O2_ref[Q8_OUTPUTS + 1] Q8_ONCHIP;
static int8_t W2_exp[Q8_WEIGHTS] Q8_ONCHIP;
static int32_t O2_exp[Q8_OUTPUTS + 1] Q8_ONCHIP;
#define Q8_GUARD 0x5a5a5a5au

/* ------------------------------------------------------------ packed build */
/* Keyed on the Makefile switch, and cross-checked against the symbol the
 * Makefile defines for the same decision (vexii_soc.mk:177-179). */
#if defined(BNCFU_INT8_MATMUL) && BNCFU_INT8_MATMUL
#if !defined(MICO_BNCFU_Q8_OVERRIDE)
#error "BNCFU_INT8_MATMUL=1 must also define MICO_BNCFU_Q8_OVERRIDE"
#endif
#define Q8_PACKED_WEIGHTS 1
#elif defined(MICO_BNCFU_Q8_OVERRIDE)
#error "MICO_BNCFU_Q8_OVERRIDE without BNCFU_INT8_MATMUL=1"
#else
#define Q8_PACKED_WEIGHTS 0
#endif

#if Q8_PACKED_WEIGHTS
#ifndef VLEN
#define VLEN 256
#endif
#ifndef BNCFU_WITH_Q2
#define BNCFU_WITH_Q2 0
#endif
#if BNCFU_WITH_Q2
#include "MiCo-Lib/targets/vexii_soc/bncfu/bitnet_cfu_radix4.h"
#else
#include "MiCo-Lib/targets/vexii_soc/bncfu/bitnet_cfu_ternary3.h"
#endif

#define Q8_B (VLEN / 8)

/* bncfu-ternary3-v1, bits=8 (P=6 planes, tiles=ceil(K/B)):
 *   size = N * ceil(ceil(K/B)*P/4) * B */
#define Q8_T3_TILES     ((Q8_K + Q8_B - 1) / Q8_B)
#define Q8_T3_SLOTS     (Q8_T3_TILES * 6)
#define Q8_T3_ROW_BYTES (((Q8_T3_SLOTS + 3) / 4) * Q8_B)

/* bncfu-radix4-v1, bits=8 (P=4 planes, T=8/bits=1 tile per group):
 *   groups = ceil(K/B), size = N * groups * B */
#define Q8_R4_GROUPS   ((Q8_K + Q8_B - 1) / Q8_B)
#define Q8_R4_ROW_BYTES (Q8_R4_GROUPS * Q8_B)

#if BNCFU_WITH_Q2
#define Q8_PACKED_ROW_BYTES Q8_R4_ROW_BYTES
#define Q8_PACKED_SIZE_FN bncfu_radix4_packed_size
#else
#define Q8_PACKED_ROW_BYTES Q8_T3_ROW_BYTES
#define Q8_PACKED_SIZE_FN bncfu_ternary3_packed_size
#endif
#define Q8_PACKED_BYTES (Q8_N * Q8_PACKED_ROW_BYTES)

static uint8_t packed_W[Q8_PACKED_BYTES] Q8_ONCHIP;

/* bncfu-radix4-v1, bits=8, byte-for-byte the weight_recode.py layout:
 *   w = 42 + sum(d[p] * 4^p), d[p] = (((w + 128) >> 2p) & 3) - 2
 *   byte at [row][group][plane][lane/4], four lane codes per byte, low lane
 *   in the low two bits. Missing K lanes encode w = 0. */
#if BNCFU_WITH_Q2
static void q8_pack_weights(void) {
    memset(packed_W, 0, sizeof(packed_W));
    for (size_t row = 0; row < Q8_N; ++row) {
        for (size_t group = 0; group < Q8_R4_GROUPS; ++group) {
            for (size_t plane = 0; plane < 4; ++plane) {
                for (size_t lane = 0; lane < Q8_B; lane += 4) {
                    uint8_t byte = 0;
                    for (size_t field = 0; field < 4; ++field) {
                        const size_t col = group * Q8_B + lane + field;
                        const int w = col < Q8_K ? (int)W[row * Q8_K + col] : 0;
                        const int digit = (((w + 128) >> (2 * plane)) & 3) - 2;
                        byte = (uint8_t)(byte | ((digit & 3) << (2 * field)));
                    }
                    packed_W[row * Q8_PACKED_ROW_BYTES + group * Q8_B
                             + plane * (Q8_B / 4) + lane / 4] = byte;
                }
            }
        }
    }
}
#else
/* bncfu-ternary3-v1, bits=8, byte-for-byte the weight_recode.py layout:
 *   w = sum(d[p] * 3^p), d[p] in {-1,0,+1}, codes -1 => 3, 0 => 0, +1 => 1;
 *   slot = tile*6 + plane; byte at [row][slot/4][slot%4][lane/4].
 * C integer division truncates toward zero, so the remainder is normalised to
 * the non-negative form Python's % 3 produces. */
static void q8_pack_weights(void) {
    memset(packed_W, 0, sizeof(packed_W));
    for (size_t row = 0; row < Q8_N; ++row) {
        for (size_t col = 0; col < Q8_K; ++col) {
            int value = (int)W[row * Q8_K + col];
            const size_t tile = col / Q8_B;
            const size_t lane = col % Q8_B;
            for (size_t plane = 0; plane < 6; ++plane) {
                int rem = (value + 1) % 3;
                if (rem < 0) rem += 3;
                const int digit = rem - 1;
                value = (value - digit) / 3; /* exact by construction */
                const size_t slot = tile * 6 + plane;
                packed_W[row * Q8_PACKED_ROW_BYTES + (slot / 4) * Q8_B
                         + (slot % 4) * (Q8_B / 4) + lane / 4]
                    |= (uint8_t)((digit & 3) << (2 * (lane % 4)));
            }
        }
    }
}
#endif
#endif /* Q8_PACKED_WEIGHTS */

/* ------------------------------------------------------------ data and time */
/* Deterministic 32-bit LCG (Numerical Recipes constants). The same sequence is
 * produced on every target, so both builds see identical bytes. Taking the top
 * byte of each draw gives a uniform full-range signed INT8. */
static uint32_t rng_state;
static uint32_t rng_next(void) {
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state;
}
static void fill_inputs(void) {
    rng_state = 0x9e3779b9u;
    for (size_t i = 0; i < Q8_INPUTS; ++i) A[i] = (int8_t)(rng_next() >> 24);
    for (size_t i = 0; i < Q8_WEIGHTS; ++i) W[i] = (int8_t)(rng_next() >> 24);
}

#ifdef Q8_CBO
/* Zicbom cache-block maintenance, used only when the CPU L1 is enabled but not
 * coherent with the vector unit's own bus master. Fences order memory but do
 * not clean/invalidate a non-coherent L1, so the handoff is explicit. */
#define Q8_CACHE_LINE 64
static inline void q8_cbo_op(const void *p, size_t bytes, int flush)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)(Q8_CACHE_LINE - 1);
    uintptr_t e = ((uintptr_t)p + bytes + Q8_CACHE_LINE - 1) & ~(uintptr_t)(Q8_CACHE_LINE - 1);
    for (; a < e; a += Q8_CACHE_LINE) {
        if (flush)
            __asm__ volatile("cbo.flush (%0)" :: "r"(a) : "memory");
        else
            __asm__ volatile("cbo.inval (%0)" :: "r"(a) : "memory");
    }
}
#endif

/* CLINT mtime, one tick per clock cycle. --with-rdtime is mandatory.
 * always_inline keeps both builds at a bare `rdtime` (the BNCFU build uses
 * -fno-inline) so neither side pays a helper call. */
static inline __attribute__((always_inline)) uint32_t q8_timer(void) {
    uint32_t value;
#if defined(__riscv)
    __asm__ volatile("rdtime %0" : "=r"(value) :: "memory");
#else
    value = 0; /* host build: packing/correctness only, no cycle claim */
#endif
    return value;
}


/* ------------------------------------------------- Q8x2 (W2A8) comparison */
static int q8x2_value(size_t o, size_t k) {
    /* Ternary weights only: BNCFU's Q8x2 override runs the 1.5b (ternary)
     * datapath, which cannot represent -2. Keeping the same value set on every
     * backend makes the three-way comparison like-for-like. */
    static const int v[3] = {-1, 0, 1};
    return v[(o * 3u + k * 5u + (k >> 2)) % 3u];
}

#if defined(MICO_BNCFU_Q8_OVERRIDE)
#ifndef VLEN
#define VLEN 256
#endif
#define Q2_B (VLEN / 8)
#define Q2_TILES ((Q8_K + Q2_B - 1) / Q2_B)
#define Q2_SLOTS (Q2_TILES * 3)          /* ternary3 with bits=2 -> 3 planes */
#define Q2_ROW_BYTES (((Q2_SLOTS + 3) / 4) * Q2_B)
#endif

static unsigned run_q8x2(void) {
    /* Reference layout: row-major bit stream, as MiCo_Q8x2_MatMul_Ref reads it. */
    memset(W2_ref, 0, sizeof(W2_ref));
    for (size_t o = 0; o < Q8_N; ++o)
        for (size_t k = 0; k < Q8_K; ++k)
            W2_ref[(o * Q8_K + k) / 4] |=
                (uint8_t)(((unsigned)q8x2_value(o, k) & 3u) << ((k & 3u) * 2u));

    /* Accelerator layout. */
    memset(W2_acc, 0, sizeof(W2_acc));
#if defined(MICO_BNCFU_Q8_OVERRIDE)
    /* The BNCFU override loads row-major 2-bit rows and uses bdot2, i.e. the
     * same layout as MiCo_Q8x2_MatMul_Ref. */
    for (size_t o = 0; o < Q8_N; ++o)
        for (size_t k = 0; k < Q8_K; ++k)
            W2_acc[(o * Q8_K + k) / 4] |=
                (uint8_t)(((unsigned)q8x2_value(o, k) & 3u) << ((k & 3u) * 2u));
#else
    /* Vicuna2 now expands the packed layer to INT8 inside the API, so the
     * packed input must use the ordinary row-major bit stream. */
    for (size_t o = 0; o < Q8_N; ++o)
        for (size_t k = 0; k < Q8_K; ++k)
            W2_acc[(o * Q8_K + k) / 4] |=
                (uint8_t)(((unsigned)q8x2_value(o, k) & 3u) << ((k & 3u) * 2u));
#endif

    Tensor2D_Q8 w_ref = {.shape = {Q8_N, Q8_K}, .data = (qbyte *)W2_ref,
                         .scale = 1.0f, .wq = 2};
    Tensor2D_Q8 w_acc = {.shape = {Q8_N, Q8_K}, .data = (qbyte *)W2_acc,
                         .scale = 1.0f, .wq = 2};
    Tensor2D_Q8 x = {.shape = {Q8_M, Q8_K}, .data = A, .scale = 1.0f, .wq = 8};

    O2[Q8_OUTPUTS] = (int32_t)Q8_GUARD;
    O2_ref[Q8_OUTPUTS] = (int32_t)Q8_GUARD;

#ifdef Q8_CBO
    q8_cbo_op(A, sizeof(A), 1);
    q8_cbo_op(W2_acc, sizeof(W2_acc), 1);
    q8_cbo_op(O2, (size_t)Q8_OUTPUTS * sizeof(O2[0]), 1);
#endif
#ifdef Q8_FENCE
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
    const uint32_t x2_start = q8_timer();
    MiCo_Q8x2_MatMul(O2, &x, &w_acc);
    const uint32_t x2_cycles = q8_timer() - x2_start;
#ifdef Q8_CBO
    q8_cbo_op(O2, (size_t)Q8_OUTPUTS * sizeof(O2[0]), 1);
#endif
#ifdef Q8_FENCE
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif

    const uint32_t x2r_start = q8_timer();
    MiCo_Q8x2_MatMul_Ref(O2_ref, &x, &w_ref);
    const uint32_t x2r_cycles = q8_timer() - x2r_start;

    unsigned bad = 0;
    /* Alternative to in-kernel unpacking: expand W2 to INT8 once (offline or
     * at init) and run the ordinary INT8 kernel. No packed-data instruction is
     * needed at run time; the cost is 4x weight memory. */
    const uint32_t exp_start = q8_timer();
    for (size_t o = 0; o < Q8_N; ++o)
        for (size_t k = 0; k < Q8_K; ++k)
            W2_exp[o * Q8_K + k] = (int8_t)q8x2_value(o, k);
    const uint32_t exp_cycles = q8_timer() - exp_start;
    Tensor2D_Q8 w_exp = {.shape = {Q8_N, Q8_K}, .data = W2_exp,
                         .scale = 1.0f, .wq = 8};
    O2_exp[Q8_OUTPUTS] = (int32_t)Q8_GUARD;
#ifdef Q8_CBO
    q8_cbo_op(W2_exp, sizeof(W2_exp), 1);
    q8_cbo_op(O2_exp, (size_t)Q8_OUTPUTS * sizeof(O2_exp[0]), 1);
#endif
#ifdef Q8_FENCE
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
    const uint32_t x2e_start = q8_timer();
    MiCo_Q8_MatMul(O2_exp, &x, &w_exp);
    const uint32_t x2e_cycles = q8_timer() - x2e_start;
#ifdef Q8_CBO
    q8_cbo_op(O2_exp, (size_t)Q8_OUTPUTS * sizeof(O2_exp[0]), 1);
#endif
#ifdef Q8_FENCE
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
    static int32_t O2_eref[Q8_OUTPUTS + 1] Q8_ONCHIP;
    MiCo_Q8_MatMul_Ref(O2_eref, &x, &w_exp);
    unsigned exp_vs_scalar = 0, exp_vs_packed = 0;
    for (size_t i = 0; i < Q8_OUTPUTS; ++i) {
        if (O2_exp[i] != O2_eref[i]) ++exp_vs_scalar;
        if (O2_exp[i] != O2_ref[i]) ++exp_vs_packed;
    }
    printf("Q8X2_EXPANDED_CHECK vs_scalar_failures=%u vs_packed_failures=%u\n",
           exp_vs_scalar, exp_vs_packed);
    bad += exp_vs_packed;


    for (size_t i = 0; i < Q8_OUTPUTS; ++i)
        if (O2[i] != O2_ref[i]) ++bad;
    if (O2[Q8_OUTPUTS] != (int32_t)Q8_GUARD) ++bad;
    if (O2_ref[Q8_OUTPUTS] != (int32_t)Q8_GUARD) ++bad;

    printf("Q8X2_SINGLE_K_REF M=%u K=%u N=%u cycles=%lu\n",
           (unsigned)Q8_M, (unsigned)Q8_K, (unsigned)Q8_N,
           (unsigned long)x2r_cycles);
    printf("Q8X2_EXPAND_COST cycles=%lu bytes=%u\n",
           (unsigned long)exp_cycles, (unsigned)sizeof(W2_exp));
    printf("Q8X2_EXPANDED M=%u K=%u N=%u cycles=%lu failures=%u\n",
           (unsigned)Q8_M, (unsigned)Q8_K, (unsigned)Q8_N,
           (unsigned long)x2e_cycles, bad);
    printf("Q8X2_SINGLE_K M=%u K=%u N=%u cycles=%lu failures=%u\n",
           (unsigned)Q8_M, (unsigned)Q8_K, (unsigned)Q8_N,
           (unsigned long)x2_cycles, bad);
    return bad;
}

int main(void) {
#if defined(MICO_RVV)
    /* Vicuna2 starts with the vector state disabled; enable it once, before
     * the kernel's first vector instruction. Generic CSRs, no intrinsics. */
    const uintptr_t vs_mask = (uintptr_t)3u << 9;
    const uintptr_t vs_on = (uintptr_t)1u << 9;
    __asm__ volatile("csrc mstatus, %0\n\tcsrs mstatus, %1\n\tcsrw vstart, zero"
                     :: "r"(vs_mask), "r"(vs_on) : "memory");
#endif

    fill_inputs();

#if Q8_PACKED_WEIGHTS
    {
        const size_t expected = Q8_PACKED_SIZE_FN(Q8_N, Q8_K, 8);
        if (expected != sizeof(packed_W)) {
            printf("Q8_SINGLE_K SETUP_MISMATCH packed_bytes=%u expected=%u\n",
                   (unsigned)sizeof(packed_W), (unsigned)expected);
            printf("Q8_SINGLE_K FAIL\n");
            return 1;
        }
    }
    q8_pack_weights();
#endif

    Tensor2D_Q8 x = {.shape = {Q8_M, Q8_K}, .data = A, .scale = 1.0f, .wq = 8};
#if Q8_PACKED_WEIGHTS
    Tensor2D_Q8 w = {.shape = {Q8_N, Q8_K}, .data = (qbyte *)packed_W,
                     .scale = 1.0f, .wq = 8};
#else
    Tensor2D_Q8 w = {.shape = {Q8_N, Q8_K}, .data = W, .scale = 1.0f, .wq = 8};
#endif

    O[Q8_OUTPUTS] = (int32_t)Q8_GUARD;

#ifdef Q8_CBO
    /* Push the CPU-written inputs out to memory before the vector unit reads them. */
    q8_cbo_op(A, sizeof(A), 1);
#if Q8_PACKED_WEIGHTS
    q8_cbo_op(packed_W, sizeof(packed_W), 1);
#else
    q8_cbo_op(W, sizeof(W), 1);
#endif
    /* Also drop stale (dirty) zero lines of O before the unit writes it. */
    q8_cbo_op(O, (size_t)Q8_OUTPUTS * sizeof(O[0]), 1);
#endif

    /* The only timed region: one whole-API call.
     * With cached CPU SoCs the vector unit reaches memory as a separate bus
     * master, so the input buffers must be visible to it and its output must be
     * visible back. Q8_FENCE=1 brackets the call with a full fence and keeps the
     * fences outside the timed window. */
#ifdef Q8_FENCE
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
    const uint32_t start = q8_timer();
    MiCo_Q8_MatMul(O, &x, &w);
    const uint32_t cycles = q8_timer() - start;
#ifdef Q8_CBO
    /* Drop the CPU's stale copies of O; the vector unit wrote the real values. */
    q8_cbo_op(O, (size_t)Q8_OUTPUTS * sizeof(O[0]), 1);
#endif
#ifdef Q8_FENCE
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif

    /* Same shape through the scalar reference on the same CPU, for a baseline
     * that is independent of the accelerator. */
    O_ref[Q8_OUTPUTS] = (int32_t)Q8_GUARD;
    const uint32_t ref_start = q8_timer();
    Tensor2D_Q8 w_raw = {.shape = {Q8_N, Q8_K}, .data = W, .scale = 1.0f, .wq = 8};
    MiCo_Q8_MatMul_Ref(O_ref, &x, &w_raw);
    const uint32_t ref_cycles = q8_timer() - ref_start;
    uint32_t ref_checksum = 2166136261u;
    for (size_t i = 0; i < Q8_OUTPUTS; ++i)
        ref_checksum = (ref_checksum ^ (uint32_t)O_ref[i]) * 16777619u;
    printf("Q8_SINGLE_K_REF M=%u K=%u N=%u cycles=%lu checksum=%08lx\n",
           (unsigned)Q8_M, (unsigned)Q8_K, (unsigned)Q8_N,
           (unsigned long)ref_cycles, (unsigned long)ref_checksum);

    uint32_t failures = 0;
    uint32_t checksum = 2166136261u; /* FNV-1a over the INT32 results */
    for (size_t i = 0; i < Q8_OUTPUTS; ++i)
        checksum = (checksum ^ (uint32_t)O[i]) * 16777619u;

    for (size_t r = 0; r < Q8_M; ++r) {
        for (size_t n = 0; n < Q8_N; ++n) {
            int64_t sum = 0;
            for (size_t k = 0; k < Q8_K; ++k)
                sum += (int32_t)A[r * Q8_K + k] * (int32_t)W[n * Q8_K + k];
            if (sum < INT32_MIN || sum > INT32_MAX) {
                ++failures;
                continue;
            }
            if (O[r * Q8_N + n] != (int32_t)sum) ++failures;
        }
    }
    if (O[Q8_OUTPUTS] != (int32_t)Q8_GUARD) ++failures;

    printf("Q8_SINGLE_K M=%u K=%u N=%u cycles=%u checksum=%08x failures=%u\n",
           (unsigned)Q8_M, (unsigned)Q8_K, (unsigned)Q8_N,
           (unsigned)cycles, (unsigned)checksum, (unsigned)failures);
    if (failures) {
        printf("Q8_SINGLE_K FAIL\n");
        return 1;
    }
    printf("Q8_SINGLE_K PASS\n");

    const unsigned x2_failures = run_q8x2();
    printf("Q8X2_SINGLE_K %s\n", x2_failures ? "FAIL" : "PASS");
    return x2_failures ? 1 : 0;
}
