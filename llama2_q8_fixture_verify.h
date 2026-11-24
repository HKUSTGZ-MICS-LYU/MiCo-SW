#ifndef LLAMA2_Q8_FIXTURE_VERIFY_H
#define LLAMA2_Q8_FIXTURE_VERIFY_H

/* Included after Config/QScheme: synthetic estimator fixtures, NOT a model loader. */
#include <limits.h>
#include "mico_qnn.h"
#ifndef BNCFU_INT8_MATMUL
#define BNCFU_INT8_MATMUL 0
#endif
#ifndef LLAMA_Q8_FIXTURE_VERIFY
#define LLAMA_Q8_FIXTURE_VERIFY 0
#endif
#if BNCFU_INT8_MATMUL
#if !defined(LLAMA_BNCFU_PACKED_FIXTURES) || LLAMA_BNCFU_PACKED_FIXTURES != 1
#error "LLM estimator switch1 requires Python-prepacked synthetic fixtures"
#endif
#if LLAMA_Q8_FIXTURE_VERIFY != 1
#error "Packed LLM estimator fixtures require preflight integer verification"
#endif
#include <llama_q8_fixtures.h>
extern const uint8_t llama_q8_fixture_blob_end[];
#elif defined(LLAMA_BNCFU_PACKED_FIXTURES)
#error "Packed estimator fixtures cannot be used with the raw Q8 kernel"
#endif

#if LLAMA_Q8_FIXTURE_VERIFY
#ifndef QUANTIZED
#error "Q8 fixture verification requires QUANTIZED metadata"
#endif
static void die(const char *msg);
static void fill_qbytes(qbyte *x, size_t n);
typedef struct { int n; int d; } LlamaQ8Shape;
static LlamaQ8Shape llama_q8_shapes[64];
static size_t llama_q8_shape_count;

static void llama_q8_register(int n, int d, qtype wq, qtype aq) {
    if (wq != 8 || aq != 8) return;
    if (n <= 0 || d <= 0 || (size_t)n > SIZE_MAX / (size_t)d / 17u)
        die("Invalid Q8 fixture dimensions");
    for (size_t i = 0; i < llama_q8_shape_count; ++i)
        if (llama_q8_shapes[i].n == n && llama_q8_shapes[i].d == d) return;
    if (llama_q8_shape_count == sizeof(llama_q8_shapes) / sizeof(llama_q8_shapes[0]))
        die("Q8 fixture shape capacity exceeded");
    llama_q8_shapes[llama_q8_shape_count++] = (LlamaQ8Shape){n, d};
}

#if BNCFU_INT8_MATMUL
static const LlamaQ8Fixture *llama_q8_fixture_lookup(int n, int d) {
    const LlamaQ8Fixture *found = NULL;
    for (size_t i = 0; i < LLAMA_Q8_FIXTURE_COUNT; ++i) {
        if (llama_q8_fixtures[i].n == n && llama_q8_fixtures[i].d == d) {
            if (found) die("Duplicate packed Q8 fixture");
            found = &llama_q8_fixtures[i];
        }
    }
    if (!found) die("Missing packed Q8 fixture; raw fallback forbidden");
    const size_t lanes = VLEN / 8;
    const size_t planes = BNCFU_WITH_Q2 ? 4 : 6;
    if (n <= 0 || d <= 0 || (size_t)n % lanes) die("Invalid packed Q8 fixture shape");
    size_t slots = (size_t)n / lanes * planes;
    size_t row_bytes = (slots + 3) / 4 * lanes;
    if (!row_bytes || (size_t)d > SIZE_MAX / row_bytes ||
        found->packed_bytes != (size_t)d * row_bytes)
        die("Packed Q8 fixture capacity mismatch");
    uintptr_t base = (uintptr_t)llama_q8_fixture_blob_data;
    uintptr_t end = (uintptr_t)llama_q8_fixture_blob_end;
    uintptr_t data = (uintptr_t)found->data;
    if (base % lanes || data % lanes || end < base || data < base ||
        found->packed_bytes > end - base || data - base > end - base - found->packed_bytes)
        die("Packed Q8 fixture alignment/bounds mismatch");
    return found;
}

static void llama_q8_validate_metadata(const Config *cfg, const QScheme *qs) {
    if (cfg->dim != LLAMA_Q8_FIXTURE_MODEL_DIM ||
        cfg->hidden_dim != LLAMA_Q8_FIXTURE_MODEL_HIDDEN_DIM ||
        cfg->n_layers != LLAMA_Q8_FIXTURE_MODEL_N_LAYERS ||
        cfg->n_heads != LLAMA_Q8_FIXTURE_MODEL_N_HEADS ||
        cfg->n_kv_heads != LLAMA_Q8_FIXTURE_MODEL_N_KV_HEADS ||
        cfg->vocab_size != LLAMA_Q8_FIXTURE_MODEL_VOCAB_SIZE ||
        cfg->seq_len != LLAMA_Q8_FIXTURE_MODEL_SEQ_LEN)
        die("Packed Q8 fixture model configuration mismatch");
    size_t op_bytes = (size_t)cfg->n_layers * 2;
    if (sizeof(llama_q8_fixture_qscheme) != OP_COUNT * op_bytes)
        die("Packed Q8 fixture qscheme capacity mismatch");
    for (int op = 0; op < OP_COUNT; ++op)
        if (memcmp(qs->ops[op], llama_q8_fixture_qscheme + op * op_bytes, op_bytes))
            die("Packed Q8 fixture qscheme mismatch");
    printf("LLAMA_Q8_FIXTURE_FORMAT format=%s vlen=%d count=%u blob_sha256=%s model_sha256=%s\n",
           LLAMA_Q8_FIXTURE_FORMAT, VLEN, (unsigned)LLAMA_Q8_FIXTURE_COUNT,
           LLAMA_Q8_FIXTURE_BLOB_SHA256, LLAMA_Q8_FIXTURE_MODEL_SHA256);
}
#endif

static void llama_q8_verify_one(int n, int d) {
    qbyte *x_data = (qbyte *)MiCo_alloc((size_t)n, MICO_ALIGN);
    int32_t *got = (int32_t *)malloc((size_t)d * sizeof(int32_t));
    qbyte *owned_weight = NULL;
    if (!x_data || !got) die("Q8 fixture verification allocation failed");
    fill_qbytes(x_data, (size_t)n);
    Tensor2D_Q8 x = {.shape = {1, (size_t)n}, .data = x_data, .scale = 1.f, .wq = 8};
    Tensor2D_Q8 w = {.shape = {(size_t)d, (size_t)n}, .scale = .02f, .wq = 8};
#if BNCFU_INT8_MATMUL
    w.data = (qbyte *)llama_q8_fixture_lookup(n, d)->data;
    const char *format = LLAMA_Q8_FIXTURE_FORMAT;
#else
    owned_weight = (qbyte *)malloc((size_t)n * d);
    if (!owned_weight) die("Raw Q8 fixture verification allocation failed");
    fill_qbytes(owned_weight, (size_t)n * d);
    w.data = owned_weight;
    const char *format = "raw-int8";
#endif
    for (int j = 0; j < d; ++j) got[j] = INT32_MIN;
    MiCo_Q8_MatMul(got, &x, &w);
    /* Both raw patterns have period 127. Cache scalar references by row phase:
     * this is exactly sum X[k] * W[j*n+k], without O(d*n) repeated reference work.
     * It does not decode packed bytes or reuse the production GEMM algorithm. */
    int64_t expected_by_phase[127];
    for (size_t phase = 0; phase < 127; ++phase) {
        int64_t expected = 0;
        for (size_t k = 0; k < (size_t)n; ++k) {
            int raw_w = (int)(((phase + k) * 17u) % 127u) - 63;
            expected += (int64_t)((const int8_t *)x_data)[k] * raw_w;
        }
        if (expected < INT32_MIN || expected > INT32_MAX)
            die("Q8 scalar fixture reference overflows int32");
        expected_by_phase[phase] = expected;
    }
    for (int j = 0; j < d; ++j) {
        int64_t expected = expected_by_phase[((size_t)j * n) % 127u];
        if (got[j] != expected) {
            printf("LLAMA_Q8_FIXTURE_MISMATCH n=%d d=%d index=%d got=%ld expected=%ld\n",
                   n, d, j, (long)got[j], (long)expected);
            die("Q8 fixture verification failed");
        }
    }
    printf("LLAMA_Q8_FIXTURE_VERIFY n=%d d=%d elements=%d status=PASS format=%s\n", n, d, d, format);
    free(owned_weight);
    free(got);
    MiCo_free(x_data);
}

static void llama_q8_preflight(const Config *cfg, const QScheme *qs) {
    if (cfg->dim <= 0 || cfg->hidden_dim <= 0 || cfg->n_layers <= 0 ||
        cfg->n_heads <= 0 || cfg->n_kv_heads <= 0 || cfg->vocab_size <= 0 || cfg->seq_len <= 0 ||
        cfg->dim % cfg->n_heads || cfg->n_heads % cfg->n_kv_heads)
        die("Invalid Q8 fixture model configuration");
#if BNCFU_INT8_MATMUL
    /* Validate layer counts before traversing arrays allocated from model metadata. */
    llama_q8_validate_metadata(cfg, qs);
#endif
    int head_size = cfg->dim / cfg->n_heads;
    int kv_dim = head_size * cfg->n_kv_heads;
    const int inputs[OP_COUNT] = {cfg->dim, cfg->dim, cfg->dim, cfg->dim,
                                 cfg->dim, cfg->hidden_dim, cfg->dim};
    const int outputs[OP_COUNT] = {cfg->dim, kv_dim, kv_dim, cfg->n_heads * head_size,
                                  cfg->hidden_dim, cfg->dim, cfg->hidden_dim};
    llama_q8_shape_count = 0;
    for (int layer = 0; layer < cfg->n_layers; ++layer)
        for (int op = 0; op < OP_COUNT; ++op)
            llama_q8_register(inputs[op], outputs[op], qs->ops[op][2 * layer], qs->ops[op][2 * layer + 1]);
    llama_q8_register(cfg->dim, cfg->vocab_size, 8, 8);
#if BNCFU_INT8_MATMUL
    if (LLAMA_Q8_FIXTURE_COUNT != llama_q8_shape_count)
        die("Packed Q8 fixture coverage mismatch");
    for (size_t i = 0; i < llama_q8_shape_count; ++i)
        (void)llama_q8_fixture_lookup(llama_q8_shapes[i].n, llama_q8_shapes[i].d);
#endif
    for (size_t i = 0; i < llama_q8_shape_count; ++i)
        llama_q8_verify_one(llama_q8_shapes[i].n, llama_q8_shapes[i].d);
    MiCo_reset_profilers();
}
#endif /* LLAMA_Q8_FIXTURE_VERIFY */
#endif
