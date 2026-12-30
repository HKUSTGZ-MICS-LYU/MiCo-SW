// Isolated 128-element CQ group experiment. No change to production ROW.
// A8 input is fixed; only the weights have been split into planes offline.
#define NEEDLE_CACT_BLOB_DEFINED 1
#define NEEDLE_NO_MAIN 1
#define NEEDLE_NO_TOKENIZER 1
#include "../needle.c"
#include "mico_qnn.h"

typedef struct {
    int bits;
    uint16_t norm;
    float scale, ref;
    int8_t q[128];
    uint8_t packed[64];
    _Alignas(64) int8_t planes[15 * 16];
    float book[16], coeff[16];
    int32_t dots[30];
} PlaneCase;
#include "cq_fixture.h"

static inline unsigned stamp(void) {
    unsigned t;
    __asm__ volatile("csrr %0, 0xc00" : "=r"(t) :: "memory");
    return t;
}

// A memory clobber alone does not order pure register operations. Make the
// final scale and multiply a compiler dependency of the closing timestamp.
static inline unsigned finish(float result) {
    unsigned t;
    __asm__ volatile("csrr %0, 0xc00" : "=r"(t) : "f"(result) : "memory");
    return t;
}

static int transform(int8_t *bytes, const int8_t *q) {
    // Integer H is symmetric. |Hq| <= 128*127, so two signed bytes suffice.
    int u[128], dc = 0;
    for (int i = 0; i < 128; ++i) u[i] = q[i];
    for (int h = 1; h < 128; h *= 2) {
        for (int i = 0; i < 128; i += 2*h) {
            for (int j = i; j < i+h; ++j) {
                int a = u[j], b = u[j+h];
                u[j] = a+b;
                u[j+h] = a-b;
            }
        }
    }
    for (int i = 0; i < 128; ++i) {
        dc += u[i];
        bytes[i] = ((u[i]+128) & 255) - 128;
        bytes[i+128] = (u[i] - bytes[i]) / 256;
    }
    return dc;
}

static int check(PlaneCase *c) {
    enum { RUNS = 5 };
    int m = (1 << c->bits) - 1;
    _Alignas(64) int8_t bytes[256];
    int32_t got[30], ref[30];
    float weight[128];
    Tensor2D_Q8 x = {{2, 128}, bytes, 1, 8}, w = {{m, 128}, c->planes, 1, 1};
    NeedleCq original = {.packed = c->packed, .norms = &c->norm, .codebook = c->book,
        .out = 1, .in = 128, .in_pad = 128, .group = 128, .bits = c->bits,
        .norms_per_row = 1, .packed_row_bytes = 16*c->bits};
    unsigned row[RUNS], plane[RUNS], mm[RUNS];
    for (int t = -1; t < RUNS; ++t) {
        unsigned a = stamp();
        needle_cq_row_dequant(weight, &original, 0);
        float y0 = 0;
        for (int i = 0; i < 128; ++i) y0 += (c->q[i] * c->scale) * weight[i];
        unsigned b = finish(y0);
        int dc = transform(bytes, c->q);
        unsigned start = stamp();
        MiCo_Q8x1_MatMul(got, &x, &w);
        unsigned end = stamp();
        float y = c->coeff[0] * dc;
        for (int j = 0; j < m; ++j) y += c->coeff[j+1] * (got[j] + 256*got[m+j]);
        y *= c->scale * needle_f16_to_f32(c->norm) / sqrtf(128.f);
        unsigned done = finish(y);
        if (t >= 0) {
            row[t] = b-a;
            plane[t] = done-b;
            mm[t] = end-start;
        }
        MiCo_Q8x1_MatMul_Ref(ref, &x, &w);
        for (int j = 0; j < 2*m; ++j)
            if (got[j] != ref[j] || got[j] != c->dots[j]) return 1;
        float tol = 2e-7f + 2e-6f*fabsf(c->ref);
        if (!isfinite(y) || !isfinite(y0) || fabsf(y-c->ref) > tol || fabsf(y0-c->ref) > tol) return 2;
    }
    printf("CQ%d_PASS dots=%d\n", c->bits, 2*m);
    for (int t = 0; t < RUNS; ++t)
        printf("CQ%d row=%u plane=%u matmul=%u\n", c->bits, row[t], plane[t], mm[t]);
    return 0;
}

int main(void) {
    int result = check(&cq2);
    return result ? result : check(&cq4);
}
