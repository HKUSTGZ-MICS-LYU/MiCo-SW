/* Experimental Vicuna2 integration gate, NOT complete Zve32x conformance.
 * Plain-C entry: no riscv_vector.h and no automatic vectorization. Enable VS
 * before the first vector instruction, then call the production OPT='rvv ref'
 * Q8 kernel. The independent INT64 oracle uses logical signed values, not Ref.
 * Default layout: X[M,K], raw signed INT8 W[N,K], INT32 O[M,N].
 * VICUNA2_BENCHMARK adds the two maintained API benchmark shapes and a long K.
 */
#include "mico_qnn.h"
#include "sim_stdlib.h"
#include <limits.h>
#include <stdint.h>

#if !defined(MICO_RVV_BACKEND_VICUNA2) || !defined(MICO_RVV_PROFILE) || !defined(REF)
#error "Use TARGET=vexii_soc OPT='rvv ref' RVV_BACKEND=vicuna2 and MICO_RVV_PROFILE"
#endif
#if !defined(MICO_RVV_HAS_REDUCTION) || !MICO_RVV_HAS_REDUCTION
#error "Vicuna2 Q8 gate requires hardware reductions"
#endif
#if !defined(__riscv_zve32x) || !defined(MICO_RVV_Q8_EEW_EQ_SEW) || !MICO_RVV_Q8_EEW_EQ_SEW
#error "Keep Zve32x compiler macros and conservative EEW==SEW loads enabled"
#endif
#ifdef USE_ALT_LAYOUT
#error "This gate validates default W[N,K], not alternate layout"
#endif
#ifndef VICUNA2_EXPECT_VLEN
#define VICUNA2_EXPECT_VLEN 128
#endif
#ifndef VICUNA2_LONG_K
#define VICUNA2_LONG_K 1024
#endif
#ifndef VICUNA2_BENCHMARK
#define VICUNA2_BENCHMARK 0
#endif

enum {
    MAX_M = 8, MAX_N = 8, MAX_OUTPUT = MAX_M * MAX_N,
    BOUNDARY_K = 2 * (VICUNA2_EXPECT_VLEN / 8) + 1,
    BASE_K = VICUNA2_LONG_K > 257 ? VICUNA2_LONG_K : 257,
    MAX_K = BASE_K > BOUNDARY_K ? BASE_K : BOUNDARY_K,
    GUARD_BYTES = 16, OUTPUT_WORDS = MAX_OUTPUT + 2,
    SMOKE_CASES = 12, REPEATS = 2, BENCH_CASES = VICUNA2_BENCHMARK ? 3 : 0
};
#define ONCHIP __attribute__((section(".onchip"), aligned(64)))
static int8_t x_storage[MAX_M * MAX_K + 2 * GUARD_BYTES] ONCHIP;
static int8_t w_storage[MAX_N * MAX_K + 2 * GUARD_BYTES] ONCHIP;
static int32_t output[OUTPUT_WORDS] ONCHIP;
static int32_t ref_output[OUTPUT_WORDS] ONCHIP;
extern uint32_t mico_rvv_q8_calls;
static uint32_t calls, checks, failures;

static void text(const char *s) { while (*s) putchar(*s++); }
static void number(uint32_t n) {
    char digits[10]; unsigned count = 0;
    do { digits[count++] = (char)('0' + n % 10u); n /= 10u; } while (n);
    while (count) putchar(digits[--count]);
}
static void field(const char *name, uint32_t value) { text(name); number(value); }
static void __attribute__((interrupt("machine"), aligned(4))) trap(void) {
    uintptr_t cause, pc, value;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    __asm__ volatile("csrr %0, mepc" : "=r"(pc));
    __asm__ volatile("csrr %0, mtval" : "=r"(value));
    field("VICUNA2_Q8_TRAP mcause=", (uint32_t)cause);
    field(" mepc=", (uint32_t)pc); field(" mtval=", (uint32_t)value);
    putchar('\n'); exit(1);
}
static uint32_t cycle(void) {
    uint32_t value;
    __asm__ volatile("rdcycle %0" : "=r"(value) :: "memory");
    return value;
}

/* Two epochs change both input operands, including repeated identical shapes.
 * Pattern 1 starts at all -128; pattern 2 starts at all +127. */
static int8_t sample(uint32_t row, uint32_t k, unsigned operand,
                     unsigned pattern, unsigned epoch) {
    static const int8_t edge[] = {-128, 127, -127, 126, 0, 1, -1, 64, -64};
    if (pattern == 1) return epoch == 0 ? -128 : 127;
    if (pattern == 2) return epoch == 0 ? 127 : -128;
    return edge[(row * 7u + k * (operand ? 3u : 5u) + k / 3u +
                 operand * 2u + epoch * (operand ? 4u : 1u)) % 9u];
}
static int32_t guard(unsigned epoch, uint32_t at) {
    return (int32_t)(0x5a3c0000u ^ (epoch * 0x00010101u) ^ (at * 0x1021u));
}
static void prepare_input(int8_t *storage, uint32_t rows, uint32_t k,
                          unsigned operand, unsigned pattern, unsigned epoch) {
    const uint32_t count = rows * k;
    for (uint32_t i = 0; i < GUARD_BYTES; ++i) {
        storage[i] = (int8_t)0xa5;
        storage[GUARD_BYTES + count + i] = (int8_t)0x5a;
    }
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < k; ++c)
            storage[GUARD_BYTES + r * k + c] = sample(r, c, operand, pattern, epoch);
}
static void check_input(const int8_t *storage, uint32_t rows, uint32_t k,
                        unsigned operand, unsigned pattern, unsigned epoch) {
    const uint32_t count = rows * k;
    for (uint32_t i = 0; i < GUARD_BYTES; ++i) {
        checks += 2;
        failures += storage[i] != (int8_t)0xa5;
        failures += storage[GUARD_BYTES + count + i] != (int8_t)0x5a;
    }
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < k; ++c) {
            ++checks;
            failures += storage[GUARD_BYTES + r * k + c] !=
                        sample(r, c, operand, pattern, epoch);
        }
}
static void check_output(const int32_t *values, const int32_t *expected,
                         uint32_t count, unsigned epoch, const char *path,
                         uint32_t case_id) {
    /* Per-path/case/epoch budget: earlier failures must not silence the next
     * shape or hide whether the production RVV path or scalar Ref failed. */
    unsigned printed = 0;
    for (uint32_t i = 0; i < OUTPUT_WORDS; ++i) {
        const int32_t want = i >= 1 && i <= count ? expected[i - 1] : guard(epoch, i);
        ++checks;
        if (values[i] != want) {
            if (printed < 4) {
                text("VICUNA2_Q8_MISMATCH path="); text(path);
                field(" case=", case_id); field(" epoch=", epoch);
                field(" word=", i); field(" got_bits=", (uint32_t)values[i]);
                field(" expected_bits=", (uint32_t)want); putchar('\n');
                ++printed;
            }
            ++failures;
        }
    }
}
static void run_case(const char *name, uint32_t id, uint32_t m, uint32_t k,
                     uint32_t n, unsigned pattern, unsigned timed) {
    if (m > MAX_M || n > MAX_N || k > MAX_K) {
        text("VICUNA2_Q8_FAIL capacity\n"); ++failures; return;
    }
    Tensor2D_Q8 x = {.shape = {m, k}, .data = x_storage + GUARD_BYTES, .scale = 1.0f, .wq = 8};
    Tensor2D_Q8 w = {.shape = {n, k}, .data = w_storage + GUARD_BYTES, .scale = 1.0f, .wq = 8};
    for (unsigned epoch = 0; epoch < REPEATS; ++epoch) {
        const uint32_t before = failures;
        int32_t expected[MAX_OUTPUT];
        prepare_input(x_storage, m, k, 0, pattern, epoch);
        prepare_input(w_storage, n, k, 1, pattern, epoch);
        for (uint32_t r = 0; r < m; ++r)
            for (uint32_t o = 0; o < n; ++o) {
                int64_t sum = 0;
                for (uint32_t c = 0; c < k; ++c)
                    sum += (int64_t)sample(r, c, 0, pattern, epoch) *
                           (int64_t)sample(o, c, 1, pattern, epoch);
                ++checks;
                if (sum < INT32_MIN || sum > INT32_MAX) {
                    text("VICUNA2_Q8_FAIL oracle_overflow\n"); ++failures; return;
                }
                expected[r * n + o] = (int32_t)sum;
            }
        for (uint32_t i = 0; i < OUTPUT_WORDS; ++i)
            output[i] = ref_output[i] = guard(epoch, i);
        uint32_t rvv_cycles = 0, ref_cycles = 0, start;
        /* Same first/repeat order as the maintained API benchmark. No UART,
         * initialization, oracle or output checks are inside timed calls. */
        if (timed && epoch == 0) {
            start = cycle(); MiCo_Q8_MatMul_Ref(ref_output + 1, &x, &w);
            ref_cycles = cycle() - start;
        }
        start = cycle(); MiCo_Q8_MatMul(output + 1, &x, &w);
        rvv_cycles = cycle() - start;
        ++calls;
        if (!timed || epoch != 0) {
            start = cycle(); MiCo_Q8_MatMul_Ref(ref_output + 1, &x, &w);
            ref_cycles = cycle() - start;
        }
        /* Ref is another implementation under test, never the oracle. Retain
         * it in smoke ELFs as well as benchmark ELFs for disassembly auditing. */
        check_output(output, expected, m * n, epoch, "rvv", id);
        check_output(ref_output, expected, m * n, epoch, "ref", id);
        check_input(x_storage, m, k, 0, pattern, epoch);
        check_input(w_storage, n, k, 1, pattern, epoch);
        field(timed ? "VICUNA2_Q8_BENCH case=" : "VICUNA2_Q8_CASE case=", id);
        field(" epoch=", epoch); field(" M=", m); field(" K=", k); field(" N=", n);
        if (timed) {
            field(" macs=", m * k * n);
            field(" rvv_api_cycles=", rvv_cycles); field(" ref_api_cycles=", ref_cycles);
        }
        field(" failures=", failures - before); text(" name="); text(name); putchar('\n');
    }
}

int main(void) {
    __asm__ volatile("csrw mtvec, %0" :: "r"((uintptr_t)trap) : "memory");
    const uintptr_t vs_mask = (uintptr_t)3u << 9, vs_initial = (uintptr_t)1u << 9;
    __asm__ volatile("csrc mstatus, %0\n\tcsrs mstatus, %1\n\tcsrw vstart, zero"
                     :: "r"(vs_mask), "r"(vs_initial) : "memory");
    uintptr_t vlenb, vlmax;
    __asm__ volatile("csrr %0, vlenb" : "=r"(vlenb));
    __asm__ volatile("vsetvli %0, zero, e8, m1, ta, ma" : "=r"(vlmax) :: "memory");
    field("VICUNA2_Q8_CONFIG vlenb=", (uint32_t)vlenb);
    field(" vlmax=", (uint32_t)vlmax); field(" benchmark=", VICUNA2_BENCHMARK);
    field(" long_k=", VICUNA2_LONG_K);
    text(" layout=weights_NxK oracle=int64 eew_eq_sew=1 conformance=experimental\n");
    if (vlenb != VICUNA2_EXPECT_VLEN / 8u || vlmax != vlenb || vlmax == 0 ||
        2 * vlmax + 1 > MAX_K) {
        text("VICUNA2_Q8_FAIL vector_configuration\n"); return 1;
    }
    const uint32_t call_base = mico_rvv_q8_calls;
    run_case("small", 0, 1, 3, 5, 0, 0);
    run_case("small_positive", 1, 1, 31, 5, 2, 0);
    run_case("batch4_tail", 2, 2, 32, 7, 0, 0);
    run_case("Ktail_extreme", 3, 3, 257, 5, 1, 0);
    run_case("Kzero", 4, 2, 0, 5, 0, 0);
    run_case("Kone", 5, 3, 1, 5, 0, 0);
    run_case("VL_minus1", 6, 2, (uint32_t)vlmax - 1, 5, 0, 0);
    run_case("VL_exact", 7, 2, (uint32_t)vlmax, 5, 0, 0);
    run_case("VL_plus1", 8, 2, (uint32_t)vlmax + 1, 5, 0, 0);
    run_case("twoVL_minus1", 9, 2, 2 * (uint32_t)vlmax - 1, 7, 0, 0);
    run_case("twoVL_exact", 10, 2, 2 * (uint32_t)vlmax, 7, 0, 0);
    run_case("twoVL_plus1", 11, 2, 2 * (uint32_t)vlmax + 1, 7, 0, 0);
#if VICUNA2_BENCHMARK
    run_case("api_small", 0, 8, 8, 8, 0, 1);
    run_case("api_medium", 1, 8, 256, 8, 0, 1);
    run_case("api_long", 2, 8, VICUNA2_LONG_K, 8, 0, 1);
#endif
    const uint32_t profile_calls = mico_rvv_q8_calls - call_base;
    checks += 2;
    failures += calls != (SMOKE_CASES + BENCH_CASES) * REPEATS;
    failures += profile_calls != calls;
    text(failures ? "VICUNA2_Q8_SMOKE FAIL" : "VICUNA2_Q8_SMOKE PASS");
    field(" cases=", SMOKE_CASES); field(" repeats=", REPEATS); field(" benchmark_cases=", BENCH_CASES);
    field(" kernel_calls=", calls); field(" profile_calls=", profile_calls);
    field(" checks=", checks); field(" failures=", failures); putchar('\n');
    return failures ? 1 : 0;
}
