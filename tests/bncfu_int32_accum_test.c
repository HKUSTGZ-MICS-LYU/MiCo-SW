/* Host-only sanitized regression harness; the INT64 oracle is test code only.
 * Invoked by test_bncfu_int32_accum.py with a binary-fixture manifest.
 */
#include "bitnet_cfu_ternary3.h"
#include "bitnet_cfu_recode_accum.h"
#include "bncfu_radix4_test_backend.h"
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SENTINEL INT32_C(0x13579bdf)
#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

static void check_sum(const BncfuRecodeSum *sum, int64_t expected) {
    CHECK((int64_t)sum->wraps * (INT64_C(1) << 32) + sum->low == expected);
    int32_t output = SENTINEL;
    const int fits = expected >= INT32_MIN && expected <= INT32_MAX;
    CHECK(bncfu_recode_sum_result(sum, &output) == fits);
    CHECK(output == (fits ? (int32_t)expected : SENTINEL));
}

static void add_checked(BncfuRecodeSum *sum, int32_t value, int64_t *expected) {
    bncfu_recode_sum_add(sum, value);
    *expected += value;
    check_sum(sum, *expected);
}

static void helper_tests(void) {
    static const int32_t sequence[] = {
        0, INT32_MAX, 1, -1, -INT32_MAX, INT32_MIN, -1, 1,
        INT32_MAX, 1, INT32_MAX, INT32_MAX, 2,
        INT32_MIN, INT32_MIN, -INT32_MAX, -1,
        INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX, 2
    };
    BncfuRecodeSum sum = {0, 0};
    int64_t expected = 0;
    check_sum(&sum, expected);
    for (size_t i = 0; i < sizeof(sequence) / sizeof(sequence[0]); ++i)
        add_checked(&sum, sequence[i], &expected);

    /* Both zero aliases must be rejected, including untouched output. */
    sum = (BncfuRecodeSum){0, 1};
    check_sum(&sum, INT64_C(1) << 32);
    sum = (BncfuRecodeSum){0, -1};
    check_sum(&sum, -(INT64_C(1) << 32));
    sum = (BncfuRecodeSum){UINT32_MAX, 0};
    check_sum(&sum, UINT32_MAX);
    sum = (BncfuRecodeSum){UINT32_C(0x80000000), -1};
    check_sum(&sum, INT32_MIN);

    /* Synthetic legal-digit triangle totals for K == INT32_MAX. */
    const size_t chunks = (size_t)INT32_MAX / BNCFU_RECODE_CHUNK_K;
    const int32_t tail_k = INT32_MAX % BNCFU_RECODE_CHUNK_K;
    const int32_t factors[] = {46592, 21760, 5376};
    for (size_t f = 0; f < sizeof(factors) / sizeof(factors[0]); ++f) {
        const int32_t full = factors[f] * (int32_t)BNCFU_RECODE_CHUNK_K;
        const int32_t tail = factors[f] * tail_k;
        for (int sign = -1; sign <= 1; sign += 2) {
            sum = (BncfuRecodeSum){0, 0};
            expected = 0;
            for (size_t i = 0; i < chunks; ++i)
                add_checked(&sum, sign * full, &expected);
            add_checked(&sum, sign * tail, &expected);
            CHECK(expected == (int64_t)sign * factors[f] * INT32_MAX);
            add_checked(&sum, -sign * tail, &expected);
            for (size_t i = 0; i < chunks; ++i)
                add_checked(&sum, -sign * full, &expected);
            CHECK(expected == 0 && sum.low == 0 && sum.wraps == 0);
        }
    }
    puts("carry helper PASS (endpoints, aliases, maximum-K wraps, cancellation)");
}

static void read_exact(const char *path, void *data, size_t bytes) {
    FILE *input = fopen(path, "rb");
    if (!input) { perror(path); exit(1); }
    CHECK(fread(data, 1, bytes, input) == bytes);
    CHECK(fgetc(input) == EOF && !ferror(input));
    CHECK(fclose(input) == 0);
}

static void run_fixture(const char *name, unsigned bits,
        size_t m, size_t n, size_t k, unsigned unaligned,
        const char *x_path, const char *w_path, const char *packed_path,
        int ternary) {
    const size_t b = BNCFU_RADIX4_LANES;
    const size_t bytes = ternary ? bncfu_ternary3_packed_size(n, k, bits)
                                : bncfu_radix4_packed_size(n, k, bits);
    CHECK(m && n && k && bytes && unaligned <= 1);
    int8_t *x_storage = malloc(m * k + b + 1);
    int8_t *weights = malloc(n * k);
    uint8_t *packed_storage = malloc(bytes + b);
    uint8_t *original = malloc(bytes);
    int64_t *reference = malloc(m * n * sizeof(*reference));
    int32_t *output = malloc(m * n * sizeof(*output));
    CHECK(x_storage && weights && packed_storage && original && reference && output);
    int8_t *x = (int8_t *)(((uintptr_t)x_storage + b - 1) / b * b) + unaligned;
    uint8_t *packed = (uint8_t *)(((uintptr_t)packed_storage + b - 1) / b * b);
    read_exact(x_path, x, m * k);
    read_exact(w_path, weights, n * k);
    read_exact(packed_path, packed, bytes);
    memcpy(original, packed, bytes);
    size_t failure = m * n;
    for (size_t row = 0; row < m; ++row) {
        for (size_t col = 0; col < n; ++col) {
            int64_t result = 0;
            for (size_t i = 0; i < k; ++i)
                result += (int32_t)x[row * k + i] * weights[col * k + i];
            reference[row * n + col] = result;
            if (failure == m * n && (result < INT32_MIN || result > INT32_MAX))
                failure = row * n + col;
        }
    }
    /* Repeated calls catch stale cursors. GEMV additionally covers its wrapper. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < m * n; ++i) output[i] = SENTINEL;
        const size_t dots = bncfu_model_dots;
        const size_t w_loads = bncfu_model_weight_loads;
        const size_t a_loads = bncfu_model_activation_loads;
        BncfuRadix4Status status;
        if (pass && m == 1) {
            status = ternary ? bncfu_ternary3_gemv(output, x, packed, bytes, n, k, bits)
                             : bncfu_radix4_gemv(output, x, packed, bytes, n, k, bits);
        } else {
            status = ternary ? bncfu_ternary3_gemm(output, x, packed, bytes, m, n, k, bits)
                             : bncfu_radix4_gemm(output, x, packed, bytes, m, n, k, bits);
        }
        CHECK(status == (failure == m * n ? BNCFU_RADIX4_OK : BNCFU_RADIX4_ERANGE));
        for (size_t i = 0; i < m * n; ++i) {
            if (i < failure) CHECK(output[i] == (int32_t)reference[i]);
            else CHECK(output[i] == SENTINEL);
        }
        CHECK(memcmp(packed, original, bytes) == 0);
        const size_t planes = ternary ? (bits == 8 ? 6 : 3) : bits / 2;
        const size_t tiles = k / b + (k % b != 0);
        const size_t vectors = bytes / n / b;
        const size_t blocks = n / BNCFU_REUSE_REGS + (n % BNCFU_REUSE_REGS != 0);
        size_t computed_cols = m * n, computed_blocks = m * blocks;
        if (failure != m * n) {
            const size_t row = failure / n, block = (failure % n) / BNCFU_REUSE_REGS;
            size_t cols = (block + 1) * BNCFU_REUSE_REGS;
            if (cols > n) cols = n;
            computed_cols = row * n + cols;
            computed_blocks = row * blocks + block + 1;
        }
        CHECK(bncfu_model_dots - dots == computed_cols * tiles * planes);
        CHECK(bncfu_model_weight_loads - w_loads == computed_cols * vectors);
        CHECK(bncfu_model_activation_loads - a_loads == computed_blocks * tiles);
    }
    printf("%s %s W%u M=%zu N=%zu K=%zu %s PASS\n", name,
        ternary ? "ternary3" : "radix4", bits, m, n, k,
        failure == m * n ? "exact" : "ERANGE");
    free(output); free(reference); free(original); free(packed_storage);
    free(weights); free(x_storage);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    helper_tests();
    FILE *manifest = fopen(argv[1], "r");
    CHECK(manifest);
    char name[128], x_path[128], w_path[128], packed_path[128];
    unsigned bits, unaligned;
    size_t m, n, k, count = 0;
    int ternary, fields;
    while ((fields = fscanf(manifest, "%127s %d %u %zu %zu %zu %u %127s %127s %127s",
            name, &ternary, &bits, &m, &n, &k, &unaligned, x_path, w_path, packed_path)) != EOF) {
        CHECK(fields == 10);
        run_fixture(name, bits, m, n, k, unaligned, x_path, w_path, packed_path, ternary);
        ++count;
    }
    CHECK(count && !ferror(manifest));
    CHECK(fclose(manifest) == 0);
    printf("BNCFU INT32 accumulation PASS: %zu fixtures, VLEN=%d depth=%d\n",
        count, VLEN, BNCFU_REG_DEPTH);
    return 0;
}
