// Same SoC and input for both backends. Time only calls and their loop,
// including the CFU setup/fence, not the reference, checks or UART.
#include "sim_stdlib.h"
#include "mico_qnn.h"

enum { K = 48, N = 32, TRIALS = 5 };
static _Alignas(64) int8_t query[K + 8], keys[N * K];
static int32_t got[N], want[N];

static inline unsigned tick(void) {
    unsigned t;
    __asm__ volatile("csrr %0, 0xc00" : "=r"(t) :: "memory");
    return t;
}

static int check(int batch) {
    Tensor2D_Q8 x = {{1, K}, query, 1, 8}, w = {{N, K}, keys, 1, 8};
    unsigned times[TRIALS];
    MiCo_Q8_MatMul_Ref(want, &x, &w);
    w.shape[0] = batch;
    for (int t = -1; t < TRIALS; ++t) {
        // One warmup. Poison every lane before each run to catch missing stores.
        for (int j = 0; j < N; ++j) got[j] = ~want[j];
        unsigned start = tick();
        for (int j = 0; j < N; j += batch) {
            w.data = keys + j * K;
            MiCo_Q8_MatMul(got + j, &x, &w);
        }
        unsigned elapsed = tick() - start;
        for (int j = 0; j < N; ++j) {
            if (got[j] != want[j]) {
                printf("QK_FAIL batch=%d trial=%d row=%d got=%d ref=%d\n", batch, t, j, got[j], want[j]);
                return 1;
            }
        }
        if (t >= 0) times[t] = elapsed;
    }
    printf("QK_CHECK K=%d rows=%d batch=%d ref0=%d cycles", K, N, batch, want[0]);
    for (int t = 0; t < TRIALS; ++t) printf(" %u", times[t]);
    putchar('\n');
    return 0;
}

int main(void) {
    for (int i = 0; i < K + 8; ++i) query[i] = (i * 37 % 256) - 128;
    for (int i = 0; i < N * K; ++i) keys[i] = 127 - ((i * 19 + i / K) % 256);
    // Cactus currently calls once per key. A contiguous batch is a separate
    // microbenchmark, not the strided layout of the deployed cross KV.
    if (check(1) || check(N)) return 1;
    // Word-aligned but not beat-aligned: scalar fallback for the CFU only.
    Tensor2D_Q8 x = {{1, K}, query + 4, 1, 8}, w = {{1, K}, keys, 1, 8};
    MiCo_Q8_MatMul_Ref(want, &x, &w);
    MiCo_Q8_MatMul(got, &x, &w);
    if (got[0] != want[0]) return 2;
    printf("QK_PASS unaligned=%d\n", got[0]);
    return 0;
}
