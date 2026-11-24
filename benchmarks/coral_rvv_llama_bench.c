/* Actual six-layer 3.804M checkpoint forward, NOT the synthetic perf estimate.
 * Default file is INT2 W2A8 (contains -2), not a trained ternary checkpoint.
 * The original loader/forward are reused; tokenizer/sampling are not timed.
 */
#define LLAMA_BENCH_QUIET 1
#ifndef LLAMA_BENCH_FULL_INIT
#define LLAMA_BENCH_LAZY_INIT 1
#endif
#define main llama_demo_main
#include "../llama2.c"
#undef main
#include "mico_qnn.h"
#include <stdint.h>
#include "../tests/coral_rvv_bench_trap.h"

#ifndef LLAMA_BENCH_STEPS
#define LLAMA_BENCH_STEPS 2
#endif
#ifdef LLAMA_BENCH_VERIFY
#include "llama_rvv_golden.h"
#endif
#ifdef MICO_RVV_PROFILE
extern uint32_t mico_rvv_q8_calls, mico_rvv_q8x2_calls;
#endif

static uint32_t float_bits(float value) {
    union { float f; uint32_t u; } cast = { .f = value };
    return cast.u;
}
static float bits_float(uint32_t value) {
    union { float f; uint32_t u; } cast = { .u = value };
    return cast.f;
}
static int finite_float(float value) {
    return (float_bits(value) & 0x7f800000u) != 0x7f800000u;
}
static uint32_t benchmark_clock(void) {
#ifdef RISCV_VEXII
    uint32_t value;
    asm volatile("rdcycle %0" : "=r"(value) :: "memory");
    return value;
#else
    return (uint32_t)MiCo_time();
#endif
}

/* Real layer-0 WQ and whole LM head, checked before timed inference. */
static unsigned verify_model_kernels(const Transformer *t) {
    int8_t activation[256];
    int32_t output[4096];
    for (unsigned k = 0; k < 256; ++k)
        activation[k] = (int8_t)((int)((k * 37u) & 255u) - 128);
    const Tensor2D_Q8 x = { .shape = {1, 256}, .data = activation, .scale = 1.0f, .wq = 8 };
    const Tensor2D_Q8 *weights[2] = { &t->weights.wq[0], &t->weights.wcls };
    unsigned checks = 0, failures = 0;
    for (unsigned test = 0; test < 2; ++test) {
        Tensor2D_Q8 sample_weight = *weights[test];
#ifdef RISCV_VEXII
        /* Whole host oracle covers 4352 outputs; target samples 32 real rows
           per kernel and verifies every full-model logit separately. */
        sample_weight.shape[0] = 32;
#endif
        const Tensor2D_Q8 *w = &sample_weight;
        if (test == 0) MiCo_Q8x2_MatMul(output, &x, w);
        else MiCo_Q8_MatMul(output, &x, w);
        for (size_t j = 0; j < w->shape[0]; ++j) {
            int64_t reference = 0;
            for (unsigned k = 0; k < 256; ++k) {
                int weight;
                if (test == 0) {
                    const unsigned code = ((uint8_t)w->data[j * 64u + k / 4u] >> (2u * (k % 4u))) & 3u;
                    weight = code < 2u ? (int)code : (int)code - 4;
                } else weight = (int8_t)w->data[j * 256u + k];
                reference += (int64_t)activation[k] * weight;
            }
            if ((int64_t)output[j] != reference) {
                if (!failures) printf("LLAMA_KERNEL_MISMATCH test=%u index=%u got=%d expected=%d\n",
                    test, (unsigned)j, output[j], (int)reference);
                ++failures;
            }
            ++checks;
        }
    }
    printf("LLAMA_KERNEL_CHECK checks=%u failures=%u\n", checks, failures);
    return failures;
}

int main(void) {
    coral_rvv_install_trap();
#if defined(RISCV_VEXII) && defined(MICO_RVV)
    /* CRT owns FS; this controlled bare-metal program owns the vector state. */
    asm volatile("li t0, 0x600; csrs mstatus, t0; csrw vstart, zero; csrw vcsr, zero" ::: "t0", "memory");
#endif
#ifdef RISCV_VEXII
    printf("LLAMA_BENCH_CLOCK unit=rdcycle\n");
#else
    printf("LLAMA_BENCH_CLOCK unit=host_cpu_microseconds numerical_oracle_only=1\n");
#endif
    printf("LLAMA_BENCH_BEGIN precision=INT2_W2A8 attention=FP32 steps=%u\n", (unsigned)LLAMA_BENCH_STEPS);
    Transformer transformer = {0};
    const uint32_t init_start = benchmark_clock();
#ifdef LLAMA_BENCH_FULL_INIT
    build_transformer(&transformer);
#else
    read_checkpoint(&transformer.config, &transformer.weights, &transformer.qscheme);
#endif
    const Config *p = &transformer.config;
    if (p->dim != 256 || p->hidden_dim != 256 || p->n_layers != 6 || p->n_heads != 8 ||
        p->n_kv_heads != 8 || p->vocab_size != 4096 || p->seq_len != 256 ||
        LLAMA_BENCH_STEPS < 1 || LLAMA_BENCH_STEPS > p->seq_len) {
        printf("LLAMA_BENCH FAIL reason=unexpected_model_config\n");
        return 1;
    }
    qtype *schemes[7] = {transformer.qscheme.wq_qtype, transformer.qscheme.wk_qtype,
        transformer.qscheme.wv_qtype, transformer.qscheme.wo_qtype, transformer.qscheme.w1_qtype,
        transformer.qscheme.w2_qtype, transformer.qscheme.w3_qtype};
    for (unsigned op = 0; op < 7; ++op) for (unsigned l = 0; l < 6; ++l)
        if (schemes[op][2*l] != 2 || schemes[op][2*l+1] != 8) {
            printf("LLAMA_BENCH FAIL reason=unexpected_quant_scheme\n"); return 1;
        }
#ifndef LLAMA_BENCH_FULL_INIT
    /* Checkpoint stays unchanged. Allocation and forward share this runtime
       stride; no attention access can exceed the requested positions. */
    transformer.config.seq_len = LLAMA_BENCH_STEPS;
    malloc_run_state(&transformer.state, &transformer.config);
#endif
    const uint32_t init_cycles = benchmark_clock() - init_start;
    printf("LLAMA_MODEL params=3804416 layers=6 dim=256 hidden=256 vocab=4096 checkpoint_seq=256 runtime_seq=%u init_ticks=%u\n",
        (unsigned)p->seq_len, init_cycles);
#ifdef LLAMA_BENCH_VERIFY
    if (LLAMA_GOLDEN_STEPS != LLAMA_BENCH_STEPS) return 1;
#endif
    unsigned failures = verify_model_kernels(&transformer);
    if (failures) { printf("LLAMA_BENCH FAIL reason=integer_kernel\n"); return 1; }
    int token = 1; /* BOS. Subsequent steps use actual greedy model outputs. */
    unsigned long long total_cycles = 0;
    for (unsigned pos = 0; pos < LLAMA_BENCH_STEPS; ++pos) {
#ifdef MICO_RVV_PROFILE
        const uint32_t q2_before = mico_rvv_q8x2_calls, q8_before = mico_rvv_q8_calls;
#endif
        printf("LLAMA_STEP_BEGIN pos=%u token=%d\n", pos, token);
#ifdef LLAMA_BENCH_LAZY_INIT
        for (unsigned i = 0; i < 256; ++i) {
            const int8_t value = ((int8_t *)transformer.weights.wcls.data)[(unsigned)token * 256u + i];
            transformer.weights.token_embedding_table[(unsigned)token * 256u + i] = value * transformer.weights.wcls.scale;
        }
#endif
        const uint32_t start = benchmark_clock();
        float *logits = forward(&transformer, token, (int)pos);
        const uint32_t cycles = benchmark_clock() - start;
        total_cycles += cycles;
        unsigned top1 = 0, nonfinite = 0, mismatches = 0;
        uint32_t hash = 2166136261u;
        float max_error = 0.0f, sum = 0.0f, sumsq = 0.0f;
        for (unsigned i = 0; i < 4096; ++i) {
            const float value = logits[i];
            if (!finite_float(value)) ++nonfinite;
            if (value > logits[top1]) top1 = i;
            sum += value; sumsq += value * value;
            hash = (hash ^ float_bits(value)) * 16777619u;
#ifdef LLAMA_BENCH_DUMP_LOGITS
            printf("LLAMA_LOGIT pos=%u index=%u bits=%08x\n", pos, i, float_bits(value));
#endif
#ifdef LLAMA_BENCH_VERIFY
            const float ref = bits_float(llama_golden_logits[pos][i]);
            const float error = fabsf(value - ref);
            if (error > max_error) max_error = error;
            if (!finite_float(ref) || error > 0.002f + 0.0002f * fabsf(ref)) ++mismatches;
#endif
        }
#ifdef LLAMA_BENCH_VERIFY
        if (token != (int)llama_golden_input[pos] || top1 != llama_golden_top1[pos]) ++mismatches;
#endif
        if (nonfinite || !finite_float(sumsq) || sumsq <= 0.0f) ++failures;
        failures += mismatches;
#ifdef MICO_RVV_PROFILE
        const uint32_t q2_calls = mico_rvv_q8x2_calls - q2_before;
        const uint32_t q8_calls = mico_rvv_q8_calls - q8_before;
        if (q2_calls != 42 || q8_calls != 1) ++failures;
#else
        const uint32_t q2_calls = 0, q8_calls = 0;
#endif
        printf("LLAMA_STEP pos=%u token=%d cycles=%u top1=%u hash=%08x nonfinite=%u mismatches=%u max_error_bits=%08x sum_bits=%08x sumsq_bits=%08x rvv_q2_calls=%u rvv_q8_calls=%u\n",
            pos, token, cycles, top1, hash, nonfinite, mismatches, float_bits(max_error),
            float_bits(sum), float_bits(sumsq), q2_calls, q8_calls);
        printf("LLAMA_PROFILE pos=%u qmatmul=%lu quant=%lu attention=%lu softmax=%lu rmsnorm=%lu rope=%lu\n",
            pos, (unsigned long)QMATMUL_TIMER, (unsigned long)QUANT_TIMER,
            (unsigned long)ATTENTION_TIMER, (unsigned long)SOFTMAX_TIMER,
            (unsigned long)RMSNORM_TIMER, (unsigned long)ROPE_TIMER);
        token = (int)top1;
    }
    printf("LLAMA_BENCH %s steps=%u total_cycles=%llu failures=%u\n", failures ? "FAIL" : "PASS",
        (unsigned)LLAMA_BENCH_STEPS, total_cycles, failures);
    free_transformer(&transformer);
    return failures ? 1 : 0;
}
