// ---------------------------------------------------------------------------
// needle_forward_test.c -- numeric forward-pass test against the tiny golden
// fixture produced for this port (project/tests/data/needle_tiny.cact plus
// project/tests/data/needle_tiny_golden.h).
//
// Build and run (the tiny archive is fused instead of the 35 MB one):
//   make -C project TARGET=host MAIN=tests/needle_forward_test BUILD=build/tiny run-host
//
// What is compared, and how:
//
//  * the embedding rows (CQ4 dequant x sqrt(d_model)) element-wise against
//    NEEDLE_G_KV8_EMBEDDING with a tight tolerance: this isolates the Cactus
//    Quants decode path, which is exact up to the butterfly's rounding;
//  * KV8 logits and argmax at every position; KV-off is a negative control;
//  * every cached K/V value, lane activation and final norm against NumPy;
//  * the traced block intermediates through min/max/absmax at every step;
//  * the engram hash indices exactly.
//
// This is the ROW baseline. LUT kernels round after rotation and are checked
// separately against their own reference in cq_matmul_test.
// ---------------------------------------------------------------------------

// The tiny fixture carries a placeholder tokenizer attachment (it is a forward
// -pass fixture, not a tokenizer fixture), so the SentencePiece reader is
// compiled out and the test feeds token ids directly.
#define NEEDLE_NO_TOKENIZER 1
#define NEEDLE_NO_MAIN 1
#ifndef NEEDLE_TRACE
#define NEEDLE_TRACE 1
#endif
#include "../needle.c"

#ifndef NEEDLE_GOLDEN
#define NEEDLE_GOLDEN "data/needle_tiny_golden.h"
#endif
#include NEEDLE_GOLDEN

_Static_assert(NEEDLE_G_NUM_LAYERS == 2, "the fixture compares both layer traces");
_Static_assert(NEEDLE_G_KV_BITS == 8, "expected a KV8 fixture");


static int failures;
static int checks;

static void check(int cond, const char *what) {
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static void check_eq_int(long got, long want, const char *what) {
    checks++;
    if (got != want) {
        failures++;
        printf("FAIL: %s: got %ld want %ld\n", what, got, want);
    }
}

// Element-wise comparison: reports the worst relative error and passes when it
// is within rtol (or within atol for near-zero entries).
static void cmp_vec(const char *name, const float *got, const float *want, int n,
                    float rtol, float atol) {
    float worst = 0.0f, worst_abs = 0.0f, worst_abs_at = 0.0f;
    float peak = 0.0f;
    int worst_i = -1;
    float got_at = 0.0f, want_at = 0.0f;
    for (int i = 0; i < n; i++) {
        if (!isfinite(got[i]) || !isfinite(want[i])) {
            check(0, name);
            return;
        }
        float d = fabsf(got[i] - want[i]);
        float scale = fabsf(want[i]);
        float rel = (scale > atol) ? d / scale : d / atol;
        if (rel > worst) { worst = rel; worst_i = i; got_at = got[i]; want_at = want[i]; }
        if (d > worst_abs) { worst_abs = d; worst_abs_at = fabsf(want[i]); }
        if (scale > peak) peak = scale;
    }
    checks++;
    printf("  %-4s %-22s worst rel %.4g at [%d] (%.6g vs %.6g); max abs %.4g; "
           "golden peak %.4g (n=%d)\n",
           (worst > rtol) ? "FAIL" : "ok", name, (double)worst, worst_i,
           (double)got_at, (double)want_at, (double)worst_abs, (double)peak, n);
    (void)worst_abs_at;
    if (worst > rtol) failures++;
}

typedef struct { float mn, mx, amax; } Stats;

static Stats stats_of(const float *x, int n) {
    Stats s;
    s.mn = s.mx = x[0];
    s.amax = fabsf(x[0]);
    for (int i = 1; i < n; i++) {
        if (x[i] < s.mn) s.mn = x[i];
        if (x[i] > s.mx) s.mx = x[i];
        if (fabsf(x[i]) > s.amax) s.amax = fabsf(x[i]);
    }
    return s;
}

// Compare extrema for intermediate stages that are not retained after a step.
static void cmp_stats(const char *name, const float *want, int n, const NeedleStat *got) {
    Stats w = stats_of(want, n);
    float scale = (w.amax > 1e-6f) ? w.amax : 1e-6f;
    float rel = fabsf(got->amax - w.amax) / scale;
    checks++;
    printf("  %-22s golden absmax %8.4f  runtime absmax %8.4f  (%+.2f%%)  "
           "golden min/max % .4f % .4f  runtime % .4f % .4f\n",
           name, (double)w.amax, (double)got->amax, (double)(rel * 100.0f),
           (double)w.mn, (double)w.mx, (double)got->mn, (double)got->mx);
    if (!got->set || !isfinite(rel) || rel > 0.05f ||
        fabsf(got->mn - w.mn) > 1e-4f || fabsf(got->mx - w.mx) > 1e-4f) {
        failures++;
        printf("FAIL: %s extrema mismatch\n", name);
    }
}

static void check_layer(const Needle *m, int layer, int pos, const float *keys,
                        const float *values, const float *attn, const float *hada,
                        const float *lanes) {
    const int D = NEEDLE_G_D_MODEL;
    const int N = NEEDLE_G_NUM_KV_HEADS;
    const int K = NEEDLE_G_QK_HEAD_DIM;
    const int V = NEEDLE_G_V_HEAD_DIM;
    const int C = NEEDLE_G_MHC_LANES * D;
    const int slot = layer * NEEDLE_CTX + pos;
    const int8_t *kv = m->state.kv + slot * N * (K + V);
    float k[N * K], v[N * V];
    for (int h = 0; h < N; ++h) {
        float ks = m->state.kv_k_scale[slot * N + h];
        float vs = m->state.kv_v_scale[slot * N + h];
        for (int j = 0; j < K; ++j) k[h*K+j] = ks * kv[h*K+j];
        for (int j = 0; j < V; ++j) v[h*V+j] = vs * kv[N*K+h*V+j];
    }
    printf("  pos=%d layer=%d (ROW, KV8)\n", pos, layer);
    cmp_vec("K cache", k, keys + pos*N*K, N*K, 1e-5f, 1.0f);
    cmp_vec("V cache", v, values + pos*N*V, N*V, 1e-5f, 1.0f);
    cmp_vec("lane_out", layer ? m->state.lane : needle_trace_lane0, lanes + pos*C, C, 1e-4f, 1.0f);
    cmp_stats("attn_out", attn + pos*D, D, &needle_trace_state.attn_out[layer]);
    cmp_stats("hada_out", hada + pos*D, D, &needle_trace_state.hada_out[layer]);
    cmp_stats("lane_out", lanes + pos*C, C, &needle_trace_state.lane_out[layer]);
}

int main(void) {
    static Needle m;
    static float got_logits[NEEDLE_G_TOKENS_LEN * NEEDLE_G_OUT_VOCAB];
    float got_emb[NEEDLE_G_TOKENS_LEN * NEEDLE_G_D_MODEL];
    float deq[NEEDLE_G_D_MODEL];
    int i, p;

    printf("needle_forward_test: tiny fixture, %d tokens, %d layers\n",
           NEEDLE_G_TOKENS_LEN, NEEDLE_G_NUM_LAYERS);
    if (needle_build(&m) != 0) {
        printf("FAIL: build rejected the tiny archive\n");
        return 1;
    }

    // ---- geometry cross-check against the golden header -------------------
    check_eq_int(m.header.vocab_size, NEEDLE_G_VOCAB_SIZE, "vocab_size");
    check_eq_int(m.header.out_vocab, NEEDLE_G_OUT_VOCAB, "out_vocab");
    check_eq_int(m.header.d_model, NEEDLE_G_D_MODEL, "d_model");
    check_eq_int(m.header.num_heads, NEEDLE_G_NUM_HEADS, "num_heads");
    check_eq_int(m.header.num_kv_heads, NEEDLE_G_NUM_KV_HEADS, "num_kv_heads");
    check_eq_int(m.header.num_layers, NEEDLE_G_NUM_LAYERS, "num_layers");
    check_eq_int(m.header.qk_head_dim, NEEDLE_G_QK_HEAD_DIM, "qk_head_dim");
    check_eq_int(m.header.v_head_dim, NEEDLE_G_V_HEAD_DIM, "v_head_dim");
    check_eq_int(m.header.hada_n, NEEDLE_G_HADA_N, "hada_n");
    check_eq_int(m.header.mhc_lanes, NEEDLE_G_MHC_LANES, "mhc_lanes");
    check_eq_int(m.header.sliding_window, NEEDLE_G_SLIDING_WINDOW, "sliding_window");
    check_eq_int(m.header.qkv_conv_taps, NEEDLE_G_QKV_CONV_TAPS, "qkv_conv_taps");
    check_eq_int(m.header.num_engram_sites, NEEDLE_G_NUM_ENGRAM_SITES, "engram sites");
    check_eq_int(m.header.num_tensors, NEEDLE_G_NUM_TENSORS, "num_tensors");
    check_eq_int(m.header.kv_bits, NEEDLE_G_KV_BITS, "kv_bits");
    check_eq_int(m.header.kv_window, NEEDLE_G_KV_WINDOW, "kv_window");
    check_eq_int(m.header.global_mask_lo, NEEDLE_G_GLOBAL_MASK, "global mask");
    check_eq_int(NEEDLE_CQ_MODE, NEEDLE_CQ_MODE_ROW, "ROW activation policy");

    if (failures) {
        printf("FAIL: the embedded archive does not match this golden fixture;\n"
               "      build with NEEDLE_CACT=project/tests/data/needle_tiny.cact.\n"
               "      Aborting before the fixed-size dequant buffers are used.\n");
        return 1;
    }

    // ---- embedding decode (isolates the CQ path) --------------------------
    for (i = 0; i < NEEDLE_G_TOKENS_LEN; i++) {
        int tok = NEEDLE_G_TOKENS[i];
        float es = sqrtf((float)m.header.d_model);
        needle_cq_row_dequant(deq, &m.weights.embedding, tok);
        for (p = 0; p < NEEDLE_G_D_MODEL; p++) got_emb[i * NEEDLE_G_D_MODEL + p] = deq[p] * es;
    }
    check(fabsf(got_emb[0] - NEEDLE_G_KV8_EMBEDDING[0]) < 1.0f, "embedding scale sanity");
    cmp_vec("embedding", got_emb, NEEDLE_G_KV8_EMBEDDING,
            NEEDLE_G_TOKENS_LEN * NEEDLE_G_D_MODEL, 1e-3f, 1e-3f);
    printf("  (embed scale: runtime %g golden %g)\n",
           (double)sqrtf((float)m.header.d_model), (double)NEEDLE_G_EMBED_SCALE[0]);

    // ---- prefill, capturing the logits of every position ------------------
    needle_trace_on = 1;
    needle_trace_engram_count = 0;
    needle_reset(&m);
    for (i = 0; i < NEEDLE_G_TOKENS_LEN; i++) {
        float *lg = needle_forward(&m, NEEDLE_G_TOKENS[i], i);
        if (lg == NULL) {
            printf("FAIL: forward returned NULL at position %d\n", i);
            return 1;
        }
        memcpy(got_logits + (size_t)i * NEEDLE_G_OUT_VOCAB, lg,
               (size_t)NEEDLE_G_OUT_VOCAB * sizeof(float));
        check_layer(&m, 0, i, NEEDLE_G_KV8_LAYER00_K_CACHE, NEEDLE_G_KV8_LAYER00_V_CACHE,
                    NEEDLE_G_KV8_LAYER00_ATTN_OUT, NEEDLE_G_KV8_LAYER00_HADA_OUT, NEEDLE_G_KV8_LAYER00_LANE_OUT);
        check_layer(&m, 1, i, NEEDLE_G_KV8_LAYER01_K_CACHE, NEEDLE_G_KV8_LAYER01_V_CACHE,
                    NEEDLE_G_KV8_LAYER01_ATTN_OUT, NEEDLE_G_KV8_LAYER01_HADA_OUT, NEEDLE_G_KV8_LAYER01_LANE_OUT);
        cmp_stats("embedding", NEEDLE_G_KV8_EMBEDDING + i * NEEDLE_G_D_MODEL,
                  NEEDLE_G_D_MODEL, &needle_trace_state.emb);
        cmp_stats("final_norm", NEEDLE_G_KV8_FINAL_NORM + i * NEEDLE_G_D_MODEL,
                  NEEDLE_G_D_MODEL, &needle_trace_state.final_norm);
        cmp_stats("logits", NEEDLE_G_KV8_LOGITS + i * NEEDLE_G_OUT_VOCAB,
                  NEEDLE_G_OUT_VOCAB, &needle_trace_state.logits);
        cmp_vec("final_norm", m.state.r1, NEEDLE_G_KV8_FINAL_NORM + i * NEEDLE_G_D_MODEL,
                NEEDLE_G_D_MODEL, 1e-5f, 1.0f);
    }
    needle_trace_on = 0;

    cmp_vec("logits KV8", got_logits, NEEDLE_G_KV8_LOGITS,
            NEEDLE_G_TOKENS_LEN * NEEDLE_G_OUT_VOCAB, 5e-5f, 1.0f);
    float off_error = 0.0f;
    for (i = 0; i < NEEDLE_G_KV_OFF_LOGITS_LEN; i++)
        off_error = fmaxf(off_error, fabsf(got_logits[i] - NEEDLE_G_KV_OFF_LOGITS[i]));
    printf("  negative control: C KV8 vs kv_off logits max abs %.8g\n", (double)off_error);
    check(off_error > 1e-3f, "KV-off must not match the KV8 runtime");

    // ---- argmax, exactly --------------------------------------------------
    for (i = 0; i < NEEDLE_G_TOKENS_LEN; i++) {
        int best = 0;
        const float *row = got_logits + (size_t)i * NEEDLE_G_OUT_VOCAB;
        for (p = 1; p < NEEDLE_G_OUT_VOCAB; p++) if (row[p] > row[best]) best = p;
        printf("  argmax pos %d: runtime %d golden %d\n", i, best, NEEDLE_G_KV8_ARGMAX_ALL[i]);
        check_eq_int(best, NEEDLE_G_KV8_ARGMAX_ALL[i], "argmax per position");
    }

    // ---- engram hash indices, exactly ------------------------------------
    check_eq_int(needle_trace_engram_count,
                 NEEDLE_G_TOKENS_LEN * NEEDLE_G_NUM_ENGRAM_TABLES, "engram index count");
    for (i = 0; i < needle_trace_engram_count && i < NEEDLE_G_KV8_ENGRAM_INDICES_LEN; i++) {
        if (needle_trace_engram_indices[i] != NEEDLE_G_KV8_ENGRAM_INDICES[i]) {
            printf("FAIL: engram index %d got %d want %d\n", i,
                   needle_trace_engram_indices[i], NEEDLE_G_KV8_ENGRAM_INDICES[i]);
            failures++;
        }
        checks++;
    }
    if (failures == 0) printf("  ok : engram indices match (%d)\n",
                              needle_trace_engram_count);

    // Reset must clear every layer's history, without overrunning the two
    // scale arrays into the next allocation (sampler scratch).
    const int qkv_width = NEEDLE_G_NUM_HEADS * NEEDLE_G_QK_HEAD_DIM
                        + NEEDLE_G_NUM_KV_HEADS * (NEEDLE_G_QK_HEAD_DIM + NEEDLE_G_V_HEAD_DIM);
    const int last = NEEDLE_G_NUM_LAYERS * NEEDLE_G_QKV_CONV_TAPS * qkv_width - 1;
    m.state.qkv_hist[last] = 1.0f;
    m.state.topk[0] = 123;
    needle_reset(&m);
    check(m.state.qkv_hist[last] == 0.0f, "reset clears all layers");
    check_eq_int(m.state.topk[0], 123, "reset preserves sampler bounds");
    check(needle_forward(&m, NEEDLE_G_VOCAB_SIZE, 0) == NULL, "reject invalid token");
    check(needle_forward(&m, 1, NEEDLE_G_MAX_SEQ_LEN) == NULL, "reject invalid position");
    float *first = needle_forward(&m, NEEDLE_G_TOKENS[0], 0);
    check(first && memcmp(first, got_logits, NEEDLE_G_OUT_VOCAB * sizeof(float)) == 0,
          "reset reproduces the first token exactly");

    printf("needle_forward_test: %d checks, %d failures\n", checks, failures);
    printf("needle_forward_test: %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
