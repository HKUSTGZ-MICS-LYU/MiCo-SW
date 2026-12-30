/*
 * Cactus Quants matmul / FWHT / quantisation tests.
 *
 * Builds against the golden vectors in tests/data/cq_golden.h, which the Python
 * generator produces from synthetic matrices plus optional local Needle weights.
 * Run with OPT=ref so the scalar references exist:
 *
 *   make -C project TARGET=host MAIN=tests/cq_matmul_test BUILD=build/cq \
 *        OPT=ref EXTRA_CFLAGS='-Wall -Wextra' compile run-host
 */

#ifndef REF
#error "Build cq_matmul_test with OPT=ref to enable the scalar comparisons"
#endif

#include <stdio.h>
#include <string.h>

#include "nn.h"
#include "mico_cq.h"

#include "data/cq_golden.h"

static int g_checks = 0;
static int g_failures = 0;

static int expect_f32(const char *what, const float *got, const float *exp, size_t n,
                      double rtol, double atol) {
    double max_abs = 0.0, max_rel = 0.0;
    size_t worst = 0, bad = 0;
    for (size_t i = 0; i < n; i++) {
        const double g = (double)got[i];
        const double e = (double)exp[i];
        const double d = fabs(g - e);
        if (d > max_abs) { max_abs = d; worst = i; }
        if (fabs(e) > 0.0) {
            const double r = d / fabs(e);
            if (r > max_rel) max_rel = r;
        }
        if (!isfinite(g) || !isfinite(e) || d > atol + rtol * fabs(e)) bad++;
    }
    g_checks++;
    if (bad != 0) {
        g_failures++;
        printf("  FAIL %-32s max_abs=%.3e at %zu (got %.9g want %.9g) max_rel=%.3e bad=%zu/%zu\n",
               what, max_abs, worst, (double)got[worst], (double)exp[worst],
               max_rel, bad, n);
        return 0;
    }
    printf("  ok   %-32s max_abs=%.3e max_rel=%.3e n=%zu\n", what, max_abs, max_rel, n);
    return 1;
}

static int expect_i8(const char *what, const signed char *got, const signed char *exp, size_t n) {
    size_t bad = 0, worst = 0;
    for (size_t i = 0; i < n; i++) {
        if (got[i] != exp[i]) {
            if (bad == 0) worst = i;
            bad++;
        }
    }
    g_checks++;
    if (bad != 0) {
        g_failures++;
        printf("  FAIL %-32s %zu/%zu differ, first at %zu (got %d want %d)\n",
               what, bad, n, worst, (int)got[worst], (int)exp[worst]);
        return 0;
    }
    printf("  ok   %-32s exact (%zu values)\n", what, n);
    return 1;
}

/* Deterministic small input, no libm noise. */
static void fill_seq(float *x, size_t n, float start, float step) {
    for (size_t i = 0; i < n; i++) x[i] = start + step * (float)i;
}

/* ---------------------------------------------------------------------- */

static void test_fwht(void) {
    printf("[fwht]\n");
    const size_t lens[] = {1, 2, 16, 128};
    for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        const size_t n = lens[li];
        float x[128], y[128], ref[128];
        char label[64];
        fill_seq(x, n, -1.5f, 0.25f);

        /* Direct Sylvester product: H[i][j] = (-1)^popcount(i&j) / sqrt(n). */
        const double inv_sqrt = 1.0 / sqrt((double)n);
        for (size_t i = 0; i < n; i++) {
            double acc = 0.0;
            for (size_t j = 0; j < n; j++) {
                const int neg = __builtin_popcount((unsigned)(i & j)) & 1;
                acc += (neg ? -inv_sqrt : inv_sqrt) * (double)x[j];
            }
            ref[i] = (float)acc;
        }
        MiCo_fwht_f32(y, x, n);
        snprintf(label, sizeof(label), "fwht n=%zu vs H@x", n);
        expect_f32(label, y, ref, n, 1e-5, 1e-6);

        /* Alias safety and Parseval (which pins the 1/sqrt(n) scale). */
        float alias[128];
        memcpy(alias, x, n * sizeof(float));
        MiCo_fwht_f32(alias, alias, n);
        snprintf(label, sizeof(label), "fwht n=%zu in-place", n);
        expect_f32(label, alias, ref, n, 1e-5, 1e-6);

        double e_in = 0.0, e_out = 0.0;
        for (size_t i = 0; i < n; i++) {
            e_in += (double)x[i] * (double)x[i];
            e_out += (double)y[i] * (double)y[i];
        }
        g_checks++;
        if (fabs(e_in - e_out) > 1e-4 * (1.0 + fabs(e_in))) {
            g_failures++;
            printf("  FAIL fwht n=%zu Parseval %.6f vs %.6f\n", n, e_in, e_out);
        } else {
            printf("  ok   fwht n=%zu Parseval %.6f == %.6f\n", n, e_in, e_out);
        }
    }

    /* Explicit scale probes: ones -> sqrt(n) on the DC term; e0 -> 1/sqrt(n). */
    float ones[128], e0[128], y[128];
    for (size_t i = 0; i < 128; i++) { ones[i] = 1.0f; e0[i] = 0.0f; }
    e0[0] = 1.0f;
    MiCo_fwht_f32(y, ones, 128);
    g_checks++;
    if (fabsf(y[0] - 11.3137085f) > 1e-4f) {
        g_failures++;
        printf("  FAIL fwht ones[0] = %.6f, want sqrt(128)=11.313708\n", (double)y[0]);
    } else {
        printf("  ok   fwht ones[0] = sqrt(128) = %.6f\n", (double)y[0]);
    }
    MiCo_fwht_f32(y, e0, 128);
    g_checks++;
    if (fabsf(y[127] - 0.088388348f) > 1e-6f) {
        g_failures++;
        printf("  FAIL fwht e0[127] = %.9f, want 1/sqrt(128)=0.08838835\n", (double)y[127]);
    } else {
        printf("  ok   fwht e0[127] = 1/sqrt(128) = %.9f\n", (double)y[127]);
    }

    /* int32 transform is the exact unnormalised butterfly. */
    {
        const int8_t xi[4] = {1, 2, 3, 4};
        int32_t yi[4];
        MiCo_fwht_i32(yi, xi, 4);
        g_checks++;
        if (yi[0] != 10 || yi[1] != -2 || yi[2] != -4 || yi[3] != 0) {
            g_failures++;
            printf("  FAIL fwht_i32 = {%d,%d,%d,%d}, want {10,-2,-4,0}\n",
                   yi[0], yi[1], yi[2], yi[3]);
        } else {
            printf("  ok   fwht_i32 n=4 exact\n");
        }
    }
}

static void test_quant(void) {
    printf("[quant_i8_group]\n");
    float x[5] = {2.0f, -6.0f, 1.0f, 0.0f, 0.0f};
    int8_t q[5];
    float sc[2];
    MiCo_quant_i8_group(q, sc, x, 5, 4);

    const float want_scale0 = 6.0f / 127.0f;
    g_checks++;
    if (fabsf(sc[0] - want_scale0) > 1e-9f || sc[1] != 0.0f) {
        g_failures++;
        printf("  FAIL scales %.9g (want %.9g) and %.9g (want 0)\n",
               (double)sc[0], (double)want_scale0, (double)sc[1]);
    } else {
        printf("  ok   scale[0]=%.9g scale[1]=0 (zero group)\n", (double)sc[0]);
    }
    const signed char want_q[5] = {42, -127, 21, 0, 0};
    expect_i8("absmax + zero tail group", q, want_q, 5);

    /* An all-zero group must produce q == 0 and scale == 0. */
    float z[8];
    int8_t zq[8];
    float zs[2];
    for (size_t i = 0; i < 8; i++) z[i] = 0.0f;
    MiCo_quant_i8_group(zq, zs, z, 8, 4);
    const signed char zero8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    expect_i8("all-zero input", zq, zero8, 8);
    g_checks++;
    if (zs[0] != 0.0f || zs[1] != 0.0f) {
        g_failures++;
        printf("  FAIL zero-input scales %.9g %.9g, want 0 0\n", (double)zs[0], (double)zs[1]);
    } else {
        printf("  ok   zero-input scales are 0\n");
    }

    /* NULL scale pointer is allowed. */
    float y[4] = {1.0f, -3.0f, 2.0f, -2.0f};
    int8_t yq[4];
    MiCo_quant_i8_group(yq, NULL, y, 4, 4);
    expect_i8("NULL scale pointer", yq, (const signed char[]){42, -127, 85, -85}, 4);
}

static MiCoCQWeight make_weight(int c) {
    MiCoCQWeight w;
    w.indices = (const qbyte *)CQ_PACKED[c];
    w.norms = (const uint16_t *)CQ_NORMS[c];
    w.norms_f32 = NULL;
    w.codebook = CQ_CODEBOOK[c];
    w.out = (size_t)CQ_OUT[c];
    w.in = (size_t)CQ_IN[c];
    w.in_pad = (size_t)CQ_IN_PAD[c];
    w.group = (size_t)CQ_GROUP[c];
    w.bits = (qtype)CQ_BITS[c];
    return w;
}

static void test_cases(void) {
    for (int c = 0; c < CQ_GOLDEN_NUM_CASES; c++) {
        MiCoCQWeight w = make_weight(c);
        const size_t ng = w.in_pad / w.group;
        char label[96];
        printf("[case %d: out=%zu in=%zu in_pad=%zu bits=%u]\n",
               c, w.out, w.in, w.in_pad, (unsigned)w.bits);

        float *xr = (float *)malloc(w.in_pad * sizeof(float));
        int8_t *xq = (int8_t *)malloc(w.in_pad);
        float *xs = (float *)malloc(ng * sizeof(float));
        float *part = (float *)malloc(w.out * ng * sizeof(float));
        float *y = (float *)malloc(w.out * sizeof(float));
        float *yref = (float *)malloc(w.out * sizeof(float));
        if (!xr || !xq || !xs || !part || !y || !yref) {
            printf("  FAIL allocation\n");
            g_failures++;
            free(xr); free(xq); free(xs); free(part); free(y); free(yref);
            return;
        }

        /* (a) expected xq / xscale from the same primitive the kernel uses. */
        for (size_t j = 0; j < w.in_pad; j++) {
            xr[j] = (j < w.in) ? CQ_X[c][j] : 0.0f;
        }
        for (size_t g = 0; g < ng; g++) {
            MiCo_fwht_f32(&xr[g * w.group], &xr[g * w.group], w.group);
        }
        MiCo_quant_i8_group(xq, xs, xr, w.in_pad, w.group);
        snprintf(label, sizeof(label), "case%d rotated+quantised", c);
        expect_i8(label, (const signed char *)xq, (const signed char *)CQ_XQ[c], w.in_pad);
        snprintf(label, sizeof(label), "case%d xscale", c);
        expect_f32(label, xs, CQ_XSCALE[c], ng, 0.0, 0.0);

        /* (b) LUT partial sums from the golden xq. */
        MiCo_CQ_CodebookSums(part, (const int8_t *)CQ_XQ[c], &w);
        snprintf(label, sizeof(label), "case%d CodebookSums", c);
        expect_f32(label, part, CQ_PARTIALS[c], w.out * ng, 1e-5, 1e-3);
#ifdef REF
        MiCo_CQ_CodebookSums_Ref(part, (const int8_t *)CQ_XQ[c], &w);
        snprintf(label, sizeof(label), "case%d CodebookSums_Ref", c);
        expect_f32(label, part, CQ_PARTIALS[c], w.out * ng, 1e-5, 1e-3);
#endif

        /* (c) final outputs against the kernel-math golden and the float matmul. */
        {
            float ymax = 0.0f;
            for (size_t i = 0; i < w.out; i++) {
                const float a = fabsf(CQ_YQ[c][i]);
                if (a > ymax) ymax = a;
            }
            MiCo_CQ_MatMul(y, CQ_X[c], &w, 1);
            snprintf(label, sizeof(label), "case%d MatMul vs YQ", c);
            expect_f32(label, y, CQ_YQ[c], w.out, 1e-5, 1e-4);
            /* YTRUE is the float32 matmul before activation quantisation, so it
             * can only be met to the int8 activation error (~1% of the row). */
            snprintf(label, sizeof(label), "case%d MatMul vs YTRUE", c);
            expect_f32(label, y, CQ_YTRUE[c], w.out, 3e-2, 3e-2 * (double)ymax + 1e-5);
#ifdef REF
            MiCo_CQ_MatMul_Ref(yref, CQ_X[c], &w, 1);
            snprintf(label, sizeof(label), "case%d Ref vs YQ", c);
            expect_f32(label, yref, CQ_YQ[c], w.out, 1e-5, 1e-4);
            snprintf(label, sizeof(label), "case%d fast vs Ref", c);
            expect_f32(label, y, yref, w.out, 1e-5, 1e-4);
#endif
        }

        /* (d) batch: two identical rows must give two identical outputs. */
        {
            float *xb = (float *)malloc(2 * w.in * sizeof(float));
            float *yb = (float *)malloc(2 * w.out * sizeof(float));
            if (xb && yb) {
                memcpy(xb, CQ_X[c], w.in * sizeof(float));
                memcpy(xb + w.in, CQ_X[c], w.in * sizeof(float));
                MiCo_CQ_MatMul(yb, xb, &w, 2);
                snprintf(label, sizeof(label), "case%d batch=2 row0", c);
                expect_f32(label, yb, CQ_YQ[c], w.out, 1e-5, 1e-4);
                snprintf(label, sizeof(label), "case%d batch=2 row1", c);
                expect_f32(label, yb + w.out, CQ_YQ[c], w.out, 1e-5, 1e-4);
            } else {
                g_failures++;
                printf("  FAIL batch allocation\n");
            }
            free(xb);
            free(yb);
        }

        /* (e) zero activation -> exactly zero output, at every bit width. */
        {
            float *xz = (float *)calloc(w.in, sizeof(float));
            float *yz = (float *)malloc(w.out * sizeof(float));
            float *zero = (float *)calloc(w.out, sizeof(float));
            if (xz && yz && zero) {
                MiCo_CQ_MatMul(yz, xz, &w, 1);
                snprintf(label, sizeof(label), "case%d zero activation", c);
                expect_f32(label, yz, zero, w.out, 0.0, 0.0);
            } else {
                g_failures++;
                printf("  FAIL zero-activation allocation\n");
            }
            free(xz); free(yz); free(zero);
        }

        /* (f) padding: a sentinel beyond `in` must never reach the reduction. */
        if (w.in < w.in_pad) {
            float *xs2 = (float *)malloc(w.in_pad * sizeof(float));
            if (xs2) {
                memcpy(xs2, CQ_X[c], w.in * sizeof(float));
                for (size_t j = w.in; j < w.in_pad; j++) xs2[j] = 1.0e6f;
                MiCo_CQ_MatMul(y, xs2, &w, 1);
                snprintf(label, sizeof(label), "case%d padding sentinel", c);
                expect_f32(label, y, CQ_YQ[c], w.out, 1e-5, 1e-4);
            } else {
                g_failures++;
                printf("  FAIL padding allocation\n");
            }
            free(xs2);
        }

        /* (g) dequantise against the Python reconstruction. */
        if (CQ_WDEQ_LEN[c] > 0) {
            float *W = (float *)malloc(w.out * w.in * sizeof(float));
            if (W) {
                MiCo_CQ_Dequantize(W, &w);
                snprintf(label, sizeof(label), "case%d Dequantize", c);
                expect_f32(label, W, CQ_WDEQ[c], w.out * w.in, 1e-4, 1e-4);
            } else {
                g_failures++;
                printf("  FAIL dequantise allocation\n");
            }
            free(W);
        }

        free(xr); free(xq); free(xs); free(part); free(y); free(yref);
    }
}

static void test_fp16(void) {
    printf("[fp16]\n");
    struct { uint16_t h; float want; } cases[] = {
        {0x0000u, 0.0f}, {0x3C00u, 1.0f}, {0x3800u, 0.5f}, {0xB800u, -0.5f},
        {0xC000u, -2.0f}, {0x7C00u, INFINITY}, {0x0001u, 5.9604645e-8f},
        {0x3555u, 0.33325195f},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const float got = MiCo_fp16_to_f32(cases[i].h);
        g_checks++;
        if (got != cases[i].want) {
            g_failures++;
            printf("  FAIL fp16 0x%04X -> %.9g, want %.9g\n",
                   (unsigned)cases[i].h, (double)got, (double)cases[i].want);
        } else {
            printf("  ok   fp16 0x%04X -> %.9g\n", (unsigned)cases[i].h, (double)got);
        }
    }
}

static void test_zcrmsnorm(void) {
    printf("[zcrmsnorm]\n");
    float xd[12] = {1.0f, -2.0f, 3.0f, -4.0f, 5.0f, -6.0f,
                    0.5f, 0.25f, -0.25f, 1.0f, -1.0f, 2.0f};
    float sd[6] = {0.5f, -0.5f, 0.0f, 1.0f, -1.0f, 0.25f};
    float yd[12], ref[12];
    const float eps = 1e-6f;

    Tensor2D_F32 x, y;
    Tensor1D_F32 s;
    x.data = xd; x.shape[0] = 2; x.shape[1] = 6;
    s.data = sd; s.shape[0] = 6;
    y.data = yd; y.shape[0] = 2; y.shape[1] = 6;

    for (size_t r = 0; r < 2; r++) {
        double ms = 0.0;
        for (size_t j = 0; j < 6; j++) {
            const double v = (double)xd[r * 6 + j];
            ms += v * v;
        }
        ms /= 6.0;
        const double inv = 1.0 / sqrt(ms + (double)eps);
        for (size_t j = 0; j < 6; j++) {
            ref[r * 6 + j] = (float)((1.0 + (double)sd[j]) * (double)xd[r * 6 + j] * inv);
        }
    }
    MiCo_zcrmsnorm2d_f32(&y, &x, &s, eps);
    expect_f32("with scale", yd, ref, 12, 1e-6, 1e-6);

    for (size_t r = 0; r < 2; r++) {
        double ms = 0.0;
        for (size_t j = 0; j < 6; j++) {
            const double v = (double)xd[r * 6 + j];
            ms += v * v;
        }
        ms /= 6.0;
        const double inv = 1.0 / sqrt(ms + (double)eps);
        for (size_t j = 0; j < 6; j++) {
            ref[r * 6 + j] = (float)((double)xd[r * 6 + j] * inv);
        }
    }
    MiCo_zcrmsnorm2d_f32(&y, &x, NULL, eps);
    expect_f32("NULL scale", yd, ref, 12, 1e-6, 1e-6);
}

int main(void) {
    printf("== Cactus Quants kernel tests ==\n");
    test_fwht();
    test_quant();
    test_fp16();
    test_cases();
    test_zcrmsnorm();

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
