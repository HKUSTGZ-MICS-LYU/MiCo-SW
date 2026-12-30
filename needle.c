// ---------------------------------------------------------------------------
// needle.c -- single-file bare-metal inference runtime for Cactus-Compute's
//             Needle 3 "Laddered Simple Attention Network".
//
// Style follows project/llama2.c: one translation unit holding the container
// parser, the weight map, the forward pass, the SentencePiece BPE tokenizer,
// the sampler and main().  There is no filesystem and no runtime loader: the
// whole ~35 MB .cact archive (header + codebooks + nameless directory + blobs)
// is fused into .rodata by NEEDLE_INCLUDE_FILE and read in place.
//
// Section numbers refer to the historical Needle 3 porting notes. See
// NEEDLE.md for the host baseline. The Python sides validated against the shipped
// archive are MiCoCQ.py (Cactus Quants) and MiCoCact.py (container plus the
// positional tensor order that needle_walk() reproduces).
//
// Archive layout (all little-endian, offset 0):
//   196 B   header     = 48 x u32 followed by one f32 (rope_theta)
//   112 B   codebooks  = cb_len(28) x f32, the 2-, 3- and 4-bit codebooks
//   44*n    directory  = {u8 dtype, u8 ndim, u16 pad, u32 shape[4],
//                         u64 offset, u64 nbytes, u32 group, u32 bits}
//   ...     blobs      = 64 B aligned; dtype 1 FP16 / 2 FP32 / 3 CQ / 4 RAW
//
// The directory record is 44 bytes with u64 fields at byte offset 20, so every
// read goes through rd_u32/rd_u64/rd_f32 byte-wise: a struct copy would be
// padded to 48 bytes by the compiler and read garbage.
// ---------------------------------------------------------------------------

#ifdef RISCV_VEXII
#include "sim_stdlib.h"
#ifdef SPRAM
#include "scratchpad.h"
#endif
#else
#include <stdio.h>
#include <stdlib.h>
#endif

#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <string.h>

#include "needle_config.h"
#include "nn.h"
#include "profile.h"
#ifndef CACTUS_QK_BATCH
#define CACTUS_QK_BATCH 0
#endif
// A 48-byte query needs a zero tail for two 256-bit or one 512-bit DOT.
// Only callers that can prove all 64 K bytes readable may widen the dot.
#if CACTUS_QK_BATCH && defined(VLEN) && (VLEN == 256 || VLEN == 512)
#define NEEDLE_QK_PAD 16
#else
#define NEEDLE_QK_PAD 0
#endif
#if defined(NEEDLE_MICO_QK) || CACTUS_QK_BATCH
#include "mico_qnn.h"
#endif

// ---------------------------------------------------------------------------
// Archived payload
// ---------------------------------------------------------------------------
//
// Fused unconditionally (a test that #includes this file needs the blob too),
// but the asm is emitted once: a second inclusion in the same translation unit
// would define needle_cact_start twice.

#ifndef NEEDLE_CACT_BLOB_DEFINED
#define NEEDLE_CACT_BLOB_DEFINED 1
NEEDLE_INCLUDE_FILE(".rodata", NEEDLE_CACT, needle_cact);
#endif

extern const uint8_t needle_cact_start[];
extern const uint8_t needle_cact_end[];

// ---------------------------------------------------------------------------
// Cactus Quants kernel selection
// ---------------------------------------------------------------------------
//
// NEEDLE_CQ_MODE_ROW    -- row-wise activation quantisation (default baseline).
// NEEDLE_CQ_MODE_MICO   -- MiCo-Lib's MiCo_CQ_MatMul. -DNEEDLE_CQ_MICO.
// NEEDLE_CQ_MODE_LOCAL  -- this file's own bounded-LUT kernel, see
//                          needle_cq_rows_lut().  -DNEEDLE_CQ_LOCAL.
// NEEDLE_CQ_MODE_SCALAR -- scalar reference decoder, no LUT, so a numeric bug
//                          can be bisected without touching the fast path.
//                          -DNEEDLE_CQ_SCALAR.

#define NEEDLE_CQ_MODE_MICO 1
#define NEEDLE_CQ_MODE_LOCAL 2
#define NEEDLE_CQ_MODE_SCALAR 3
#define NEEDLE_CQ_MODE_DEQUANT 4
// Reference path: per-row
// int8 activation fake-quantisation against CQ weights dequantised one row at
// a time, so it needs O(in) scratch instead of the whole fp32 matrix.
#define NEEDLE_CQ_MODE_ROW 5

#if defined(NEEDLE_CQ_ROW)
#define NEEDLE_CQ_MODE NEEDLE_CQ_MODE_ROW
#elif defined(NEEDLE_CQ_DEQUANT)
// Diagnostic only: materialise every CQ matrix as fp32 at init and run a plain
// fp32 matmul with per-row int8 activation quantisation, i.e. byte-for-byte the
// reference `quant=True` path.  It needs out*in*4 bytes per CQ tensor, which
// fits the tiny fixture but not the shipped archive (arena refusal is the
// documented outcome there).
#define NEEDLE_CQ_MODE NEEDLE_CQ_MODE_DEQUANT
#elif defined(NEEDLE_CQ_SCALAR)
#define NEEDLE_CQ_MODE NEEDLE_CQ_MODE_SCALAR
#elif defined(NEEDLE_CQ_LOCAL)
#define NEEDLE_CQ_MODE NEEDLE_CQ_MODE_LOCAL
#elif defined(NEEDLE_CQ_MICO)
#include "mico_cq.h"
#define NEEDLE_CQ_MODE NEEDLE_CQ_MODE_MICO
#else
// LUT paths instead round rotated activations per 128-lane group. Treat them
// as different policies, not drop-in numerical replacements for ROW.
#define NEEDLE_CQ_MODE NEEDLE_CQ_MODE_ROW
#endif

// ---------------------------------------------------------------------------
// Bounded compile-time workspaces
// ---------------------------------------------------------------------------

#define NEEDLE_MAX_LAYERS 64
#define NEEDLE_MAX_ENGRAM_SITES 16
#define NEEDLE_MAX_ENGRAM_ORDERS 4
#define NEEDLE_MAX_MARKERS 32
#define NEEDLE_MAX_LANES 64
#define NEEDLE_HADA_MAX 4096
#ifndef NEEDLE_DEQ_MAX_IN
#define NEEDLE_DEQ_MAX_IN 4096
#endif

#define NEEDLE_DIR_RECORD_BYTES 44
#define NEEDLE_HEADER_BYTES 196

#define NEEDLE_DTYPE_FP16 1
#define NEEDLE_DTYPE_FP32 2
#define NEEDLE_DTYPE_CQ 3
#define NEEDLE_DTYPE_RAW 4

#define NEEDLE_TAG 0x05E12A84u
#define NEEDLE_TAG_NEEDLE2 0x05E12A83u

// Functions that are only reachable from main() (and therefore unused when a
// test includes this file with NEEDLE_NO_MAIN) or from the trace path.
#define NEEDLE_UNUSED __attribute__((unused))

// LUT workspace: NEEDLE_LUT_GROUPS activation groups of 128 lanes, each lane
// holding 2^bits int32 entries (16, the 4-bit worst case).  Bounded and static;
// only the LOCAL kernel path uses it.
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_LOCAL
static int32_t needle_lut_workspace[(size_t)NEEDLE_LUT_GROUPS * 128u * 16u];
#endif

// Escaped prompt text for the tokenizer: every space becomes the 3-byte U+2581
// meta symbol, plus a 3-byte dummy prefix.
#ifndef NEEDLE_NO_TOKENIZER
static char needle_encode_scratch[NEEDLE_MAX_PROMPT * 3 + 16];
#endif

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static float rd_f32(const uint8_t *p) {
    union { uint32_t u; float f; } v;
    v.u = rd_u32(p);
    return v.f;
}

// IEEE-754 binary16 -> binary32.  Subnormals, +/-inf, NaN and signed zero are
// handled explicitly; a bare-metal target without the F/D extension has no
// hardware half precision.  This fallback is only compiled when the MiCo-Lib
// helper is unavailable (the header's MiCo_fp16_to_f32 is preferred).
#if NEEDLE_CQ_MODE != NEEDLE_CQ_MODE_MICO
static float needle_f16_to_f32_soft(uint16_t h) {
    uint32_t sign = (uint32_t)(h >> 15) << 31;
    uint32_t exp = (uint32_t)(h >> 10) & 0x1Fu;
    uint32_t man = (uint32_t)h & 0x3FFu;
    union { uint32_t u; float f; } v;
    if (exp == 0) {
        if (man == 0) { v.u = sign; return v.f; }
        {
            int e = -1;
            do { man <<= 1; e++; } while ((man & 0x400u) == 0);
            man &= 0x3FFu;
            v.u = sign | ((uint32_t)(127 - 15 - e) << 23) | (man << 13);
            return v.f;
        }
    }
    if (exp == 0x1Fu) {
        v.u = sign | 0x7F800000u | (man << 13);
        return v.f;
    }
    v.u = sign | ((exp + (127u - 15u)) << 23) | (man << 13);
    return v.f;
}
#endif // !NEEDLE_CQ_MODE_MICO

static float needle_f16_to_f32(uint16_t h) {
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_MICO
    return MiCo_fp16_to_f32(h);
#else
    return needle_f16_to_f32_soft(h);
#endif
}

// Guarded sigmoid: the shipped attn_gate logits are ~104, so an unguarded
// expf(-x) path would be fine but expf(x) would overflow.
static float needle_sigmoid(float x) {
    if (x >= 0.0f) {
        float e = expf(-x);
        return 1.0f / (1.0f + e);
    } else {
        float e = expf(x);
        return e / (1.0f + e);
    }
}

static float needle_silu(float x) { return x * needle_sigmoid(x); }

static size_t needle_align64(size_t n) { return (n + 63u) & ~(size_t)63u; }

// In-place normalised fast Walsh-Hadamard transform: y = x @ H with H the
// Sylvester matrix scaled by 1/sqrt(n).  Identical butterfly and normalisation
// to MiCoCQ.fwht / MiCoCQ.hadamard.
static void needle_fwht(float *x, int n) {
    for (int h = 1; h < n; h <<= 1) {
        for (int i = 0; i < n; i += (h << 1)) {
            for (int j = 0; j < h; j++) {
                float a = x[i + j];
                float b = x[i + j + h];
                x[i + j] = a + b;
                x[i + j + h] = a - b;
            }
        }
    }
    {
        float s = 1.0f / sqrtf((float)n);
        for (int i = 0; i < n; i++) x[i] *= s;
    }
}

// Zero-centred RMSNorm (doc 4.2): y = (1 + scale) * x / sqrt(mean(x^2) + 1e-6).
// `scale` is the raw stored parameter and may be negative.
static void needle_zcrmsnorm_row(float *y, const float *x, const float *scale, int n) {
    Tensor2D_F32 ty, tx;
    Tensor1D_F32 ts;
    if (n <= 0) return;
    ty.shape[0] = 1; ty.shape[1] = (size_t)n; ty.data = y;
    tx = ty; tx.data = (float *)(void *)x;
    ts.shape[0] = (size_t)n; ts.data = (float *)(void *)scale;
    MiCo_zcrmsnorm2d_f32(&ty, &tx, scale ? &ts : NULL, 1e-6f);
}

// architecture._rms_unit: x / sqrt(mean(x^2) + 1e-6), no scale.
static void needle_rms_unit(float *y, const float *x, int n) {
    needle_zcrmsnorm_row(y, x, NULL, n);
}

// ---------------------------------------------------------------------------
// Container types
// ---------------------------------------------------------------------------

typedef struct {
    uint32_t tag;
    uint32_t num_tensors;
    uint32_t cb_len;
    uint32_t kv_window;
    uint32_t kv_bits;
    uint32_t vocab_size;
    uint32_t out_vocab;
    uint32_t d_model;
    uint32_t num_heads;
    uint32_t num_kv_heads;
    uint32_t num_layers;
    uint32_t qk_head_dim;
    uint32_t v_head_dim;
    uint32_t max_seq_len;
    uint32_t hada_n;
    uint32_t mhc_lanes;
    uint32_t sliding_window;
    uint32_t global_mask_lo;
    uint32_t global_mask_hi;
    uint32_t qkv_conv_taps;
    uint32_t engram_slots;
    uint32_t engram_sub_dim;
    uint32_t num_engram_tables;
    uint32_t engram_conv_taps;
    uint32_t engram_conv_dilation;
    uint32_t engram_seed_heads;
    uint32_t num_engram_orders;
    uint32_t orders[NEEDLE_MAX_ENGRAM_ORDERS];
    uint32_t num_engram_sites;
    uint32_t sites[NEEDLE_MAX_ENGRAM_SITES];
    float rope_theta;
    const float *codebooks;
} NeedleHeader;

typedef struct {
    uint8_t dtype;
    uint8_t ndim;
    uint16_t pad;
    uint32_t shape[4];
    uint64_t offset;
    uint64_t nbytes;
    uint32_t group;
    uint32_t bits;
} NeedleRecord;

// A Cactus Quants matrix.  `packed` and `norms` point straight into .rodata;
// norms stay fp16 and are converted on the fly (materialising fp32 norms would
// cost 2.2 MB for the engram tables alone).
typedef struct {
    const uint8_t *packed;
    const uint16_t *norms;
    const float *codebook;
    float *deq;              // DEQUANT mode: materialised [out, in] fp32 weights
    int out;
    int in;
    int in_pad;
    int group;
    int bits;
    int norms_per_row;
    int packed_row_bytes;
    int fast;
} NeedleCq;

typedef struct {
    float *norm_in;                   // [d_model]
    NeedleCq q_proj, k_proj, v_proj;
    float *q_taps, *k_taps, *v_taps;  // [taps][heads*head_dim]
    float *q_norm, *k_norm;           // [qk_head_dim]
    NeedleCq gate_proj, out_proj;
    float *post_norm;                 // [d_model]
    float *attn_gate;                 // [1], raw pre-sigmoid logit
    float *pre_hada;                  // [d_model]
    float *d1, *d2, *b2, *d3, *d4;    // [hada_n]
    float *w1a, *w1b, *w2a, *w2b, *w3a, *w3b; // [b][b]
    float *cond_v;                    // [d_model][8]
    float *cond_u;                    // [8][hada_n]
} NeedleLayer;

typedef struct {
    NeedleLayer layer[NEEDLE_MAX_LAYERS];
    NeedleCq embedding;               // [vocab, d_model], also the tied head
    float *mhc_a_pre, *mhc_a_post, *mhc_a_res; // [num_layers]
    float *mhc_b_pre, *mhc_b_post;             // [num_layers][lanes]
    float *mhc_b_res;                          // [num_layers][lanes][lanes]
    NeedleCq mhc_phi_pre, mhc_phi_post, mhc_phi_res;
    int *hada_p1, *hada_p2;           // gather indices, [hada_n]
    NeedleCq engram_tables[NEEDLE_MAX_ENGRAM_SITES];
    NeedleCq engram_key_proj[NEEDLE_MAX_ENGRAM_SITES];
    NeedleCq engram_value_proj[NEEDLE_MAX_ENGRAM_SITES];
    float *engram_taps[NEEDLE_MAX_ENGRAM_SITES]; // [taps][d_model]
    float *final_norm;                // [d_model]
} NeedleWeights;

typedef struct {
    const uint8_t *blob;
    size_t blob_len;
    uint32_t n_pieces, pad_id, eos_id, bos_id, unk_id;
    int add_dummy_prefix, byte_fallback;
    const char **piece;               // NUL-terminated copies, [n_pieces]
    uint16_t *piece_len;
    float *score;
    uint8_t *type;
    int32_t *sorted;                  // piece ids sorted by piece string
    int16_t *byte_id;                 // [256] TK_BYTE token per byte, or -1
    int marker[NEEDLE_MAX_MARKERS];
    const char *marker_str[NEEDLE_MAX_MARKERS];
    int n_markers;
} NeedleTokenizer;

typedef struct {
    float *lane;      // [lanes][d_model] residual stream
    float *flat;      // [lanes*d_model]
    float *nx;        // [lanes*d_model] rms_unit of the flattened stream
    float *emb;       // [d_model]
    float *u;         // [d_model] block input
    float *blk;       // [d_model] block output
    float *r1;        // [d_model]
    float *xn;        // [d_model]
    float *engram_vraw, *engram_tapv; // [d_model]
    float *engram_inject;             // [d_model] engram injection delta
    float *hada_z, *hada_t, *cond;    // [hada_n]
    float *cond_logits;               // [8]
    float *mhc_dot;                   // [lanes]
    float *mhc_res, *hres;            // [lanes*lanes]
    float *mhc_new;                   // [lanes][d_model]
    float *q, *k, *v;                 // [n_heads*qk], [n_kv*qk], [n_kv*v]
    float *q_t, *k_t, *v_t;           // tapped
    float *qkv_hist;                  // [taps][q|k|v]
    float *att;                       // [num_heads][ctx]
    float *attn_out;                  // [num_heads*v_head_dim]
    float *gate_out;                  // [d_model]
    float *rope_cos, *rope_sin;       // [ctx][qk_head_dim/2]
    int8_t *q_i8;                     // [num_heads*qk_head_dim]
    float *q_scale;                   // [num_heads]
    int8_t *kv;                       // [layers][ctx][n_kv*(qk+v)]
    float *kv_k_scale;                // [layers][ctx][n_kv]
    float *kv_v_scale;                // [layers][ctx][n_kv]
    int *tokens;                      // [ctx]
    float *engram_e;                  // [num_tables*sub_dim]
    float *engram_k, *engram_v;       // [sites][d_model]
    float *engram_vhist;              // [sites][taps*dilation][d_model]
    float *logits;                    // [out_vocab]
    int *topk;                        // sampler scratch, [out_vocab]
} NeedleState;

typedef struct {
    NeedleHeader header;
    NeedleWeights weights;
    NeedleTokenizer tokenizer;
    NeedleState state;
    const uint8_t *archive;
    size_t archive_bytes;
    size_t fp32_bytes;                // measured during walk pass 0
    size_t deq_bytes;                 // DEQUANT mode: measured during walk pass 0
    size_t required_bytes;            // total measured requirement
    int lut_groups;
} Needle;

// ---------------------------------------------------------------------------
// Arena
// ---------------------------------------------------------------------------

static uint8_t needle_arena[NEEDLE_ARENA_KB * 1024] __attribute__((aligned(64)));

typedef struct {
    size_t fp32;
    size_t hada_perm;
    size_t tokenizer;
    size_t logits;
    size_t stream;
    size_t work;
    size_t hada;
    size_t mhc;
    size_t qkv;
    size_t attention;
    size_t engram;
    size_t tokens;
    size_t kv_cache;
    size_t kv_scales;
    size_t rope;
    size_t topk;
    size_t misc;
    size_t deq;
} NeedleSizes;

typedef struct {
    const char *name;
    size_t bytes;
} NeedleConsumer;

static void needle_sizes_fill(const Needle *m, NeedleSizes *S) {
    const NeedleHeader *h = &m->header;
    size_t D = (size_t)h->d_model;
    size_t lanes = (size_t)h->mhc_lanes;
    size_t nC = lanes * D;
    size_t L = (size_t)h->num_layers;
    size_t ctx = (size_t)NEEDLE_CTX;
    size_t sites = (size_t)h->num_engram_sites;
    size_t taps = (size_t)h->qkv_conv_taps;
    size_t qkv_elems = (size_t)h->num_heads * h->qk_head_dim
                     + (size_t)h->num_kv_heads * (h->qk_head_dim + h->v_head_dim);
    size_t per_kv = (size_t)h->num_kv_heads * (h->qk_head_dim + h->v_head_dim);
    size_t tok_tables = needle_align64((size_t)h->vocab_size * sizeof(char *))
                      + needle_align64((size_t)h->vocab_size * sizeof(uint16_t))
                      + needle_align64((size_t)h->vocab_size * sizeof(float))
                      + needle_align64((size_t)h->vocab_size * sizeof(uint8_t))
                      + needle_align64((size_t)h->vocab_size * sizeof(int32_t))
                      + needle_align64(256u * sizeof(int16_t));

    S->fp32 = needle_align64(m->fp32_bytes);
    S->hada_perm = needle_align64(2u * (size_t)h->hada_n * sizeof(int));
#ifdef NEEDLE_NO_TOKENIZER
    // Fixture archives (project/tests/data/needle_tiny.cact) carry a placeholder
    // RAW attachment instead of a SentencePiece dump; the runtime then accepts
    // token ids only, and pad_id stays 0.
    S->tokenizer = 0;
    (void)tok_tables;
#else
    S->tokenizer = needle_align64(tok_tables + m->tokenizer.blob_len);
#endif
    S->logits = needle_align64((size_t)h->out_vocab * sizeof(float));
    S->stream = needle_align64(lanes * D * sizeof(float));
    S->work = needle_align64((nC * 2u + D * 10u) * sizeof(float));
    S->hada = needle_align64(((size_t)h->hada_n * 3u + 8u) * sizeof(float));
    S->mhc = needle_align64((lanes + lanes * lanes * 2u + lanes * D) * sizeof(float));
    // q/k/v, their tapped copies, and one causal-tap history ring per layer.
    S->qkv = needle_align64(qkv_elems * (2u + L * taps) * sizeof(float));
    S->attention = needle_align64(((size_t)h->num_heads * ctx
                                   + (size_t)h->num_heads * h->v_head_dim + D
                                   + (size_t)h->num_heads * h->qk_head_dim
                                   + (size_t)h->num_heads
                                   + 2u * ctx * ((size_t)h->qk_head_dim / 2u)) * sizeof(float));
    S->engram = needle_align64(((size_t)h->num_engram_tables * h->engram_sub_dim
                                + D * 2u) * sizeof(float)
                               + sites * (D * 2u
                                          + (size_t)h->engram_conv_taps
                                            * h->engram_conv_dilation * D) * sizeof(float));
    S->tokens = needle_align64(ctx * sizeof(int));
    S->kv_cache = needle_align64(L * ctx * per_kv);
    S->kv_scales = needle_align64(2u * L * ctx * (size_t)h->num_kv_heads * sizeof(float));
    S->rope = 0; // folded into attention
    S->topk = needle_align64((size_t)h->out_vocab * sizeof(int));
    S->misc = needle_align64(4096);
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
    S->deq = needle_align64(m->deq_bytes);
#else
    S->deq = 0;
#endif
}

static size_t needle_sizes_total(const NeedleSizes *S) {
    return S->fp32 + S->hada_perm + S->tokenizer + S->logits + S->stream
         + S->work + S->hada + S->mhc + S->qkv + S->attention + S->engram
         + S->tokens + S->kv_cache + S->kv_scales + S->rope + S->topk + S->misc
         + S->deq;
}

static void needle_arena_fail(const NeedleSizes *S) {
    static const NeedleConsumer list[] = {
        {"fp32-copies", 0}, {"hada-perm", 0}, {"tokenizer", 0}, {"logits", 0},
        {"lane-stream", 0}, {"work", 0}, {"hadamard", 0}, {"mhc", 0},
        {"qkv", 0}, {"attention", 0}, {"engram", 0}, {"tokens", 0},
        {"kv-cache", 0}, {"kv-scales", 0}, {"rope", 0}, {"sampler", 0},
        {"misc", 0}, {"dequantised-weights", 0},
    };
    NeedleConsumer tab[sizeof(list) / sizeof(list[0])];
    const char *dom = "?";
    size_t domb = 0, total = 0;
    for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) tab[i] = list[i];
    tab[0].bytes = S->fp32;        tab[1].bytes = S->hada_perm;
    tab[2].bytes = S->tokenizer;   tab[3].bytes = S->logits;
    tab[4].bytes = S->stream;      tab[5].bytes = S->work;
    tab[6].bytes = S->hada;        tab[7].bytes = S->mhc;
    tab[8].bytes = S->qkv;         tab[9].bytes = S->attention;
    tab[10].bytes = S->engram;     tab[11].bytes = S->tokens;
    tab[12].bytes = S->kv_cache;   tab[13].bytes = S->kv_scales;
    tab[14].bytes = S->rope;       tab[15].bytes = S->topk;
    tab[16].bytes = S->misc;
    tab[17].bytes = S->deq;
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        total += tab[i].bytes;
        if (tab[i].bytes > domb) { domb = tab[i].bytes; dom = tab[i].name; }
    }
    printf("needle: static arena too small.\n");
    printf("  required %lu B, budget %lu B (NEEDLE_ARENA_KB=%d), shortfall %lu B\n",
           (unsigned long)total, (unsigned long)sizeof(needle_arena), NEEDLE_ARENA_KB,
           (unsigned long)(total - sizeof(needle_arena)));
    printf("  dominant consumer: %s (%lu B)\n", dom, (unsigned long)domb);
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        printf("    %-14s %10lu B\n", tab[i].name, (unsigned long)tab[i].bytes);
    printf("  raise NEEDLE_ARENA_KB, lower NEEDLE_CTX, or use a sliced rung.\n");
}

// ---------------------------------------------------------------------------
// Directory walk
// ---------------------------------------------------------------------------
//
// The directory is nameless: position is the contract.  needle_walk reproduces
// MiCoCact.tensor_names() and the dtype/bits pattern of the released archive and
// refuses rather than guesses.  Pass 0 validates and measures the fp32 copies
// of the FP16 records (every other buffer is a function of the header); pass 1
// binds pointers and converts.

static int needle_fail(const Needle *m, int idx, const char *what, const char *why) {
    (void)m;
    printf("needle: directory position %d (%s): %s\n", idx, what, why);
    return -1;
}

static NeedleRecord needle_record(const NeedleHeader *h, const uint8_t *base, int idx) {
    const uint8_t *p = base + NEEDLE_HEADER_BYTES + (size_t)h->cb_len * 4u
                     + (size_t)idx * NEEDLE_DIR_RECORD_BYTES;
    NeedleRecord r;
    r.dtype = p[0];
    r.ndim = p[1];
    r.pad = rd_u16(p + 2);
    for (int i = 0; i < 4; i++) r.shape[i] = rd_u32(p + 4 + 4 * i);
    r.offset = rd_u64(p + 20);
    r.nbytes = rd_u64(p + 28);
    r.group = rd_u32(p + 36);
    r.bits = rd_u32(p + 40);
    return r;
}

typedef struct {
    uint8_t *fp32_cur;
    uint8_t *perm_cur;
    uint8_t *deq_cur;
    int pass;
} NeedleWalkCtx;

#ifdef NEEDLE_MODAL_TENSORS
// A generated, validated modality tail replaces the Needle probe heads.
static int needle_modal_bind(Needle *m, NeedleWalkCtx *ctx, int first);
static void needle_cross(Needle *m, int layer);
#endif

// Defined with the CQ kernels below; forward-declared for the walk.
static void needle_cq_row_dequant(float *dst, const NeedleCq *w, int row);
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
static void needle_cq_materialise(NeedleCq *w, float *dst);
#endif

// A searched archive may assign CQ2 or CQ4 independently to each matrix.
// Never infer its width or the offset of its norms from the projection name.
#define WALK_CQ(m, pass, idx, name, dest, rows, cols)                                 \
    do {                                                                             \
        NeedleRecord rec_ = needle_record(&(m)->header, (m)->archive, (idx));         \
        if (rec_.dtype != NEEDLE_DTYPE_CQ)                                           \
            return needle_fail((m), (idx), (name), "expected CQ");                    \
        if (rec_.group != 128)                                                        \
            return needle_fail((m), (idx), (name), "group != 128");                   \
        if (rec_.bits != 2 && rec_.bits != 4)                                         \
            return needle_fail((m), (idx), (name), "unsupported CQ width");           \
        if (rec_.ndim != 2 || rec_.shape[0] != (uint32_t)(rows) ||                     \
            rec_.shape[1] != (uint32_t)(cols))                                        \
            return needle_fail((m), (idx), (name), "CQ geometry mismatch");            \
        {                                                                             \
            int in_ = (int)rec_.shape[1];                                             \
            int in_pad_ = (in_ + 127) / 128 * 128;                                    \
            uint64_t want_ = (uint64_t)rec_.shape[0] * (uint64_t)(in_pad_ * (int)rec_.bits / 8) \
                           + (uint64_t)rec_.shape[0] * (uint64_t)(in_pad_ / 128) * 2u; \
            if (want_ != rec_.nbytes)                                                 \
                return needle_fail((m), (idx), (name), "CQ nbytes formula mismatch");  \
        }                                                                             \
        if ((pass) == 0) {                                                            \
            NEEDLE_CQ_MEASURE_DEQ(m, rec_);                                           \
        } else {                                                                      \
            needle_cq_bind(&(dest), &(m)->header, (m)->archive, &rec_);               \
            NEEDLE_CQ_BIND_DEQ(dest, ctx, m);                                         \
        }                                                                             \
    } while (0)

#define WALK_FP16(m, pass, idx, name, nelem, dest)                                    \
    do {                                                                              \
        NeedleRecord rec_ = needle_record(&(m)->header, (m)->archive, (idx));          \
        if (rec_.dtype != NEEDLE_DTYPE_FP16)                                          \
            return needle_fail((m), (idx), (name), "expected fp16");                   \
        if ((uint64_t)(nelem) * 2u != rec_.nbytes)                                    \
            return needle_fail((m), (idx), (name), "fp16 element count mismatch");     \
        if ((pass) == 0) {                                                            \
            (m)->fp32_bytes += (size_t)(nelem) * sizeof(float);                        \
        } else {                                                                      \
            const uint16_t *src_ = (const uint16_t *)(const void *)((m)->archive + rec_.offset); \
            float *dst_ = (float *)(void *)ctx->fp32_cur;                              \
            size_t i_;                                                                \
            ctx->fp32_cur += (size_t)(nelem) * sizeof(float);                          \
            for (i_ = 0; i_ < (size_t)(nelem); i_++)                                  \
                dst_[i_] = needle_f16_to_f32(src_[i_]);                               \
            (dest) = dst_;                                                            \
        }                                                                             \
    } while (0)

#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
#define NEEDLE_CQ_MEASURE_DEQ(m, rec_)                                                \
    do { (m)->deq_bytes += (size_t)(rec_).shape[0] * (size_t)(rec_).shape[1]          \
                            * sizeof(float); } while (0)
#define NEEDLE_CQ_BIND_DEQ(dest, ctx, m)                                             \
    do { (dest).deq = (float *)(void *)(ctx)->deq_cur;                               \
         needle_cq_materialise(&(dest), (dest).deq);                                 \
         (ctx)->deq_cur += (size_t)(dest).out * (size_t)(dest).in * sizeof(float); } \
    while (0)
#else
#define NEEDLE_CQ_MEASURE_DEQ(m, rec_) ((void)0)
#define NEEDLE_CQ_BIND_DEQ(dest, ctx, m) ((void)0)
#endif

static void needle_cq_bind(NeedleCq *w, const NeedleHeader *h, const uint8_t *blob,
                           const NeedleRecord *rec) {
    int in = (int)rec->shape[1];
    int out = (int)rec->shape[0];
    int group = (int)rec->group;
    int bits = (int)rec->bits;
    int in_pad = ((in + group - 1) / group) * group;
    int row_bytes = in_pad * bits / 8;
    int cb_off = (bits == 2) ? 0 : (bits == 3) ? 4 : 12;
    w->packed = blob + rec->offset;
    w->norms = (const uint16_t *)(const void *)(blob + rec->offset
                                                 + (size_t)out * (size_t)row_bytes);
    w->codebook = h->codebooks + cb_off;
    w->out = out;
    w->in = in;
    w->in_pad = in_pad;
    w->group = group;
    w->bits = bits;
    w->norms_per_row = in_pad / group;
    w->packed_row_bytes = row_bytes;
    w->fast = (bits == 2 || bits == 4);
    w->deq = NULL;
}

static int needle_walk(Needle *m, NeedleWalkCtx *ctx) {
    const uint8_t *blob = m->archive;
    const NeedleHeader *h = &m->header;
    NeedleWeights *w = &m->weights;
    int pass = ctx->pass;
    int idx = 0;
    int taps = (int)h->qkv_conv_taps;
    int D = (int)h->d_model;
    int qdim = (int)h->num_heads * (int)h->qk_head_dim;
    int kdim = (int)h->num_kv_heads * (int)h->qk_head_dim;
    int vdim = (int)h->num_kv_heads * (int)h->v_head_dim;
    // architecture._hada_blocks: b = 1 << ((n-1).bit_length() / 2), i.e. the
    // Monarch factor is the square root of the padded width (32x32 at n=1024).
    int hb1 = 1 << ((32 - __builtin_clz((unsigned)h->hada_n - 1u)) / 2);
    int hb2 = (int)h->hada_n / hb1;
    size_t ba = (size_t)hb1 * (size_t)hb1;
    size_t bb = (size_t)hb2 * (size_t)hb2;

    WALK_CQ(m, pass, idx, "embedding", w->embedding, h->vocab_size, D);
    idx++;

    for (uint32_t l = 0; l < h->num_layers; l++) {
        NeedleLayer *wl = &w->layer[l];
        WALK_FP16(m, pass, idx, "norm_in", D, wl->norm_in); idx++;
        WALK_CQ(m, pass, idx, "q_proj", wl->q_proj, qdim, D); idx++;
        WALK_CQ(m, pass, idx, "k_proj", wl->k_proj, kdim, D); idx++;
        WALK_CQ(m, pass, idx, "v_proj", wl->v_proj, vdim, D); idx++;
        if (taps > 0) {
            WALK_FP16(m, pass, idx, "q_taps", (size_t)taps * (size_t)qdim, wl->q_taps); idx++;
            WALK_FP16(m, pass, idx, "k_taps", (size_t)taps * (size_t)kdim, wl->k_taps); idx++;
            WALK_FP16(m, pass, idx, "v_taps", (size_t)taps * (size_t)vdim, wl->v_taps); idx++;
        } else {
            wl->q_taps = wl->k_taps = wl->v_taps = NULL;
        }
        WALK_FP16(m, pass, idx, "q_norm", h->qk_head_dim, wl->q_norm); idx++;
        WALK_FP16(m, pass, idx, "k_norm", h->qk_head_dim, wl->k_norm); idx++;
        WALK_CQ(m, pass, idx, "gate_proj", wl->gate_proj, D, D); idx++;
        WALK_CQ(m, pass, idx, "out_proj", wl->out_proj, D, D); idx++;
        WALK_FP16(m, pass, idx, "post_norm", D, wl->post_norm); idx++;
        WALK_FP16(m, pass, idx, "attn_gate", 1, wl->attn_gate); idx++;
        WALK_FP16(m, pass, idx, "pre_hada", D, wl->pre_hada); idx++;
        WALK_FP16(m, pass, idx, "d1", h->hada_n, wl->d1); idx++;
        WALK_FP16(m, pass, idx, "d2", h->hada_n, wl->d2); idx++;
        WALK_FP16(m, pass, idx, "b2", h->hada_n, wl->b2); idx++;
        WALK_FP16(m, pass, idx, "d3", h->hada_n, wl->d3); idx++;
        WALK_FP16(m, pass, idx, "d4", h->hada_n, wl->d4); idx++;
        WALK_FP16(m, pass, idx, "w1a", ba, wl->w1a); idx++;
        WALK_FP16(m, pass, idx, "w1b", bb, wl->w1b); idx++;
        WALK_FP16(m, pass, idx, "w2a", ba, wl->w2a); idx++;
        WALK_FP16(m, pass, idx, "w2b", bb, wl->w2b); idx++;
        WALK_FP16(m, pass, idx, "w3a", ba, wl->w3a); idx++;
        WALK_FP16(m, pass, idx, "w3b", bb, wl->w3b); idx++;
        WALK_FP16(m, pass, idx, "cond_v", (size_t)D * 8u, wl->cond_v); idx++;
        WALK_FP16(m, pass, idx, "cond_u", 8u * (size_t)h->hada_n, wl->cond_u); idx++;
    }
    if (idx != 1 + (int)h->num_layers * (taps ? 27 : 24))
        return needle_fail(m, idx, "layer block", "layer tensor count mismatch");

    WALK_FP16(m, pass, idx, "mhc_a_pre", h->num_layers, w->mhc_a_pre); idx++;
    WALK_FP16(m, pass, idx, "mhc_a_post", h->num_layers, w->mhc_a_post); idx++;
    WALK_FP16(m, pass, idx, "mhc_a_res", h->num_layers, w->mhc_a_res); idx++;
    WALK_FP16(m, pass, idx, "mhc_b_pre", (size_t)h->num_layers * h->mhc_lanes, w->mhc_b_pre); idx++;
    WALK_FP16(m, pass, idx, "mhc_b_post", (size_t)h->num_layers * h->mhc_lanes, w->mhc_b_post); idx++;
    WALK_FP16(m, pass, idx, "mhc_b_res",
              (size_t)h->num_layers * h->mhc_lanes * h->mhc_lanes, w->mhc_b_res); idx++;
    const uint32_t lane_rows = h->num_layers * h->mhc_lanes;
    const uint32_t lane_width = h->mhc_lanes * D;
    WALK_CQ(m, pass, idx, "mhc_phi_pre", w->mhc_phi_pre, lane_rows, lane_width); idx++;
    WALK_CQ(m, pass, idx, "mhc_phi_post", w->mhc_phi_post, lane_rows, lane_width); idx++;
    WALK_CQ(m, pass, idx, "mhc_phi_res", w->mhc_phi_res, lane_rows * h->mhc_lanes, lane_width); idx++;

    // hada_p1/p2 are FP32 index vectors, not weights (doc 4.5): they must be
    // permutations of 0..hada_n-1 and are converted to integer gather indices.
    for (int p = 0; p < 2; p++) {
        NeedleRecord rec = needle_record(h, blob, idx);
        const char *nm = (p == 0) ? "hada_p1" : "hada_p2";
        if (rec.dtype != NEEDLE_DTYPE_FP32 || rec.nbytes != (uint64_t)h->hada_n * 4u ||
            rec.shape[0] != h->hada_n)
            return needle_fail(m, idx, nm, "expected [hada_n] fp32");
        if (pass == 1) {
            const float *src = (const float *)(const void *)(blob + rec.offset);
            uint8_t seen[NEEDLE_HADA_MAX];
            int *dst;
            if (h->hada_n > NEEDLE_HADA_MAX)
                return needle_fail(m, idx, nm, "hada_n exceeds the runtime limit");
            if (p == 0) {
                w->hada_p1 = (int *)(void *)ctx->perm_cur;
                w->hada_p2 = w->hada_p1 + h->hada_n;
            }
            // Each record gets its own slot: writing both into the first slot
            // leaves hada_p2 all zeros and collapses the third Monarch result to
            // a constant vector (a near-DC logits offset).
            dst = w->hada_p1 + (size_t)p * h->hada_n;
            for (uint32_t i = 0; i < h->hada_n; i++) seen[i] = 0;
            for (uint32_t i = 0; i < h->hada_n; i++) {
                float v = src[i];
                if (!(v >= 0.0f && v < (float)h->hada_n))
                    return needle_fail(m, idx, nm, "permutation index out of range");
                int iv = (int)(v + 0.5f);
                if (v < 0.0f || v != (float)iv || iv >= (int)h->hada_n || seen[iv])
                    return needle_fail(m, idx, nm, "not a permutation of 0..hada_n-1");
                seen[iv] = 1;
                dst[i] = iv;
            }
        }
        idx++;
    }

    for (uint32_t s = 0; s < h->num_engram_sites; s++) {
        WALK_CQ(m, pass, idx, "engram.tables", w->engram_tables[s],
                h->num_engram_tables * h->engram_slots, h->engram_sub_dim);
        idx++;
        WALK_CQ(m, pass, idx, "engram.key_proj", w->engram_key_proj[s], D, D); idx++;
        WALK_CQ(m, pass, idx, "engram.value_proj", w->engram_value_proj[s], D, D); idx++;
        WALK_FP16(m, pass, idx, "engram.taps",
                  (size_t)h->engram_conv_taps * (size_t)D, w->engram_taps[s]); idx++;
    }

    WALK_FP16(m, pass, idx, "final_norm", D, w->final_norm); idx++;
#ifdef NEEDLE_MODAL_TENSORS
    if (needle_modal_bind(m, ctx, idx) != 0) return -1;
    idx += NEEDLE_MODAL_TENSORS;
#else
    {
        // heads.manifest, one code per probe head (2 = confidence).  The probe
        // heads are not part of the text forward pass; validate and skip them.
        NeedleRecord rec = needle_record(h, blob, idx);
        if (rec.dtype != NEEDLE_DTYPE_FP16 || rec.ndim != 1 || rec.shape[0] != 1 ||
            rec.nbytes != 2 || rd_u16(blob + rec.offset) != 0x4000u)
            return needle_fail(m, idx, "heads.manifest", "expected Needle confidence head (fp16 code 2)");
        idx++;
    }
    if ((int)h->num_tensors - idx < 1)
        return needle_fail(m, idx, "probe heads", "archive ends before the tokenizer");
    {
        int extra = (int)h->num_tensors - idx - 1; // minus the trailing RAW
        if (extra != 6)
            return needle_fail(m, idx, "probe heads", "tail does not match head layout");
        for (int k = 0; k < extra; k++) {
            static const char *nm[6] = {"probes", "gain", "query", "row_bias", "proj", "bias"};
            static const uint8_t dt[6] = {NEEDLE_DTYPE_CQ, NEEDLE_DTYPE_FP16,
                                          NEEDLE_DTYPE_CQ, NEEDLE_DTYPE_FP16,
                                          NEEDLE_DTYPE_CQ, NEEDLE_DTYPE_FP16};
            NeedleRecord rec = needle_record(h, blob, idx);
            if (rec.dtype != dt[k % 6])
                return needle_fail(m, idx, nm[k % 6], "unexpected probe-head dtype");
            if (rec.dtype == NEEDLE_DTYPE_CQ && rec.bits != 2 && rec.bits != 4)
                return needle_fail(m, idx, nm[k % 6], "unsupported probe-head CQ width");
            idx++;
        }
    }
#endif
    {
        NeedleRecord rec = needle_record(h, blob, idx);
        if (rec.dtype != NEEDLE_DTYPE_RAW)
            return needle_fail(m, idx, "tokenizer", "expected RAW");
        if (rec.offset + rec.nbytes > m->archive_bytes)
            return needle_fail(m, idx, "tokenizer", "blob outside the archive");
        m->tokenizer.blob = blob + rec.offset;
        m->tokenizer.blob_len = (size_t)rec.nbytes;
        idx++;
    }
    if (idx != (int)h->num_tensors) {
        printf("needle: directory walk consumed %d of %u records\n", idx, h->num_tensors);
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Cactus Quants
// ---------------------------------------------------------------------------
//
// Kernel arithmetic (LOCAL path); written out because the doc asks for it:
//
//   For one 128-lane activation group g of an [out, in] CQ matrix:
//     rot   = fwht(pad128(x_g))                 normalised Hadamard, 1/sqrt(128)
//     s     = max|rot| ; scale = s > 0 ? s/127 : 1
//     q[l]  = clamp(round(rot[l]/scale), -127, 127)
//     y[o] += norm[o,g] * scale * (1/CB_SCALE) *
//             sum_{l<128} CB[idx[o, g*128+l]] * q[l]
//   with the integer codebook CB[c] = round(codebook[c] * CB_SCALE).
//
// CB_SCALE = 2^18 is the largest power of two whose int32 accumulators cannot
// overflow: the widest shipped centroid is 0.242274 (4-bit), so |q|*CB <=
// 127*63510 = 8.07e6 and 128 lanes give 1.03e9 < 2^31.  The single division by
// CB_SCALE happens once per (output row, group) when the accumulator is folded
// back into the float output, so the inner loop is integer only.
//
// The LUT is per (lane, codebook entry): lut[l*2^bits + c] = q[l]*CB[c].  This
// costs 128*2^bits int32 per 128-lane group (2 KB at 2 bits, 8 KB at 4 bits)
// and is indexed with a shift and mask; the trade against T-MAC's 256-entry
// per-4-lane tables (which give one lookup per byte) is documented in the
// porting report.  NEEDLE_LUT_GROUPS groups are materialised at a time, which
// is the reduction tile width; the output side is accumulated in int32 blocks
// of NEEDLE_OUT_BLOCK rows.

#define NEEDLE_CB_SCALE (1 << 18)
#define NEEDLE_OUT_BLOCK 128

#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_LOCAL
static int32_t needle_cb_int(const float *codebook, int c) {
    float v = codebook[c] * (float)NEEDLE_CB_SCALE;
    return (int32_t)(v + (v >= 0.0f ? 0.5f : -0.5f));
}
#endif

// Unpack lane `i` of a continuous LSB-first index bitstream.
static int needle_cq_index(const uint8_t *row, int bits, int i) {
    if (bits == 2) return (row[i >> 2] >> ((i & 3) * 2)) & 3;
    if (bits == 4) return (row[i >> 1] >> ((i & 1) * 4)) & 15;
    {
        int bit = i * 3;
        int v = row[bit >> 3];
        if ((bit & 7) > 5) v |= (int)row[(bit >> 3) + 1] << 8;
        return (v >> (bit & 7)) & 7;
    }
}

// Rotate one 128-lane group with the normalised butterfly and quantise it to
// int8.  Returns the group scale; a zero group returns scale 0 and all-zero q,
// which contributes exactly zero.
// Only the LOCAL and SCALAR paths rotate+quantise per group; MICO delegates to
// MiCo_CQ_MatMul and ROW dequantises per row, so compiling it for those modes
// would only produce an unused-function warning.
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_LOCAL || NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_SCALAR
static void needle_cq_group_prep(int8_t *q, const float *x, int in, int lane0,
                                 float *scale_out) {
    float g[128];
    float s = 0.0f, scale;
    for (int i = 0; i < 128; i++) {
        int li = lane0 + i;
        g[i] = (li < in) ? x[li] : 0.0f;
    }
    needle_fwht(g, 128);
    for (int i = 0; i < 128; i++) {
        float a = fabsf(g[i]);
        if (a > s) s = a;
    }
    if (s == 0.0f) {
        for (int i = 0; i < 128; i++) q[i] = 0;
        *scale_out = 0.0f;
        return;
    }
    scale = s / 127.0f;
    for (int i = 0; i < 128; i++) {
        float v = g[i] / scale;
        int iv = (int)(v + (v >= 0.0f ? 0.5f : -0.5f));
        if (iv > 127) iv = 127;
        if (iv < -127) iv = -127;
        q[i] = (int8_t)iv;
    }
    *scale_out = scale;
}
#endif // !NEEDLE_CQ_MODE_MICO

#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_LOCAL
static void needle_cq_rows_lut(float *y, const NeedleCq *w, const float *x,
                               int row0, int nrows) {
    const int group = w->group;
    const int ngroups = w->in_pad / group;
    const int bits = w->bits;
    const int per = 1 << bits;
    const int row_bytes = w->packed_row_bytes;
    const int group_bytes = group * bits / 8;
    int8_t q[128];
    int32_t acc[NEEDLE_OUT_BLOCK];

    for (int i = 0; i < nrows; i++) y[i] = 0.0f;
    for (int tile = 0; tile < ngroups; tile += NEEDLE_LUT_GROUPS) {
        int ng = ngroups - tile;
        if (ng > NEEDLE_LUT_GROUPS) ng = NEEDLE_LUT_GROUPS;
        for (int g = 0; g < ng; g++) {
            int gg = tile + g;
            int32_t *tab = needle_lut_workspace + (size_t)g * 128u * (size_t)per;
            float scale;
            needle_cq_group_prep(q, x, w->in, gg * group, &scale);
            if (scale != 0.0f) {
                for (int l = 0; l < 128; l++) {
                    int32_t *row = tab + (size_t)l * (size_t)per;
                    for (int c = 0; c < per; c++)
                        row[c] = (int32_t)q[l] * needle_cb_int(w->codebook, c);
                }
            } else {
                for (int l = 0; l < 128 * per; l++) tab[l] = 0;
            }
            {
                float conv = scale / (float)NEEDLE_CB_SCALE;
                for (int r0 = 0; r0 < nrows; r0 += NEEDLE_OUT_BLOCK) {
                    int nb = nrows - r0;
                    if (nb > NEEDLE_OUT_BLOCK) nb = NEEDLE_OUT_BLOCK;
                    const uint8_t *base = w->packed
                        + (size_t)(row0 + r0) * (size_t)row_bytes
                        + (size_t)gg * (size_t)group_bytes;
                    for (int k = 0; k < nb; k++) acc[k] = 0;
                    if (bits == 2) {
                        for (int b2 = 0; b2 < group_bytes; b2++) {
                            const int32_t *l0 = tab + (size_t)(4 * b2 + 0) * 4u;
                            const int32_t *l1 = tab + (size_t)(4 * b2 + 1) * 4u;
                            const int32_t *l2 = tab + (size_t)(4 * b2 + 2) * 4u;
                            const int32_t *l3 = tab + (size_t)(4 * b2 + 3) * 4u;
                            for (int k = 0; k < nb; k++) {
                                uint32_t wb = base[(size_t)k * (size_t)row_bytes + (size_t)b2];
                                acc[k] += l0[wb & 3u] + l1[(wb >> 2) & 3u]
                                        + l2[(wb >> 4) & 3u] + l3[(wb >> 6) & 3u];
                            }
                        }
                    } else {
                        for (int b2 = 0; b2 < group_bytes; b2++) {
                            const int32_t *l0 = tab + (size_t)(2 * b2 + 0) * 16u;
                            const int32_t *l1 = tab + (size_t)(2 * b2 + 1) * 16u;
                            for (int k = 0; k < nb; k++) {
                                uint32_t wb = base[(size_t)k * (size_t)row_bytes + (size_t)b2];
                                acc[k] += l0[wb & 15u] + l1[wb >> 4];
                            }
                        }
                    }
                    for (int k = 0; k < nb; k++) {
                        float nrm = needle_f16_to_f32(
                            w->norms[(size_t)(row0 + r0 + k) * (size_t)w->norms_per_row
                                     + (size_t)gg]);
                        y[r0 + k] += nrm * conv * (float)acc[k];
                    }
                }
            }
        }
    }
}
#endif

// Scalar reference decoder: same kernel semantics (rotated, per-group int8
// activations) with no LUT and no integer codebook.  Selected by
// -DNEEDLE_CQ_SCALAR; kept compiled whenever the MiCo-Lib kernel is not the
// selected path so a numeric bug can be bisected without touching the fast one.
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_SCALAR
static void needle_cq_rows_scalar(float *y, const NeedleCq *w,
                                                      const float *x, int row0, int nrows) {
    const int group = w->group;
    const int ngroups = w->in_pad / group;
    const int row_bytes = w->packed_row_bytes;
    int8_t q[128];
    for (int i = 0; i < nrows; i++) y[i] = 0.0f;
    for (int gg = 0; gg < ngroups; gg++) {
        float scale;
        needle_cq_group_prep(q, x, w->in, gg * group, &scale);
        if (scale == 0.0f) continue;
        for (int r = 0; r < nrows; r++) {
            const uint8_t *row = w->packed + (size_t)(row0 + r) * (size_t)row_bytes
                               + (size_t)gg * (size_t)(group * w->bits / 8);
            float acc = 0.0f;
            for (int l = 0; l < group; l++)
                acc += (float)q[l] * w->codebook[needle_cq_index(row, w->bits, l)];
            {
                float nrm = needle_f16_to_f32(
                    w->norms[(size_t)(row0 + r) * (size_t)w->norms_per_row + (size_t)gg]);
                y[r] += nrm * scale * acc;
            }
        }
    }
}
#endif // NEEDLE_CQ_MODE_SCALAR

#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
static void needle_cq_materialise(NeedleCq *w, float *dst) {
    for (int r = 0; r < w->out; r++)
        needle_cq_row_dequant(dst + (size_t)r * (size_t)w->in, w, r);
}
#elif NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_ROW
static float needle_row_w[NEEDLE_DEQ_MAX_IN];
#endif

#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_ROW || NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
// Bounded scratch: the widest reduction in the shipped archive is 3072.
static float needle_quant_i8(int8_t *q, const float *v, int n);
static int8_t needle_row_q[NEEDLE_DEQ_MAX_IN];
static float needle_row_x[NEEDLE_DEQ_MAX_IN];

// Match fake_quant *before* the FP32 dot. Moving scale outside the sum can
// flip later A8 rounding decisions, even when the input bytes are identical.
static void needle_cq_rows_row(float *y, const NeedleCq *w, const float *x,
                               int row0, int nrows) {
    const int in = w->in;
    if (in > NEEDLE_DEQ_MAX_IN) {
        printf("needle: NEEDLE_CQ_ROW scratch too small for in=%d\n", in);
        for (int r = 0; r < nrows; r++) y[r] = 0.0f;
        return;
    }
    const float scale = needle_quant_i8(needle_row_q, x, in);
    for (int i = 0; i < in; i++) needle_row_x[i] = needle_row_q[i] * scale;
    for (int r = 0; r < nrows; r++) {
        float acc = 0.0f;
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
        const float *wr = w->deq + (size_t)(row0 + r) * in;
#else
        needle_cq_row_dequant(needle_row_w, w, row0 + r);
        const float *wr = needle_row_w;
#endif
        for (int i = 0; i < in; i++) acc += needle_row_x[i] * wr[i];
        y[r] = acc;
    }
}
#endif

// The adapter: y[0..nrows) = W[row0..row0+nrows) . x.  The only place a
// different CQ kernel has to be plugged in.
static void needle_cq_rows(float *y, const NeedleCq *w, const float *x,
                           int row0, int nrows) {
#if NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_MICO
    MiCoCQWeight mw;
    mw.indices = (const qbyte *)w->packed + (size_t)row0 * (size_t)w->packed_row_bytes;
    mw.norms = w->norms + (size_t)row0 * (size_t)w->norms_per_row;
    mw.norms_f32 = NULL;
    mw.codebook = w->codebook;
    mw.out = (size_t)nrows;
    mw.in = (size_t)w->in;
    mw.in_pad = (size_t)w->in_pad;
    mw.group = (size_t)w->group;
    mw.bits = (qtype)w->bits;
    MiCo_CQ_MatMul(y, x, &mw, 1);
#elif NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_ROW || NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_DEQUANT
    needle_cq_rows_row(y, w, x, row0, nrows);
#elif NEEDLE_CQ_MODE == NEEDLE_CQ_MODE_SCALAR
    needle_cq_rows_scalar(y, w, x, row0, nrows);
#else
    needle_cq_rows_lut(y, w, x, row0, nrows);
#endif
}

static void needle_cq_matvec(float *y, const NeedleCq *w, const float *x) {
    needle_cq_rows(y, w, x, 0, w->out);
}

// Reconstruct one row of a CQ matrix as float32: W = (cb[idx]*norm) @ H.  Used
// for the embedding lookup and the engram gather, where a handful of rows is
// far cheaper than a matmul over the whole table.
static void needle_cq_row_dequant(float *dst, const NeedleCq *w, int row) {
    const int group = w->group;
    const int ngroups = w->in_pad / group;
    const int row_bytes = w->packed_row_bytes;
    const uint8_t *rowp = w->packed + (size_t)row * (size_t)row_bytes;
    for (int g = 0; g < ngroups; g++) {
        float r[128];
        float nrm = needle_f16_to_f32(
            w->norms[(size_t)row * (size_t)w->norms_per_row + (size_t)g]);
        const uint8_t *gp = rowp + (size_t)g * (size_t)(group * w->bits / 8);
        for (int l = 0; l < group; l++)
            r[l] = w->codebook[needle_cq_index(gp, w->bits, l)] * nrm;
        needle_fwht(r, group);
        for (int l = 0; l < group; l++) {
            int li = g * group + l;
            if (li < w->in) dst[li] = r[l];
        }
    }
}

// ---------------------------------------------------------------------------
// Tokenizer: SentencePiece BPE straight from the RAW blob
// ---------------------------------------------------------------------------
//
// RAW layout: u32 n_pieces, u32 pad/eos/bos/unk id, u8 add_dummy_prefix,
// u8 byte_fallback, u16 pad; then per piece f32 score, u8 type, u16 len and
// len UTF-8 bytes.  Encode/decode follow export.py::RefTokenizer.

#define TK_NORMAL 0
#define TK_UNKNOWN 1
#define TK_CONTROL 2
#define TK_USER_DEFINED 3
#define TK_BYTE 4

// The encoder is compiled out when a fixture archive carries a placeholder
// RAW attachment (NEEDLE_NO_TOKENIZER); decode stays because generation prints
// pieces.
#ifndef NEEDLE_NO_TOKENIZER
static const char **needle_sort_pieces;

static int needle_tok_cmp_idx(const void *a, const void *b) {
    int ia = *(const int *)a, ib = *(const int *)b;
    return strcmp(needle_sort_pieces[ia], needle_sort_pieces[ib]);
}

// Binary search over the sorted piece ids for a (pointer, length) slice.
static int needle_tok_lookup_n(const NeedleTokenizer *t, const char *s, int len) {
    int lo = 0, hi = (int)t->n_pieces - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        const char *p = t->piece[t->sorted[mid]];
        int i = 0;
        while (i < len && p[i] != '\0' && p[i] == s[i]) i++;
        if (i == len && p[i] == '\0') return (int)t->sorted[mid];
        if (i == len || (p[i] != '\0' && (unsigned char)p[i] > (unsigned char)s[i]))
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return -1;
}

static int needle_tok_build(Needle *m, uint8_t *block, size_t block_bytes) {
    NeedleTokenizer *t = &m->tokenizer;
    const uint8_t *p = t->blob;
    uint8_t *cur = block;
    uint8_t *limit = block + block_bytes;
    size_t blob_off = 24;

    if (t->blob_len < 24) { printf("needle: tokenizer blob truncated\n"); return -1; }
    t->n_pieces = rd_u32(p);
    t->pad_id = rd_u32(p + 4);
    t->eos_id = rd_u32(p + 8);
    t->bos_id = rd_u32(p + 12);
    t->unk_id = rd_u32(p + 16);
    t->add_dummy_prefix = p[20];
    t->byte_fallback = p[21];
    if (t->n_pieces != m->header.vocab_size) {
        printf("needle: tokenizer has %u pieces, header declares %u\n",
               t->n_pieces, m->header.vocab_size);
        return -1;
    }
    t->piece = (const char **)(void *)cur;
    cur += needle_align64((size_t)t->n_pieces * sizeof(char *));
    t->piece_len = (uint16_t *)(void *)cur;
    cur += needle_align64((size_t)t->n_pieces * sizeof(uint16_t));
    t->score = (float *)(void *)cur;
    cur += needle_align64((size_t)t->n_pieces * sizeof(float));
    t->type = (uint8_t *)cur;
    cur += needle_align64((size_t)t->n_pieces * sizeof(uint8_t));
    t->sorted = (int32_t *)(void *)cur;
    cur += needle_align64((size_t)t->n_pieces * sizeof(int32_t));
    t->byte_id = (int16_t *)(void *)cur;
    cur += needle_align64(256u * sizeof(int16_t));
    if (cur >= limit) { printf("needle: tokenizer tables overflow their arena block\n"); return -1; }
    {
        char *pool = (char *)cur;
        size_t off = 0;
        for (uint32_t i = 0; i < t->n_pieces; i++) {
            uint16_t len;
            if (blob_off + 7 > t->blob_len) { printf("needle: tokenizer truncated\n"); return -1; }
            t->score[i] = rd_f32(p + blob_off);
            t->type[i] = p[blob_off + 4];
            len = rd_u16(p + blob_off + 5);
            blob_off += 7;
            if (blob_off + len > t->blob_len) { printf("needle: tokenizer truncated\n"); return -1; }
            memcpy(pool + off, p + blob_off, len);
            pool[off + len] = '\0';
            t->piece[i] = pool + off;
            t->piece_len[i] = len;
            off += (size_t)len + 1u;
            blob_off += len;
        }
        if (pool + off > (char *)limit) {
            printf("needle: tokenizer piece pool overflows its arena block\n");
            return -1;
        }
    }
    for (int i = 0; i < 256; i++) t->byte_id[i] = -1;
    for (uint32_t i = 0; i < t->n_pieces; i++) {
        if (t->type[i] == TK_BYTE && t->piece_len[i] >= 6 &&
            t->piece[i][0] == '<' && t->piece[i][1] == '0' && t->piece[i][2] == 'x') {
            int hi = (unsigned char)t->piece[i][3], lo = (unsigned char)t->piece[i][4];
            int vh = (hi >= '0' && hi <= '9') ? hi - '0'
                   : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10
                   : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : -1;
            int vl = (lo >= '0' && lo <= '9') ? lo - '0'
                   : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10
                   : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : -1;
            if (vh >= 0 && vl >= 0) t->byte_id[(vh << 4) | vl] = (int16_t)i;
        }
    }
    for (uint32_t i = 0; i < t->n_pieces; i++) t->sorted[i] = (int32_t)i;
    needle_sort_pieces = t->piece;
    qsort(t->sorted, (size_t)t->n_pieces, sizeof(int32_t), needle_tok_cmp_idx);

    t->n_markers = 0;
    for (uint32_t i = 0; i < t->n_pieces && t->n_markers < NEEDLE_MAX_MARKERS; i++) {
        if (t->type[i] == TK_USER_DEFINED) {
            t->marker[t->n_markers] = (int)i;
            t->marker_str[t->n_markers] = t->piece[i];
            t->n_markers++;
        }
    }
    // RefTokenizer.markers are sorted longest first so the longest marker wins.
    for (int i = 1; i < t->n_markers; i++) {
        int mid = t->marker[i];
        const char *ms = t->marker_str[i];
        int j = i - 1;
        while (j >= 0 && strlen(t->marker_str[j]) < strlen(ms)) {
            t->marker[j + 1] = t->marker[j];
            t->marker_str[j + 1] = t->marker_str[j];
            j--;
        }
        t->marker[j + 1] = mid;
        t->marker_str[j + 1] = ms;
    }
    return 0;
}

// Best-first BPE over one marker-free segment, exactly as RefTokenizer._bpe:
// repeatedly merge the highest-scoring adjacent pair present in the vocabulary,
// then map symbols to ids with byte fallback.  Every symbol is always a
// contiguous slice of the escaped buffer, so no string pool is needed.
static int needle_bpe(const NeedleTokenizer *t, const char *esc, int start, int end,
                      int *out, int nout, int cap) {
    int sym_s[NEEDLE_MAX_PROMPT + 8];
    int sym_l[NEEDLE_MAX_PROMPT + 8];
    int ns = 0;
    int i = start;
    while (i < end) {
        int j = i + 1;
        while (j < end && ((unsigned char)esc[j] & 0xC0) == 0x80 && (j - i) < 4) j++;
        if (ns >= NEEDLE_MAX_PROMPT + 8) return -1;
        sym_s[ns] = i;
        sym_l[ns] = j - i;
        ns++;
        i = j;
    }
    while (ns > 1) {
        float best = -1e30f;
        int best_j = -1;
        for (int j = 0; j < ns - 1; j++) {
            int len = sym_s[j + 1] + sym_l[j + 1] - sym_s[j];
            int id = needle_tok_lookup_n(t, esc + sym_s[j], len);
            if (id >= 0 && t->score[id] > best) { best = t->score[id]; best_j = j; }
        }
        if (best_j < 0) break;
        sym_l[best_j] = sym_s[best_j + 1] + sym_l[best_j + 1] - sym_s[best_j];
        for (int j = best_j + 1; j < ns - 1; j++) {
            sym_s[j] = sym_s[j + 1];
            sym_l[j] = sym_l[j + 1];
        }
        ns--;
    }
    for (int j = 0; j < ns; j++) {
        int id = needle_tok_lookup_n(t, esc + sym_s[j], sym_l[j]);
        if (id >= 0) {
            if (nout >= cap) return -1;
            out[nout++] = id;
        } else if (t->byte_fallback) {
            for (int k = 0; k < sym_l[j]; k++) {
                unsigned char byte = (unsigned char)esc[sym_s[j] + k];
                int bid = t->byte_id[byte];
                if (bid < 0) {
                    printf("needle: tokenizer has no byte token for 0x%02X\n", byte);
                    return -1;
                }
                if (nout >= cap) return -1;
                out[nout++] = bid;
            }
        } else {
            if (nout >= cap) return -1;
            out[nout++] = (int)t->unk_id;
        }
    }
    return nout;
}

int needle_encode(const NeedleTokenizer *t, const char *text, int *out, int cap) {
    char *esc = needle_encode_scratch;
    int w = 0, n = 0;
    if (text == NULL || text[0] == '\0') return 0;
    if (t->add_dummy_prefix) {
        esc[w++] = (char)0xE2; esc[w++] = (char)0x96; esc[w++] = (char)0x81;
    }
    for (const char *c = text; *c != '\0'; c++) {
        if (w + 4 >= NEEDLE_MAX_PROMPT * 3 + 16) break;
        if (*c == ' ') {
            esc[w++] = (char)0xE2; esc[w++] = (char)0x96; esc[w++] = (char)0x81;
        } else {
            esc[w++] = *c;
        }
    }
    esc[w] = '\0';
    {
        int i = 0, seg = 0;
        while (i < w) {
            int hit = -1;
            for (int k = 0; k < t->n_markers; k++) {
                size_t ml = strlen(t->marker_str[k]);
                if ((size_t)(w - i) >= ml && memcmp(esc + i, t->marker_str[k], ml) == 0) {
                    hit = k;
                    break;
                }
            }
            if (hit >= 0) {
                n = needle_bpe(t, esc, seg, i, out, n, cap);
                if (n < 0 || n >= cap) return -1;
                out[n++] = t->marker[hit];
                i += (int)strlen(t->marker_str[hit]);
                seg = i;
            } else {
                i++;
            }
        }
        n = needle_bpe(t, esc, seg, w, out, n, cap);
        if (n < 0) return -1;
    }
    return n;
}

#endif // !NEEDLE_NO_TOKENIZER

static int needle_decode_piece(const NeedleTokenizer *t, int id, char *buf, int cap) {
    int n = 0;
    if (id < 0 || (uint32_t)id >= t->n_pieces) return 0;
    if (t->type[id] == TK_BYTE && t->piece_len[id] >= 5) {
        int hi = (int)(unsigned char)t->piece[id][3], lo = (int)(unsigned char)t->piece[id][4];
        int vh = (hi >= '0' && hi <= '9') ? hi - '0'
               : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10
               : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : 0;
        int vl = (lo >= '0' && lo <= '9') ? lo - '0'
               : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10
               : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : 0;
        if (n < cap) buf[n++] = (char)((vh << 4) | vl);
        return n;
    }
    if (t->type[id] == TK_CONTROL || t->type[id] == TK_UNKNOWN) return 0;
    for (int i = 0; i < (int)t->piece_len[id] && n < cap; i++)
        buf[n++] = t->piece[id][i];
    return n;
}

// Concatenate pieces, turn the U+2581 meta symbol back into a space, drop the
// dummy-prefix space. Reserve one byte for NUL even for truncated prompts.
int needle_decode(const NeedleTokenizer *t, const int *ids, int n, char *buf, int cap) {
    int w = 0, r = 0, x = 0;
    if (cap <= 0) return 0;
    for (int i = 0; i < n; i++)
        if (w < cap - 1) w += needle_decode_piece(t, ids[i], buf + w, cap - 1 - w);
    while (x < w) {
        if (x + 2 < w && (unsigned char)buf[x] == 0xE2 &&
            (unsigned char)buf[x + 1] == 0x96 && (unsigned char)buf[x + 2] == 0x81) {
            buf[r++] = ' ';
            x += 3;
        } else {
            buf[r++] = buf[x++];
        }
    }
    w = r;
    if (t->add_dummy_prefix && w > 0 && buf[0] == ' ') {
        for (int i = 1; i < w; i++) buf[i - 1] = buf[i];
        w--;
    }
    buf[w] = '\0';
    return w;
}

// ---------------------------------------------------------------------------
// Header parse
// ---------------------------------------------------------------------------

static int needle_parse_header(Needle *m) {
    const uint8_t *p = needle_cact_start;
    NeedleHeader *h = &m->header;
    size_t have = (size_t)(needle_cact_end - needle_cact_start);
    m->archive = needle_cact_start;
    m->archive_bytes = have;
    if (have < NEEDLE_HEADER_BYTES) {
        printf("needle: embedded archive is only %lu B\n", (unsigned long)have);
        return -1;
    }
    h->tag = rd_u32(p + 0);
    if (h->tag == NEEDLE_TAG_NEEDLE2) {
        printf("needle: this is a Needle 2 archive (tag 0x05E12A83); this runtime "
               "reads Needle 3 (tag 0x05E12A84) only\n");
        return -1;
    }
    if (h->tag != NEEDLE_TAG) {
        printf("needle: bad .cact tag 0x%08lX (want 0x05E12A84)\n",
               (unsigned long)h->tag);
        return -1;
    }
    h->num_tensors = rd_u32(p + 4);
    h->cb_len = rd_u32(p + 8);
    h->kv_window = rd_u32(p + 12);
    h->kv_bits = rd_u32(p + 16);
    h->vocab_size = rd_u32(p + 20);
    h->out_vocab = rd_u32(p + 24);
    h->d_model = rd_u32(p + 28);
    h->num_heads = rd_u32(p + 32);
    h->num_kv_heads = rd_u32(p + 36);
    h->num_layers = rd_u32(p + 40);
    h->qk_head_dim = rd_u32(p + 44);
    h->v_head_dim = rd_u32(p + 48);
    h->max_seq_len = rd_u32(p + 52);
    h->hada_n = rd_u32(p + 56);
    h->mhc_lanes = rd_u32(p + 60);
    h->sliding_window = rd_u32(p + 64);
    h->global_mask_lo = rd_u32(p + 68);
    h->global_mask_hi = rd_u32(p + 72);
    h->qkv_conv_taps = rd_u32(p + 76);
    h->engram_slots = rd_u32(p + 80);
    h->engram_sub_dim = rd_u32(p + 84);
    h->num_engram_tables = rd_u32(p + 88);
    h->engram_conv_taps = rd_u32(p + 92);
    h->engram_conv_dilation = rd_u32(p + 96);
    h->engram_seed_heads = rd_u32(p + 100);
    h->num_engram_orders = rd_u32(p + 104);
    for (int i = 0; i < NEEDLE_MAX_ENGRAM_ORDERS; i++)
        h->orders[i] = rd_u32(p + 108 + 4 * i);
    h->num_engram_sites = rd_u32(p + 124);
    for (int i = 0; i < NEEDLE_MAX_ENGRAM_SITES; i++)
        h->sites[i] = rd_u32(p + 128 + 4 * i);
    h->rope_theta = rd_f32(p + 192);
    h->codebooks = (const float *)(const void *)(p + NEEDLE_HEADER_BYTES);

    if (h->num_layers == 0 || h->num_layers > NEEDLE_MAX_LAYERS) {
        printf("needle: num_layers %u out of range (global mask holds %d)\n",
               h->num_layers, NEEDLE_MAX_LAYERS);
        return -1;
    }
    if (h->num_engram_sites > NEEDLE_MAX_ENGRAM_SITES) {
        printf("needle: num_engram_sites %u > %d\n", h->num_engram_sites,
               NEEDLE_MAX_ENGRAM_SITES);
        return -1;
    }
    if (h->num_engram_orders == 0 || h->num_engram_orders > NEEDLE_MAX_ENGRAM_ORDERS) {
        printf("needle: num_engram_orders %u out of range\n", h->num_engram_orders);
        return -1;
    }
    if (h->mhc_lanes == 0 || h->mhc_lanes > NEEDLE_MAX_LANES) {
        printf("needle: mhc_lanes %u out of range\n", h->mhc_lanes);
        return -1;
    }
    if (h->out_vocab == 0) h->out_vocab = h->vocab_size;
    if (h->out_vocab > h->vocab_size || h->vocab_size == 0) {
        printf("needle: out_vocab %u vs vocab %u\n", h->out_vocab, h->vocab_size);
        return -1;
    }
    if (h->hada_n < 2 || (h->hada_n & (h->hada_n - 1)) != 0 || h->hada_n > NEEDLE_HADA_MAX) {
        printf("needle: hada_n %u is not a supported power of two\n", h->hada_n);
        return -1;
    }
    if (h->num_heads == 0 || h->num_kv_heads == 0 || h->num_heads % h->num_kv_heads != 0) {
        printf("needle: num_heads %u / num_kv_heads %u\n", h->num_heads, h->num_kv_heads);
        return -1;
    }
    if (h->qk_head_dim == 0 || (h->qk_head_dim & 1u) != 0) {
        printf("needle: qk_head_dim %u must be even for half-split RoPE\n", h->qk_head_dim);
        return -1;
    }
    // Validate dimensions before any narrowing or fixed-workspace indexing.
    if (!h->d_model || h->d_model > h->hada_n || !h->max_seq_len ||
        (uint64_t)h->num_heads * h->v_head_dim != h->d_model ||
        (uint64_t)h->num_heads * h->qk_head_dim > NEEDLE_HADA_MAX ||
        (uint64_t)h->mhc_lanes * h->d_model > NEEDLE_DEQ_MAX_IN ||
        h->vocab_size > INT16_MAX || h->qkv_conv_taps > NEEDLE_CTX ||
        h->kv_window > INT32_MAX || h->sliding_window > INT32_MAX ||
        !isfinite(h->rope_theta) || h->rope_theta <= 0.0f) {
        printf("needle: unsupported attention or workspace geometry\n");
        return -1;
    }
    if (h->num_engram_sites && (!h->engram_slots || !h->engram_conv_taps ||
        !h->engram_conv_dilation || h->num_engram_tables % h->num_engram_orders ||
        (uint64_t)h->num_engram_tables * h->engram_sub_dim != h->d_model ||
        (uint64_t)h->num_engram_tables * h->engram_slots > INT32_MAX ||
        (uint64_t)h->engram_conv_taps * h->engram_conv_dilation > NEEDLE_CTX)) {
        printf("needle: invalid engram geometry\n");
        return -1;
    }
    for (uint32_t i = 0; i < h->num_engram_orders; i++)
        if (!h->orders[i] || h->orders[i] > NEEDLE_CTX) return -1;
    for (uint32_t i = 0; i < h->num_engram_sites; i++)
        if (h->sites[i] >= h->num_layers) return -1;
    if (h->cb_len != 28) {
        printf("needle: expected 28 codebook values, got %u\n", h->cb_len);
        return -1;
    }
    if (h->kv_bits != 8 || h->kv_bits != NEEDLE_KV_BITS_EXPECTED) {
        printf("needle: archive was post-trained for kv_bits=%u, this runtime expects %d\n",
               h->kv_bits, NEEDLE_KV_BITS_EXPECTED);
        return -1;
    }
    {
        // Common decoder, extension (confidence probes or modality), RAW.
        uint32_t count = 1 + h->num_layers * (h->qkv_conv_taps ? 27 : 24)
                       + 11 + 4 * h->num_engram_sites + 1 + 1;
#ifdef NEEDLE_MODAL_TENSORS
        count += NEEDLE_MODAL_TENSORS;
#else
        count += 7;
#endif
        if (h->num_tensors != count) {
            printf("needle: expected %u directory records, got %u\n", count, h->num_tensors);
            return -1;
        }
        size_t end = NEEDLE_HEADER_BYTES + (size_t)h->cb_len * 4u
                   + (size_t)h->num_tensors * NEEDLE_DIR_RECORD_BYTES;
        if (end > have) {
            printf("needle: directory lies outside the embedded archive\n");
            return -1;
        }
        for (uint32_t i = 0; i < count; i++) {
            NeedleRecord r = needle_record(h, p, (int)i);
            if ((r.offset & 63u) || r.offset < end || r.offset > have ||
                !r.nbytes || r.nbytes > have - r.offset)
                return needle_fail(m, i, "blob", "unaligned, overlapping or out of bounds");
            if (r.dtype == NEEDLE_DTYPE_CQ) {
                if (r.group != 128 || r.ndim != 2 || (r.bits != 2 && r.bits != 4) ||
                    !r.shape[0] || !r.shape[1] || r.shape[1] > INT32_MAX / 8)
                    return needle_fail(m, i, "CQ", "invalid packed matrix metadata");
                uint64_t groups = (r.shape[1] + 127u) / 128u;
                if (r.nbytes != r.shape[0] * groups * (16u * r.bits + 2u))
                    return needle_fail(m, i, "CQ", "packed indices/norm length mismatch");
            }
            end = (size_t)(r.offset + r.nbytes);
        }
    }
    return 0;
}

static void needle_print_header(const Needle *m) {
    const NeedleHeader *h = &m->header;
    printf("needle: %lu B archive, %u tensors, cb_len %u\n",
           (unsigned long)m->archive_bytes, h->num_tensors, h->cb_len);
    printf("  vocab=%u out_vocab=%u d_model=%u heads=%u kv_heads=%u layers=%u\n",
           h->vocab_size, h->out_vocab, h->d_model, h->num_heads, h->num_kv_heads,
           h->num_layers);
    printf("  qk_head_dim=%u v_head_dim=%u max_seq_len=%u hada_n=%u mhc_lanes=%u\n",
           h->qk_head_dim, h->v_head_dim, h->max_seq_len, h->hada_n, h->mhc_lanes);
    printf("  sliding_window=%u qkv_conv_taps=%u kv_window=%u kv_bits=%u rope_theta=%g\n",
           h->sliding_window, h->qkv_conv_taps, h->kv_window, h->kv_bits,
           (double)h->rope_theta);
    printf("  global layers={");
    {
        int first = 1;
        for (uint32_t i = 0; i < h->num_layers; i++) {
            uint32_t bit = (i < 32) ? (h->global_mask_lo >> i) & 1u
                                    : (h->global_mask_hi >> (i - 32)) & 1u;
            if (bit) { printf("%s%u", first ? "" : ",", i); first = 0; }
        }
    }
    printf("}\n");
    printf("  engram orders={");
    for (uint32_t i = 0; i < h->num_engram_orders; i++)
        printf("%s%u", i ? "," : "", h->orders[i]);
    printf("} sites={");
    for (uint32_t i = 0; i < h->num_engram_sites; i++)
        printf("%s%u", i ? "," : "", h->sites[i]);
    printf("}\n");
    printf("  engram slots=%u sub_dim=%u tables=%u conv_taps=%u dilation=%u seed_heads=%u\n",
           h->engram_slots, h->engram_sub_dim, h->num_engram_tables,
           h->engram_conv_taps, h->engram_conv_dilation, h->engram_seed_heads);
    printf("  codebooks: 2-bit[%g %g %g %g] 3-bit[%g] 4-bit[%g .. %g]\n",
           (double)h->codebooks[0], (double)h->codebooks[1], (double)h->codebooks[2],
           (double)h->codebooks[3], (double)h->codebooks[6],
           (double)h->codebooks[12], (double)h->codebooks[27]);
}

static int needle_directory_summary(const Needle *m) {
    const NeedleHeader *h = &m->header;
    const uint8_t *blob = m->archive;
    int n_cq = 0, n_cq2 = 0, n_cq4 = 0, n_fp16 = 0, n_fp32 = 0, n_raw = 0;
    int bad_align = 0, bad_nbytes = 0, bad_pad = 0, bad_bound = 0;
    uint64_t cq_bytes = 0;
    for (uint32_t i = 0; i < h->num_tensors; i++) {
        NeedleRecord r = needle_record(h, blob, (int)i);
        if ((r.offset & 63u) != 0) bad_align++;
        if (r.offset + r.nbytes > m->archive_bytes) bad_bound++;
        switch (r.dtype) {
        case NEEDLE_DTYPE_FP16: n_fp16++; break;
        case NEEDLE_DTYPE_FP32: n_fp32++; break;
        case NEEDLE_DTYPE_RAW: n_raw++; break;
        case NEEDLE_DTYPE_CQ: {
            int in = (int)r.shape[1];
            int in_pad = (in + (int)r.group - 1) / (int)r.group * (int)r.group;
            int row_bytes = (r.bits == 5) ? in_pad * 2 / 8 : in_pad * (int)r.bits / 8;
            uint64_t want = (uint64_t)r.shape[0] * (uint64_t)row_bytes
                          + (uint64_t)r.shape[0] * (uint64_t)(in_pad / (int)r.group) * 2u;
            if (want != r.nbytes) bad_nbytes++;
            if (in_pad % 128) bad_pad++;
            n_cq++;
            if (r.bits == 2) n_cq2++;
            if (r.bits == 4) n_cq4++;
            cq_bytes += r.nbytes;
            break;
        }
        default: break;
        }
    }
    printf("  directory: cq=%d (2-bit %d, 4-bit %d, %lu B) fp16=%d fp32=%d raw=%d\n",
           n_cq, n_cq2, n_cq4, (unsigned long)cq_bytes, n_fp16, n_fp32, n_raw);
    printf("  checks: offset%%64=%d cq-nbytes=%d in_pad%%128=%d out-of-range=%d\n",
           bad_align, bad_nbytes, bad_pad, bad_bound);
    return (bad_align || bad_nbytes || bad_pad || bad_bound) ? -1 : 0;
}

// ---------------------------------------------------------------------------
// Build
// ---------------------------------------------------------------------------

void needle_reset(Needle *m) {
    const NeedleHeader *h = &m->header;
    size_t ctx = (size_t)NEEDLE_CTX;
    size_t per = (size_t)h->num_kv_heads * (h->qk_head_dim + h->v_head_dim);
    size_t kv_bytes = (size_t)h->num_layers * ctx * per;
    size_t sc_bytes = (size_t)h->num_layers * ctx * h->num_kv_heads * sizeof(float);
    if (m->state.kv) memset(m->state.kv, 0, kv_bytes);
    if (m->state.kv_k_scale) memset(m->state.kv_k_scale, 0, sc_bytes);
    if (m->state.kv_v_scale) memset(m->state.kv_v_scale, 0, sc_bytes);
    if (m->state.tokens) memset(m->state.tokens, 0, ctx * sizeof(int));
    if (m->state.qkv_hist) {
        size_t e = ((size_t)h->num_heads * h->qk_head_dim
                  + (size_t)h->num_kv_heads * (h->qk_head_dim + h->v_head_dim));
        memset(m->state.qkv_hist, 0, e * h->num_layers * h->qkv_conv_taps * sizeof(float));
    }
    if (m->state.engram_vhist) {
        size_t e = (size_t)h->num_engram_sites * h->engram_conv_taps
                 * h->engram_conv_dilation * h->d_model;
        memset(m->state.engram_vhist, 0, e * sizeof(float));
    }
}

static int needle_bind_state(Needle *m, const NeedleSizes *S, uint8_t *cur) {
    NeedleState *s = &m->state;
    const NeedleHeader *h = &m->header;
    size_t D = h->d_model;
    size_t lanes = h->mhc_lanes;
    size_t nC = lanes * D;

    s->logits = (float *)(void *)cur; cur += S->logits;
    s->lane = (float *)(void *)cur; cur += S->stream;
    s->flat = (float *)(void *)cur;
    s->nx = s->flat + nC;
    s->emb = s->nx + nC;
    s->u = s->emb + D;
    s->blk = s->u + D;
    s->r1 = s->blk + D;
    s->xn = s->r1 + D;
    s->engram_vraw = s->xn + D;
    s->engram_tapv = s->engram_vraw + D;
    s->engram_inject = s->engram_tapv + D;
    cur += S->work;
    s->hada_z = (float *)(void *)cur;
    s->hada_t = s->hada_z + h->hada_n;
    s->cond = s->hada_t + h->hada_n;
    s->cond_logits = s->cond + h->hada_n;
    cur += S->hada;
    s->mhc_dot = (float *)(void *)cur;
    s->mhc_res = s->mhc_dot + lanes;
    s->hres = s->mhc_res + lanes * lanes;
    s->mhc_new = s->hres + lanes * lanes;
    cur += S->mhc;
    s->q = (float *)(void *)cur;
    s->k = s->q + (size_t)h->num_heads * h->qk_head_dim;
    s->v = s->k + (size_t)h->num_kv_heads * h->qk_head_dim;
    s->q_t = s->v + (size_t)h->num_kv_heads * h->v_head_dim;
    s->k_t = s->q_t + (size_t)h->num_heads * h->qk_head_dim;
    s->v_t = s->k_t + (size_t)h->num_kv_heads * h->qk_head_dim;
    s->qkv_hist = s->v_t + (size_t)h->num_kv_heads * h->v_head_dim;
    cur += S->qkv;
    s->att = (float *)(void *)cur;
    s->attn_out = s->att + (size_t)h->num_heads * NEEDLE_CTX;
    s->gate_out = s->attn_out + (size_t)h->num_heads * h->v_head_dim;
    s->q_i8 = (int8_t *)(void *)(s->gate_out + D);
    s->q_scale = (float *)(void *)(s->q_i8 + (((size_t)h->num_heads * h->qk_head_dim + 3) & ~(size_t)3));
    s->rope_cos = s->q_scale + h->num_heads;
    s->rope_sin = s->rope_cos + (size_t)NEEDLE_CTX * (h->qk_head_dim / 2);
    cur += S->attention;
    s->engram_e = (float *)(void *)cur;
    s->engram_k = s->engram_e + (size_t)h->num_engram_tables * h->engram_sub_dim;
    s->engram_v = s->engram_k + (size_t)h->num_engram_sites * D;
    s->engram_vhist = s->engram_v + (size_t)h->num_engram_sites * D;
    cur += S->engram;
    s->tokens = (int *)(void *)cur; cur += S->tokens;
    s->kv = (int8_t *)cur; cur += S->kv_cache;
    s->kv_k_scale = (float *)(void *)cur;
    s->kv_v_scale = s->kv_k_scale + (size_t)h->num_layers * NEEDLE_CTX * h->num_kv_heads;
    cur += S->kv_scales;
    s->topk = (int *)(void *)cur; cur += S->topk;
    cur += S->misc;
    if (cur > needle_arena + sizeof(needle_arena)) {
        printf("needle: internal arena accounting overflow\n");
        return -1;
    }
    return 0;
}

// Parse-only path: header + full directory walk validation, no run state.
int needle_parse_only(Needle *m) {
    memset(m, 0, sizeof(*m));
    m->lut_groups = NEEDLE_LUT_GROUPS;
    if (needle_parse_header(m) != 0) return -1;
    {
        NeedleWalkCtx ctx;
        ctx.pass = 0;
        ctx.fp32_cur = NULL;
        ctx.perm_cur = NULL;
        if (needle_walk(m, &ctx) != 0) return -1;
    }
    needle_print_header(m);
    if (needle_directory_summary(m) != 0) {
        printf("needle: directory invariants violated\n");
        return -1;
    }
    {
        NeedleSizes S;
        needle_sizes_fill(m, &S);
        m->required_bytes = needle_sizes_total(&S);
        printf("  arena: required %lu B, budget %lu B (NEEDLE_ARENA_KB=%d), context=%d\n",
               (unsigned long)m->required_bytes, (unsigned long)sizeof(needle_arena),
               NEEDLE_ARENA_KB, NEEDLE_CTX);
        if (m->required_bytes > sizeof(needle_arena)) {
            needle_arena_fail(&S);
            return -1;
        }
    }
    printf("  positional walk: %u records consumed, dtype pattern verified\n",
           m->header.num_tensors);
    return 0;
}

int needle_build(Needle *m) {
    NeedleSizes S;
    uint8_t *cur;
    memset(m, 0, sizeof(*m));
    m->lut_groups = NEEDLE_LUT_GROUPS;
    if (needle_parse_header(m) != 0) return -1;
    {
        NeedleWalkCtx ctx;
        ctx.pass = 0;
        ctx.fp32_cur = NULL;
        ctx.perm_cur = NULL;
        ctx.deq_cur = NULL;
        if (needle_walk(m, &ctx) != 0) return -1;
    }
    needle_sizes_fill(m, &S);
    m->required_bytes = needle_sizes_total(&S);
    if (m->required_bytes > sizeof(needle_arena)) {
        needle_arena_fail(&S);
        return -1;
    }
    cur = needle_arena;
    {
        NeedleWalkCtx ctx;
        ctx.pass = 1;
        ctx.fp32_cur = cur;
        ctx.perm_cur = cur + needle_align64(m->fp32_bytes);
        ctx.deq_cur = cur + needle_align64(m->fp32_bytes) + S.hada_perm;
        if (needle_walk(m, &ctx) != 0) return -1;
    }
    cur += needle_align64(m->fp32_bytes);
    cur += S.hada_perm;
    cur += S.deq;
#ifndef NEEDLE_NO_TOKENIZER
    if (needle_tok_build(m, cur, S.tokenizer) != 0) return -1;
#endif
    cur += S.tokenizer;
    if (needle_bind_state(m, &S, cur) != 0) return -1;
    {
        NeedleState *s = &m->state;
        const NeedleHeader *h = &m->header;
        int half = (int)h->qk_head_dim / 2;
        for (int pos = 0; pos < NEEDLE_CTX; pos++) {
            for (int k = 0; k < half; k++) {
                float inv = powf(h->rope_theta, -2.0f * (float)k / (float)h->qk_head_dim);
                float a = (float)pos * inv;
                s->rope_cos[(size_t)pos * half + k] = cosf(a);
                s->rope_sin[(size_t)pos * half + k] = sinf(a);
            }
        }
    }
    needle_reset(m);
    printf("needle: built; arena %lu of %lu B, %u tensors, tokenizer %u pieces "
           "(pad=%u eos=%u bos=%u unk=%u dummy=%d byte_fallback=%d, %d markers)\n",
           (unsigned long)m->required_bytes, (unsigned long)sizeof(needle_arena),
           m->header.num_tensors, m->tokenizer.n_pieces, m->tokenizer.pad_id,
           m->tokenizer.eos_id, m->tokenizer.bos_id, m->tokenizer.unk_id,
           m->tokenizer.add_dummy_prefix, m->tokenizer.byte_fallback,
           m->tokenizer.n_markers);
    return 0;
}

void needle_free(Needle *m) { (void)m; }

// ---------------------------------------------------------------------------
// Tracing (NEEDLE_TRACE)
// ---------------------------------------------------------------------------
//
// Under NEEDLE_TRACE the forward records min/max/absmax for the embedding, and
// for each layer attn_out / hada_out / lane_out, plus the engram hash indices,
// final_norm and logits. Names follow the reference fixture generator.

#ifdef NEEDLE_TRACE
typedef struct { float mn, mx, amax; int set; } NeedleStat;

typedef struct {
    NeedleStat emb, final_norm, logits, engram_idx;
    NeedleStat attn_out[NEEDLE_MAX_LAYERS];
    NeedleStat hada_out[NEEDLE_MAX_LAYERS];
    NeedleStat lane_out[NEEDLE_MAX_LAYERS];
    NeedleStat lane_mean[NEEDLE_MAX_LAYERS];
    NeedleStat norm_in_out[NEEDLE_MAX_LAYERS];
    NeedleStat mha_out[NEEDLE_MAX_LAYERS];
    NeedleStat post_norm_out[NEEDLE_MAX_LAYERS];
    NeedleStat pre_hada_out[NEEDLE_MAX_LAYERS];
    NeedleStat mhc_post_out[NEEDLE_MAX_LAYERS];
    NeedleStat mlp_s1_d1z, mlp_s3_silu, mlp_s5_d3z, mlp_s6_out, mlp_cond;
    NeedleStat engram_v_out[NEEDLE_MAX_ENGRAM_SITES];
    NeedleStat engram_k_out[NEEDLE_MAX_ENGRAM_SITES];
} NeedleTrace;

static NeedleTrace needle_trace_state;
static int needle_trace_on;
static int needle_trace_mlp_dump;
static int needle_trace_mlp_layer = -1;

// Raw engram hash indices, in (order, head) order per position, so a fixture
// can compare the hash itself and not just its statistics.
int needle_trace_engram_indices[NEEDLE_MAX_ENGRAM_SITES * NEEDLE_MAX_ENGRAM_ORDERS * 8];
int needle_trace_engram_count;
float needle_trace_hres0[NEEDLE_MAX_LANES * NEEDLE_MAX_LANES];
float needle_trace_lane0[NEEDLE_HADA_MAX];
int needle_trace_have0;
// Per-layer lane mean (the pre-final-norm value) at the traced position, so a
// fixture can diff the vector element-by-element and not just its extrema.
#define NEEDLE_TRACE_D_MAX 1024
float needle_trace_lanemean[NEEDLE_MAX_LAYERS][NEEDLE_TRACE_D_MAX];
static int needle_trace_raw;

static void needle_stat_add(NeedleStat *st, const float *x, int n) {
    for (int i = 0; i < n; i++) {
        float v = x[i], a = fabsf(v);
        if (!st->set) { st->mn = st->mx = v; st->amax = a; st->set = 1; }
        else {
            if (v < st->mn) st->mn = v;
            if (v > st->mx) st->mx = v;
            if (a > st->amax) st->amax = a;
        }
    }
}

static void needle_trace_print_stat(const char *name, const NeedleStat *st) {
    if (!st->set) { printf("    %-18s (unset)\n", name); return; }
    printf("    %-18s min=% .6g max=% .6g absmax=% .6g\n", name,
           (double)st->mn, (double)st->mx, (double)st->amax);
}

static void needle_trace_reset(void) {
    memset(&needle_trace_state, 0, sizeof(needle_trace_state));
}

// Raw per-stage vector dump used by the bisection harness.  Guarded by
// --trace-raw and only emitted for needle_trace_layer (default 0).
static int needle_trace_layer = 0;
static void needle_trace_vec(const char *name, const float *v, int n) {
    if (!needle_trace_on || !needle_trace_raw) return;
    printf("vec %s", name);
    for (int i = 0; i < n; i++) printf(" %.7g", (double)v[i]);
    printf("\n");
}

static NEEDLE_UNUSED void needle_trace_dump(const Needle *m, int pos) {
    const NeedleTrace *T = &needle_trace_state;
    printf("needle: trace pos=%d\n", pos);
    needle_trace_print_stat("embedding", &T->emb);
    for (uint32_t l = 0; l < m->header.num_layers; l++) {
        char nm[40];
        sprintf(nm, "layer%02u.attn_out", l);
        needle_trace_print_stat(nm, &T->attn_out[l]);
        sprintf(nm, "layer%02u.hada_out", l);
        needle_trace_print_stat(nm, &T->hada_out[l]);
        sprintf(nm, "layer%02u.lane_out", l);
        needle_trace_print_stat(nm, &T->lane_out[l]);
        sprintf(nm, "layer%02u.lane_mean", l);
        needle_trace_print_stat(nm, &T->lane_mean[l]);
        sprintf(nm, "layer%02u.norm_in", l);
        needle_trace_print_stat(nm, &T->norm_in_out[l]);
        sprintf(nm, "layer%02u.mha_out", l);
        needle_trace_print_stat(nm, &T->mha_out[l]);
        sprintf(nm, "layer%02u.post_norm", l);
        needle_trace_print_stat(nm, &T->post_norm_out[l]);
        sprintf(nm, "layer%02u.pre_hada", l);
        needle_trace_print_stat(nm, &T->pre_hada_out[l]);
    }
    if (needle_trace_have0) {
        printf("  runtime hpost(layer0): min=%.6g max=%.6g absmax=%.6g\n",
               (double)T->mhc_post_out[0].mn, (double)T->mhc_post_out[0].mx,
               (double)T->mhc_post_out[0].amax);
        printf("  runtime hres(layer0): ");
        for (int z = 0; z < NEEDLE_MAX_LANES * NEEDLE_MAX_LANES; z++) {
            if (z && z % 4 == 0) printf("| ");
            if (z < 16) printf("%.6f ", (double)needle_trace_hres0[z]);
        }
        printf("\n");
    }
    if (needle_trace_mlp_dump) {
        printf("  (layer %d MLP stages)\n", needle_trace_mlp_layer);
        needle_trace_print_stat("mlp.d1z", &T->mlp_s1_d1z);
        needle_trace_print_stat("mlp.silu", &T->mlp_s3_silu);
        needle_trace_print_stat("mlp.d3z", &T->mlp_s5_d3z);
        needle_trace_print_stat("mlp.out", &T->mlp_s6_out);
        needle_trace_print_stat("mlp.cond", &T->mlp_cond);
        needle_trace_mlp_dump = 0;
    }
    needle_trace_print_stat("engram_indices", &T->engram_idx);
    needle_trace_print_stat("final_norm", &T->final_norm);
    needle_trace_print_stat("logits", &T->logits);
    if (needle_trace_raw) {
        for (uint32_t l = 0; l < m->header.num_layers; l++) {
            uint32_t d;
            printf("lanemean_vec %u", l);
            for (d = 0; d < m->header.d_model && d < NEEDLE_TRACE_D_MAX; d++)
                printf(" %.6g", (double)needle_trace_lanemean[l][d]);
            printf("\n");
        }
    }
}

#define NEEDLE_TRACE_STAT(field, ptr, n)                          \
    do { if (needle_trace_on) needle_stat_add(&needle_trace_state.field, (ptr), (n)); } while (0)
// NOTE: the recorded engram indices accumulate across positions (the caller
// resets needle_trace_engram_count), so a whole-sequence trace keeps them all.
#define NEEDLE_TRACE_BEGIN()                                      \
    do { if (needle_trace_on) needle_trace_reset(); } while (0)
#else
#define NEEDLE_TRACE_STAT(field, ptr, n) ((void)0)
#define NEEDLE_TRACE_BEGIN() ((void)0)
#endif

// ---------------------------------------------------------------------------
// Forward pass
// ---------------------------------------------------------------------------

// Token-history helpers.  Tokens live in a NEEDLE_CTX ring, so a position is
// only addressable while it is inside the window the caller is walking.
static int needle_token_at(const Needle *m, int pos) {
    return m->state.tokens[pos % NEEDLE_CTX];
}

static int needle_is_pad(const Needle *m, int pos) {
    return needle_token_at(m, pos) == (int)m->tokenizer.pad_id;
}

static int needle_is_global(const NeedleHeader *h, int layer) {
    if (layer < 0) return 0;
    if (layer < 32) return (int)((h->global_mask_lo >> layer) & 1u);
    if (layer < 64) return (int)((h->global_mask_hi >> (layer - 32)) & 1u);
    return 0;
}

static void needle_rope(float *x, const NeedleState *s, int half, int pos) {
    const float *c = s->rope_cos + (size_t)pos * half;
    const float *sn = s->rope_sin + (size_t)pos * half;
    for (int k = 0; k < half; k++) {
        float x1 = x[k], x2 = x[k + half];
        x[k] = x1 * c[k] - x2 * sn[k];
        x[k + half] = x2 * c[k] + x1 * sn[k];
    }
}

// Per-head symmetric absmax int8: scale = absmax/127, q = clamp(round(v/scale)).
static float needle_quant_i8(int8_t *q, const float *v, int n) {
    float s = 0.0f;
    for (int i = 0; i < n; i++) {
        float a = fabsf(v[i]);
        if (a > s) s = a;
    }
    if (s == 0.0f) {
        for (int i = 0; i < n; i++) q[i] = 0;
        return 1.0f;
    }
    {
        float scale = s / 127.0f;
        for (int i = 0; i < n; i++) {
            float t = v[i] / scale;
            int iv = (int)lrintf(t);  // default rounding mode: ties to even
            if (iv > 127) iv = 127;
            if (iv < -127) iv = -127;
            q[i] = (int8_t)iv;
        }
        return scale;
    }
}

// Log-domain Sinkhorn over an n x n log matrix, 20 iterations, matching
// architecture._sinkhorn (row logsumexp then column logsumexp), then exp.
static void needle_sinkhorn(float *dst, float *logk, int n, int iters) {
    for (int it = 0; it < iters; it++) {
        for (int i = 0; i < n; i++) {
            float m = logk[i * n];
            for (int j = 1; j < n; j++) if (logk[i * n + j] > m) m = logk[i * n + j];
            if (m <= -1e30f) continue;
            {
                float sum = 0.0f;
                for (int j = 0; j < n; j++) sum += expf(logk[i * n + j] - m);
                float lse = m + logf(sum);
                for (int j = 0; j < n; j++) logk[i * n + j] -= lse;
            }
        }
        for (int j = 0; j < n; j++) {
            float m = logk[j];
            for (int i = 1; i < n; i++) if (logk[i * n + j] > m) m = logk[i * n + j];
            if (m <= -1e30f) continue;
            {
                float sum = 0.0f;
                for (int i = 0; i < n; i++) sum += expf(logk[i * n + j] - m);
                float lse = m + logf(sum);
                for (int i = 0; i < n; i++) logk[i * n + j] -= lse;
            }
        }
    }
    for (int i = 0; i < n * n; i++) dst[i] = expf(logk[i]);
}

#if CACTUS_QK_BATCH
// Split only at ring boundaries or padding. A strided batch never crosses
// into the next layer or touches a masked key, even on a wrapped window.
static int needle_self_scores(const Needle *m, int layer, int hh, int kvh,
                              int lo, int nkeys, float inv, float *scores) {
    const NeedleState *s = &m->state;
    const size_t dim = m->header.qk_head_dim, heads = m->header.num_kv_heads;
    const size_t stride = heads * (dim + m->header.v_head_dim);
    const int8_t *q = s->q_i8 + hh * dim;
    size_t dot_bytes = dim;
#if NEEDLE_QK_PAD
    _Alignas(64) int8_t padded[48 + NEEDLE_QK_PAD] = {0};
    // Each slot contains all K heads followed by all V heads. Never cross
    // a slot boundary, even for the last head at the end of the arena.
    if (dim == 48 && kvh * dim + sizeof(padded) <= stride) {
        memcpy(padded, q, dim);
        q = padded;
        dot_bytes = sizeof(padded);
    }
#endif
    int32_t dots[NEEDLE_CTX];
    int valid = 0;
    for (int i = 0; i < nkeys; ) {
        if (needle_is_pad(m, lo+i)) { scores[i++] = -1e30f; continue; }
        const int slot = (lo+i) % NEEDLE_CTX;
        int count = 1;
        while (i+count < nkeys && slot+count < NEEDLE_CTX &&
               !needle_is_pad(m, lo+i+count)) ++count;
        const size_t row = (size_t)layer * NEEDLE_CTX + slot;
        MiCo_Q8_MatVecStrided(dots, q, s->kv + row*stride + kvh*dim, count, dot_bytes, stride);
        for (int j = 0; j < count; ++j) {
            float ks = s->kv_k_scale[(row+j)*heads + kvh];
            scores[i+j] = (float)dots[j] * (s->q_scale[hh] * ks) * inv;
        }
        valid += count;
        i += count;
    }
    return valid;
}
#else
// Q and K, unlike the packed CQ codebooks, are ordinary signed INT8.
// Use the target's Q8 implementation only on aligned, complete words.
static int32_t needle_dot_i8(const int8_t *a, const int8_t *b, int n) {
    int32_t dot = 0;
#ifdef NEEDLE_MICO_QK
    if ((((uintptr_t)a | (uintptr_t)b | (uintptr_t)n) & 3u) == 0) {
        Tensor2D_Q8 x = {{1, (size_t)n}, (qbyte *)a, 1.0f, 8};
        Tensor2D_Q8 w = {{1, (size_t)n}, (qbyte *)b, 1.0f, 8};
        MiCo_Q8_MatMul(&dot, &x, &w);
        return dot;
    }
#endif
    for (int d = 0; d < n; d++) dot += (int32_t)a[d] * b[d];
    return dot;
}
#endif

// Multi-head attention for one position: q/k/v projections, causal conv taps,
// per-head ZCRMSNorm, half-split RoPE, int8 KV cache, sliding-window/global
// masking, gate_proj and out_proj.
static void needle_attention(Needle *m, int layer, const float *x, int pos, float *out) {
    const NeedleHeader *h = &m->header;
    NeedleState *s = &m->state;
    const NeedleLayer *wl = &m->weights.layer[layer];
    const int NH = (int)h->num_heads, NKV = (int)h->num_kv_heads;
    const int QK = (int)h->qk_head_dim, VD = (int)h->v_head_dim;
    const int qdim = NH * QK, kdim = NKV * QK, vdim = NKV * VD;
    const int qkv_elems = qdim + kdim + vdim;
    const int taps = (int)h->qkv_conv_taps;
    const int ctxn = NEEDLE_CTX;
    const int per = NKV * (QK + VD);
    const int rep = NH / NKV;

    needle_cq_matvec(s->q, &wl->q_proj, x);
    needle_cq_matvec(s->k, &wl->k_proj, x);
    needle_cq_matvec(s->v, &wl->v_proj, x);
#ifdef NEEDLE_TRACE
    if (layer == needle_trace_layer) {
        needle_trace_vec("q_raw", s->q, qdim);
        needle_trace_vec("k_raw", s->k, kdim);
        needle_trace_vec("v_raw", s->v, vdim);
    }
#endif

    if (taps > 0) {
        // The causal conv taps need each layer's own q/k/v history: the layer
        // weights differ, so a single shared ring buffer would feed layer `l`
        // the q/k/v that layer `L-1` wrote at the previous position.
        float *hist_l = s->qkv_hist + (size_t)layer * (size_t)taps * qkv_elems;
        int slot = pos % taps;
        float *hist = hist_l + (size_t)slot * qkv_elems;
        memcpy(hist, s->q, (size_t)qdim * sizeof(float));
        memcpy(hist + qdim, s->k, (size_t)kdim * sizeof(float));
        memcpy(hist + qdim + kdim, s->v, (size_t)vdim * sizeof(float));
        memset(s->q_t, 0, (size_t)qdim * sizeof(float));
        memset(s->k_t, 0, (size_t)kdim * sizeof(float));
        memset(s->v_t, 0, (size_t)vdim * sizeof(float));
        for (int j = 0; j < taps; j++) {
            const float *zj;
            int pj = pos - j;
            if (pj < 0) break;
            if (!needle_is_global(h, layer) && h->sliding_window && (uint32_t)j >= h->sliding_window) break;
            if (j > 0 && needle_is_pad(m, pj)) continue;
            zj = hist_l + (size_t)(pj % taps) * qkv_elems;
            for (int c = 0; c < qdim; c++) s->q_t[c] += wl->q_taps[j * qdim + c] * zj[c];
            for (int c = 0; c < kdim; c++) s->k_t[c] += wl->k_taps[j * kdim + c] * zj[qdim + c];
            for (int c = 0; c < vdim; c++)
                s->v_t[c] += wl->v_taps[j * vdim + c] * zj[qdim + kdim + c];
        }
    } else {
        memcpy(s->q_t, s->q, (size_t)qdim * sizeof(float));
        memcpy(s->k_t, s->k, (size_t)kdim * sizeof(float));
        memcpy(s->v_t, s->v, (size_t)vdim * sizeof(float));
    }

    // per-head ZCRMSNorm (scale is raw and applied as 1+scale, doc 4.2/4.12)
    {
        Tensor2D_F32 ty, tx;
        Tensor1D_F32 ts;
        ty.shape[0] = (size_t)NH; ty.shape[1] = (size_t)QK; ty.data = s->q_t;
        tx = ty;
        ts.shape[0] = (size_t)QK; ts.data = wl->q_norm;
        MiCo_zcrmsnorm2d_f32(&ty, &tx, &ts, 1e-6f);
        ty.shape[0] = (size_t)NKV; ty.data = s->k_t;
        tx = ty;
        ts.data = wl->k_norm;
        MiCo_zcrmsnorm2d_f32(&ty, &tx, &ts, 1e-6f);
    }
    for (int hh = 0; hh < NH; hh++) {
        needle_rope(s->q_t + (size_t)hh * QK, s, QK / 2, pos);
        s->q_scale[hh] = needle_quant_i8(s->q_i8 + (size_t)hh * QK,
                                         s->q_t + (size_t)hh * QK, QK);
    }
    for (int hh = 0; hh < NKV; hh++) {
        int slot = pos % ctxn;
        int8_t *kbase = s->kv + ((size_t)layer * ctxn + slot) * per;
        int8_t *vbase = kbase + NKV * QK;
        needle_rope(s->k_t + (size_t)hh * QK, s, QK / 2, pos);
        s->kv_k_scale[((size_t)layer * ctxn + slot) * NKV + hh] =
            needle_quant_i8(kbase + (size_t)hh * QK, s->k_t + (size_t)hh * QK, QK);
        s->kv_v_scale[((size_t)layer * ctxn + slot) * NKV + hh] =
            needle_quant_i8(vbase + (size_t)hh * VD, s->v_t + (size_t)hh * VD, VD);
    }
#ifdef NEEDLE_TRACE
    if (layer == needle_trace_layer) {
        needle_trace_vec("q_t", s->q_t, qdim);
        needle_trace_vec("k_t", s->k_t, kdim);
        needle_trace_vec("v_t", s->v_t, vdim);
        {
            static float qdq[16384], kdq[4096], vdq[4096];
            int hh, d;
            for (hh = 0; hh < NH; hh++)
                for (d = 0; d < QK; d++)
                    qdq[hh * QK + d] = s->q_scale[hh] * (float)s->q_i8[hh * QK + d];
            for (hh = 0; hh < NKV; hh++) {
                int slot = pos % ctxn;
                const int8_t *kb = s->kv + ((size_t)layer * ctxn + slot) * per;
                const int8_t *vb = kb + NKV * QK;
                float ks = s->kv_k_scale[((size_t)layer * ctxn + slot) * NKV + hh];
                float vs = s->kv_v_scale[((size_t)layer * ctxn + slot) * NKV + hh];
                for (d = 0; d < QK; d++)
                    kdq[hh * QK + d] = ks * (float)kb[hh * QK + d];
                for (d = 0; d < VD; d++)
                    vdq[hh * VD + d] = vs * (float)vb[hh * VD + d];
            }
            needle_trace_vec("q_dq", qdq, qdim);
            needle_trace_vec("k_dq", kdq, kdim);
            needle_trace_vec("v_dq", vdq, vdim);
            needle_trace_vec("q_scale", s->q_scale, NH);
        }
    }
#endif

    {
        int lo = 0;
        float inv = 1.0f / sqrtf((float)QK);
        if (pos >= ctxn) lo = pos - ctxn + 1;
        if (h->kv_window) {
            int klo = pos - (int)h->kv_window + 1;
            if (klo > lo) lo = klo;
        }
        if (!needle_is_global(h, layer) && h->sliding_window) {
            int slo = pos - (int)h->sliding_window + 1;
            if (slo > lo) lo = slo;
        }
        for (int hh = 0; hh < NH; hh++) {
            int kvh = hh / rep;
            float *sc = s->att + (size_t)hh * ctxn;
            int nkeys = pos - lo + 1;
#if CACTUS_QK_BATCH
            int nvalid = needle_self_scores(m, layer, hh, kvh, lo, nkeys, inv, sc);
#else
            int nvalid = 0;
            for (int j = lo; j <= pos; j++) {
                int slot = j % ctxn;
                const int8_t *kp = s->kv + ((size_t)layer * ctxn + slot) * per + kvh * QK;
                int32_t dot = 0;
                float ks;
                if (needle_is_pad(m, j)) { sc[j - lo] = -1e30f; continue; }
                dot = needle_dot_i8(s->q_i8 + (size_t)hh * QK, kp, QK);
                // Dequantise: an int8 lane is v = q_i8 * scale, so the
                // integer dot must be *multiplied* by q_scale * k_scale.
                ks = s->kv_k_scale[((size_t)layer * ctxn + slot) * NKV + kvh];
                sc[j - lo] = (float)dot * (s->q_scale[hh] * ks) * inv;
                nvalid++;
            }
#endif
            if (nvalid == 0) {
                for (int d = 0; d < VD; d++) out[hh * VD + d] = 0.0f;
                continue;
            }
            {
                Tensor2D_F32 ty, tx;
                ty.shape[0] = 1; ty.shape[1] = (size_t)nkeys; ty.data = sc;
                tx = ty;
#ifdef NEEDLE_TRACE
                if (layer == needle_trace_layer && hh == 0)
                    needle_trace_vec("score0", sc, nkeys);
#endif
                MiCo_softmax2d_f32(&ty, &tx, -1);
#ifdef NEEDLE_TRACE
                if (layer == needle_trace_layer && hh == 0)
                    needle_trace_vec("prob0", sc, nkeys);
#endif
            }
            for (int d = 0; d < VD; d++) {
                float acc = 0.0f;
                for (int j = lo; j <= pos; j++) {
                    float p = sc[j - lo];
                    if (p > 0.0f) {
                        int slot = j % ctxn;
                        acc += p * (float)s->kv[((size_t)layer * ctxn + slot) * per
                                               + NKV * QK + kvh * VD + d]
                             * s->kv_v_scale[((size_t)layer * ctxn + slot) * NKV + kvh];
                    }
                }
                out[hh * VD + d] = acc;
            }
        }
    }
    // gate = sigmoid(x @ gate_proj^T) applied to the attention output, then
    // out_proj. Reuse the spent gate buffer: q has NH*QK entries, which is
    // smaller than the NH*VD output for the shipped 48/64 head dimensions.
    needle_cq_matvec(s->gate_out, &wl->gate_proj, x);
    for (int i = 0; i < NH * VD; i++) out[i] *= needle_sigmoid(s->gate_out[i]);
    needle_cq_matvec(s->gate_out, &wl->out_proj, out);
    memcpy(out, s->gate_out, (size_t)NH * VD * sizeof(float));
}

// Engram n-gram memory for one position: hash the n-gram, gate by validity,
// gather the table rows, project with key_proj/value_proj, apply the causal
// value taps, then the attention-style injection into the block input.
static void needle_engram(Needle *m, int site, int layer, int pos, float *u) {
    const NeedleHeader *h = &m->header;
    NeedleState *s = &m->state;
    const NeedleWeights *w = &m->weights;
    const int D = (int)h->d_model;
    const int sub = (int)h->engram_sub_dim;
    const int nt = (int)h->num_engram_tables;
    const int heads = nt / (int)h->num_engram_orders;
    const uint32_t stride = h->engram_seed_heads ? h->engram_seed_heads : (uint32_t)heads;
    const int ctaps = (int)h->engram_conv_taps;
    const int dil = (int)h->engram_conv_dilation;
    const int hslots = ctaps * dil;
    float *kv = s->engram_k + (size_t)site * D;
    float *vv = s->engram_v + (size_t)site * D;
    float *vh = s->engram_vhist + (size_t)site * hslots * D;
    (void)layer;

    for (uint32_t oi = 0; oi < h->num_engram_orders; oi++) {
        int order = (int)h->orders[oi];
        for (int hh = 0; hh < heads; hh++) {
            uint32_t acc = 0x9E3779B9u * (uint32_t)(oi * stride + (uint32_t)hh + 1u);
            uint32_t idx;
            int ok = (pos >= order - 1);
            float *dst = s->engram_e + (size_t)((int)oi * heads + hh) * sub;
            for (int j = 0; j < order; j++) {
                int pj = pos - j;
                uint32_t tk = (pj >= 0) ? (uint32_t)needle_token_at(m, pj) : 0u;
                acc = (acc ^ tk) * 0x01000193u;
            }
            acc ^= (acc >> 15);
            idx = acc % h->engram_slots;
#ifdef NEEDLE_TRACE
            if (needle_trace_on) {
                float fidx = (float)idx;
                needle_stat_add(&needle_trace_state.engram_idx, &fidx, 1);
                if (needle_trace_engram_count <
                    (int)(sizeof(needle_trace_engram_indices) / sizeof(int)))
                    needle_trace_engram_indices[needle_trace_engram_count++] = (int)idx;
            }
#endif
            // INFERRED: the whole n-gram window must be non-pad, not just the
            // last token (doc 4.6 states "position >= order-1").
            for (int j = 0; j < order && ok; j++) {
                int pj = pos - j;
                if (pj < 0 || needle_is_pad(m, pj)) ok = 0;
            }
            if (ok) {
                int row = (int)idx + ((int)oi * heads + hh) * (int)h->engram_slots;
                if (row >= w->engram_tables[site].out) row %= w->engram_tables[site].out;
                needle_cq_row_dequant(dst, &w->engram_tables[site], row);
            } else {
                memset(dst, 0, (size_t)sub * sizeof(float));
            }
        }
    }
    needle_cq_matvec(kv, &w->engram_key_proj[site], s->engram_e);
    needle_cq_matvec(s->engram_vraw, &w->engram_value_proj[site], s->engram_e);
    memcpy(vh + (size_t)(pos % hslots) * D, s->engram_vraw, (size_t)D * sizeof(float));
    memset(vv, 0, (size_t)D * sizeof(float));
    for (int j = 0; j < ctaps; j++) {
        const float *src;
        int pj = pos - j * dil;
        if (pj < 0) break;
        if (j > 0 && needle_is_pad(m, pj)) continue;
        src = vh + (size_t)(pj % hslots) * D;
        for (int d = 0; d < D; d++)
            vv[d] += w->engram_taps[site][j * D + d] * src[d];
    }
    NEEDLE_TRACE_STAT(engram_v_out[site], vv, D);
    NEEDLE_TRACE_STAT(engram_k_out[site], kv, D);
    needle_rms_unit(s->engram_tapv, u, D);
    needle_rms_unit(s->r1, kv, D);
    {
        float dot = 0.0f;
        float alpha;
        for (int d = 0; d < D; d++) dot += s->engram_tapv[d] * s->r1[d];
        alpha = needle_sigmoid(dot / sqrtf((float)D));
        // Accumulate the injection instead of writing straight into `u`: the
        // reference computes `block(u) - u` with the PRE-injection u, so the
        // mixer must be able to recover it (see the mHC residual below).
        if (alpha != 0.0f)
            for (int d = 0; d < D; d++) s->engram_inject[d] += alpha * vv[d];
    }
}

// Hadamard MLP: pad d_model to hada_n, three Monarch factor pairs with two
// seeded permutation gathers and a rank-8 conditional gate (doc 4.8).
//
// architecture._hada_blocks splits the padded width as
// b1 = 1 << ((n-1).bit_length() // 2) and b2 = n / b1, so the two factors of a
// pair are b1 x b1 and b2 x b2; they are only equal when n is an even power of
// two (32 x 32 at the shipped n = 1024, but 4 x 4 and 8 x 8 at the fixture's
// n = 32).  _kron_apply(z, a, b) is z as (b1, b2) -> a^T @ z @ b.
static void needle_monarch(float *z, int b1, int b2, const float *a, const float *bb,
                           float *t) {
    // architecture._kron_apply is einsum("...ij,ik,jl->...kl", z, a, b), i.e.
    // out[k,l] = sum_{i,j} a[i,k] * z[i,j] * b[j,l] = A^T Z B.  The factors are
    // only symmetric for Walsh initialisation, so A Z B^T (which agrees on the
    // tiny fixture) is wrong for the trained, asymmetric shipped factors.
    for (int i = 0; i < b1; i++)
        for (int l = 0; l < b2; l++) {
            float acc = 0.0f;
            for (int j = 0; j < b2; j++) acc += z[i * b2 + j] * bb[j * b2 + l];
            t[i * b2 + l] = acc;
        }
    for (int k = 0; k < b1; k++)
        for (int l = 0; l < b2; l++) {
            float acc = 0.0f;
            for (int i = 0; i < b1; i++) acc += a[i * b1 + k] * t[i * b2 + l];
            z[k * b2 + l] = acc;
        }
}

static void needle_hadamard_mlp(Needle *m, const NeedleLayer *wl,
                                const float *x, float *out) {
    const NeedleHeader *h = &m->header;
    NeedleState *s = &m->state;
    const int D = (int)h->d_model;
    const int n = (int)h->hada_n;
    const int b1 = 1 << ((32 - __builtin_clz((unsigned)n - 1)) / 2);
    const int b2 = n / b1;
    float *z = s->hada_z;

    // cond = 1 + softmax(x @ cond_v) @ cond_u
    for (int j = 0; j < 8; j++) {
        float acc = 0.0f;
        for (int i = 0; i < D; i++) acc += x[i] * wl->cond_v[i * 8 + j];
        s->cond_logits[j] = acc;
    }
    {
        float mx = s->cond_logits[0], sum = 0.0f;
        for (int j = 1; j < 8; j++) if (s->cond_logits[j] > mx) mx = s->cond_logits[j];
        for (int j = 0; j < 8; j++) {
            s->cond_logits[j] = expf(s->cond_logits[j] - mx);
            sum += s->cond_logits[j];
        }
        for (int j = 0; j < 8; j++) s->cond_logits[j] /= sum;
    }
    for (int i = 0; i < n; i++) {
        float acc = 0.0f;
        for (int j = 0; j < 8; j++) acc += s->cond_logits[j] * wl->cond_u[j * n + i];
        s->cond[i] = 1.0f + acc;
    }
    for (int i = 0; i < n; i++) z[i] = (i < D) ? x[i] : 0.0f;
    for (int i = 0; i < n; i++) z[i] *= wl->d1[i];
#ifdef NEEDLE_TRACE
    if (needle_trace_mlp_layer == 0) NEEDLE_TRACE_STAT(mlp_s1_d1z, z, n);
#endif
    needle_monarch(z, b1, b2, wl->w1a, wl->w1b, s->hada_t);
    for (int i = 0; i < n; i++) s->hada_t[i] = z[m->weights.hada_p1[i]];
    for (int i = 0; i < n; i++) {
        float v = wl->d2[i] * s->cond[i] * s->hada_t[i] + wl->b2[i];
        z[i] = needle_silu(v);
#ifdef NEEDLE_TRACE
    if (needle_trace_mlp_layer == 0) NEEDLE_TRACE_STAT(mlp_s3_silu, z, n);
#endif
    }
    needle_monarch(z, b1, b2, wl->w2a, wl->w2b, s->hada_t);
    for (int i = 0; i < n; i++) s->hada_t[i] = z[m->weights.hada_p2[i]];
    for (int i = 0; i < n; i++) z[i] = s->hada_t[i] * wl->d3[i];
#ifdef NEEDLE_TRACE
    if (needle_trace_mlp_layer == 0) NEEDLE_TRACE_STAT(mlp_s5_d3z, z, n);
#endif
    needle_monarch(z, b1, b2, wl->w3a, wl->w3b, s->hada_t);
    for (int i = 0; i < D; i++) out[i] = wl->d4[i] * z[i];
#ifdef NEEDLE_TRACE
    if (needle_trace_mlp_layer == 0) NEEDLE_TRACE_STAT(mlp_s6_out, z, n);
#endif
#ifdef NEEDLE_TRACE
    if (needle_trace_mlp_dump && needle_trace_mlp_layer == 0) {
        needle_stat_add(&needle_trace_state.mlp_cond, s->cond, n);
    }
#endif
}

float *needle_forward(Needle *m, int token, int pos) {
    NeedleHeader *h = &m->header;
    NeedleWeights *w = &m->weights;
    NeedleState *s = &m->state;
    const int D = (int)h->d_model;
    const int lanes = (int)h->mhc_lanes;
    const int nC = lanes * D;
    const int ctxn = NEEDLE_CTX;

    if (pos < 0 || pos >= ctxn || (uint32_t)pos >= h->max_seq_len ||
        token < 0 || (uint32_t)token >= h->vocab_size) return NULL;
    s->tokens[pos % ctxn] = token;
    NEEDLE_TRACE_BEGIN();

    // embedding lookup, scaled by sqrt(d_model), broadcast across mHC lanes
    needle_cq_row_dequant(s->emb, &w->embedding, token);
    {
        float es = sqrtf((float)D);
        for (int i = 0; i < D; i++) s->emb[i] *= es;
    }
    NEEDLE_TRACE_STAT(emb, s->emb, D);
    for (int l = 0; l < lanes; l++)
        memcpy(s->lane + (size_t)l * D, s->emb, (size_t)D * sizeof(float));

    for (int l = 0; l < (int)h->num_layers; l++) {
        const NeedleLayer *wl = &w->layer[l];
        const int lane_hot = l % lanes;
        float pre[NEEDLE_MAX_LANES], post[NEEDLE_MAX_LANES];

        // nx = aq(rms_unit(x_flat)) over the concatenated lanes
        for (int i = 0; i < nC; i++) s->flat[i] = s->lane[i];
        needle_rms_unit(s->nx, s->flat, nC);

        // hpre = sigmoid(a_pre*(nx @ phi_pre) + b_pre + pre_off)
        needle_cq_rows(s->mhc_dot, &w->mhc_phi_pre, s->nx, l * lanes, lanes);
        for (int j = 0; j < lanes; j++) {
            // mHC lane bias: the reference computes `8 * lane - 4` with `lane`
            // the one-hot lane *vector*, so the preferred lane always gets +4
            // and every other lane -4 (it does not scale with the lane index).
            float off = (j == lane_hot) ? 4.0f : -4.0f;
            float v = w->mhc_a_pre[l] * s->mhc_dot[j] + w->mhc_b_pre[l * lanes + j] + off;
            pre[j] = needle_sigmoid(v);
        }
        memset(s->u, 0, (size_t)D * sizeof(float));
        for (int j = 0; j < lanes; j++)
            for (int i = 0; i < D; i++)
                s->u[i] += pre[j] * s->lane[(size_t)j * D + i];
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) {
            needle_trace_vec("nx", s->nx, nC);
            needle_trace_vec("u_pre", s->u, D);
        }
#endif

        // engram injection happens before the block's first norm; the delta is
        // kept so that the mHC residual below can subtract the pre-injection u
        memset(s->engram_inject, 0, (size_t)D * sizeof(float));
        for (uint32_t site = 0; site < h->num_engram_sites; site++)
            if ((int)h->sites[site] == l) needle_engram(m, (int)site, l, pos, s->u);
        for (int i = 0; i < D; i++) s->u[i] += s->engram_inject[i];
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer)
            needle_trace_vec("u_eng", s->u, D);
#endif

        // block: norm_in -> attention -> post_norm -> gate*attn -> pre_hada -> MLP
        needle_zcrmsnorm_row(s->xn, s->u, wl->norm_in, D);
        NEEDLE_TRACE_STAT(norm_in_out[l], s->xn, D);
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) needle_trace_vec("norm_in", s->xn, D);
#endif
        needle_attention(m, l, s->xn, pos, s->attn_out);
        NEEDLE_TRACE_STAT(mha_out[l], s->attn_out, (int)h->num_heads * (int)h->v_head_dim);
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer)
            needle_trace_vec("mha", s->attn_out, (int)h->num_heads * (int)h->v_head_dim);
#endif
        needle_zcrmsnorm_row(s->r1, s->attn_out, wl->post_norm, D);
        NEEDLE_TRACE_STAT(post_norm_out[l], s->r1, D);
        {
            float g = needle_sigmoid(wl->attn_gate[0]);
            for (int i = 0; i < D; i++) s->blk[i] = s->u[i] + g * s->r1[i];
        }
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) needle_trace_vec("post_norm", s->r1, D);
#endif
        // Trace naming follows the reference fixture generator: "attn_out" is
        // the attention sub-layer's residual sum (the input to the Hadamard
        // MLP), "hada_out" is that sum plus the MLP output.
        NEEDLE_TRACE_STAT(attn_out[l], s->blk, D);
#ifdef NEEDLE_MODAL_TENSORS
        needle_cross(m, l);
#endif
        needle_zcrmsnorm_row(s->xn, s->blk, wl->pre_hada, D);
        NEEDLE_TRACE_STAT(pre_hada_out[l], s->xn, D);
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) {
            needle_trace_vec("blk_attn", s->blk, D);
            needle_trace_vec("pre_hada", s->xn, D);
        }
#endif
#ifdef NEEDLE_TRACE
        needle_trace_mlp_layer = l;
#endif
        needle_hadamard_mlp(m, wl, s->xn, s->r1);
        for (int i = 0; i < D; i++) s->blk[i] += s->r1[i];
        NEEDLE_TRACE_STAT(hada_out[l], s->blk, D);
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) {
            needle_trace_vec("mlp", s->r1, D);
            needle_trace_vec("hada_out", s->blk, D);
        }
#endif

        // mHC: hpost, sinkhorn(hres), new_x = hres @ x + hpost*(block(x)-u)
        needle_cq_rows(s->mhc_dot, &w->mhc_phi_post, s->nx, l * lanes, lanes);
        for (int j = 0; j < lanes; j++) {
            float off = (j == lane_hot) ? 0.0f : -4.0f;
            float v = w->mhc_a_post[l] * s->mhc_dot[j] + w->mhc_b_post[l * lanes + j] + off;
            post[j] = 2.0f * needle_sigmoid(v);
        }
        NEEDLE_TRACE_STAT(mhc_post_out[l], post, lanes);
        needle_cq_rows(s->mhc_res, &w->mhc_phi_res, s->nx, l * lanes * lanes,
                       lanes * lanes);
        for (int i = 0; i < lanes * lanes; i++)
            s->mhc_res[i] = w->mhc_a_res[l] * s->mhc_res[i]
                          + w->mhc_b_res[(size_t)l * lanes * lanes + i];
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) {
            needle_trace_vec("pre", pre, lanes);
            needle_trace_vec("post", post, lanes);
            needle_trace_vec("hres_raw", s->mhc_res, lanes * lanes);
        }
#endif
        needle_sinkhorn(s->hres, s->mhc_res, lanes, 20);
#ifdef NEEDLE_TRACE
        if (l == needle_trace_layer) needle_trace_vec("hres", s->hres, lanes * lanes);
#endif
        for (int j = 0; j < lanes; j++)
            for (int d = 0; d < D; d++) {
                float acc = 0.0f;
                for (int i = 0; i < lanes; i++)
                    acc += s->hres[j * lanes + i] * s->lane[(size_t)i * D + d];
                s->mhc_new[(size_t)j * D + d] =
                    acc + post[j] * (s->blk[d] - (s->u[d] - s->engram_inject[d]));
            }
        memcpy(s->lane, s->mhc_new, (size_t)nC * sizeof(float));
        NEEDLE_TRACE_STAT(lane_out[l], s->lane, nC);
#ifdef NEEDLE_TRACE
        if (l == 0) {
            for (int zz = 0; zz < lanes * lanes; zz++) needle_trace_hres0[zz] = s->hres[zz];
            for (int zz = 0; zz < nC; zz++) needle_trace_lane0[zz] = s->lane[zz];
            needle_trace_have0 = 1;
        }
#endif
        {
            float mean[NEEDLE_HADA_MAX];
            int dd, ll;
            for (dd = 0; dd < D; dd++) mean[dd] = 0.0f;
            for (ll = 0; ll < lanes; ll++)
                for (dd = 0; dd < D; dd++) mean[dd] += s->lane[(size_t)ll * D + dd];
            for (dd = 0; dd < D; dd++) mean[dd] /= (float)lanes;
            NEEDLE_TRACE_STAT(lane_mean[l], mean, D);
#ifdef NEEDLE_TRACE
            for (dd = 0; dd < D && dd < NEEDLE_TRACE_D_MAX; dd++)
                needle_trace_lanemean[l][dd] = mean[dd];
#endif
        }
    }

    // lane mean, final norm, tied head over out_vocab rows
    memset(s->xn, 0, (size_t)D * sizeof(float));
    for (int l = 0; l < lanes; l++)
        for (int d = 0; d < D; d++) s->xn[d] += s->lane[(size_t)l * D + d];
    for (int d = 0; d < D; d++) s->xn[d] /= (float)lanes;
    needle_zcrmsnorm_row(s->r1, s->xn, w->final_norm, D);
    NEEDLE_TRACE_STAT(final_norm, s->r1, D);
    needle_cq_rows(s->logits, &w->embedding, s->r1, 0, (int)h->out_vocab);
    NEEDLE_TRACE_STAT(logits, s->logits, (int)h->out_vocab);
    return s->logits;
}

// ---------------------------------------------------------------------------
// Sampler
// ---------------------------------------------------------------------------

typedef struct {
    int vocab_size;
    float temperature;
    int top_k;
    unsigned long long rng_state;
} NeedleSampler;

static NEEDLE_UNUSED unsigned int needle_random_u32(unsigned long long *state) {
    *state ^= *state >> 12;
    *state ^= *state << 25;
    *state ^= *state >> 27;
    return (unsigned int)((*state * 0x2545F4914F6CDD1Dull) >> 32);
}

static NEEDLE_UNUSED float needle_random_f32(unsigned long long *state) {
    return (float)(needle_random_u32(state) >> 8) / 16777216.0f;
}

static NEEDLE_UNUSED int needle_argmax(const float *x, int n) {
    int best = 0;
    for (int i = 1; i < n; i++) if (x[i] > x[best]) best = i;
    return best;
}

// Greedy at temperature 0, otherwise temperature + top-k sampling.
static NEEDLE_UNUSED int needle_sample(NeedleSampler *sm, float *logits, int *scratch) {
    if (sm->temperature <= 0.0f) return needle_argmax(logits, sm->vocab_size);
    for (int i = 0; i < sm->vocab_size; i++) logits[i] /= sm->temperature;
    if (sm->top_k <= 0 || sm->top_k >= sm->vocab_size) {
        Tensor2D_F32 ty, tx;
        float coin;
        ty.shape[0] = 1; ty.shape[1] = (size_t)sm->vocab_size; ty.data = logits;
        tx = ty;
        MiCo_softmax2d_f32(&ty, &tx, -1);
        coin = needle_random_f32(&sm->rng_state);
        {
            float cdf = 0.0f;
            for (int i = 0; i < sm->vocab_size; i++) {
                cdf += logits[i];
                if (coin < cdf) return i;
            }
        }
        return sm->vocab_size - 1;
    } else {
        int k = sm->top_k;
        float maxv, sum = 0.0f, coin;
        for (int i = 0; i < k; i++) scratch[i] = -1;
        for (int v = 0; v < sm->vocab_size; v++) {
            int j = k - 1;
            if (scratch[j] >= 0 && logits[v] <= logits[scratch[j]]) continue;
            while (j > 0 && (scratch[j - 1] < 0 || logits[v] > logits[scratch[j - 1]])) {
                scratch[j] = scratch[j - 1];
                j--;
            }
            scratch[j] = v;
        }
        maxv = logits[scratch[0]];
        for (int i = 0; i < k; i++) {
            if (scratch[i] < 0) { scratch[i] = scratch[0]; continue; }
            logits[scratch[i]] = expf(logits[scratch[i]] - maxv);
            sum += logits[scratch[i]];
        }
        coin = needle_random_f32(&sm->rng_state) * sum;
        {
            float cdf = 0.0f;
            for (int i = 0; i < k; i++) {
                cdf += logits[scratch[i]];
                if (coin < cdf) return scratch[i];
            }
        }
        return scratch[k - 1];
    }
}

// ---------------------------------------------------------------------------
// Generation
// ---------------------------------------------------------------------------

static NEEDLE_UNUSED int needle_generate(Needle *m, const int *prompt, int n_prompt,
                                        int max_new, NeedleSampler *sm, int print_ids) {
    char piece[512];
    int gen_ids[NEEDLE_CTX];
    int ngen = 0, pos = 0, token;
    if (n_prompt <= 0 || n_prompt > NEEDLE_CTX) return -1;
    if (max_new < 0 || max_new > NEEDLE_CTX - n_prompt + 1 ||
        (uint64_t)n_prompt + max_new > (uint64_t)m->header.max_seq_len + 1) return -1;
    if (max_new == 0) return 0;
    token = prompt[0];
    while (pos < NEEDLE_CTX) {
        float *logits = needle_forward(m, token, pos);
        int next, sampling;
        if (logits == NULL) return -1;
        // Prompt positions are teacher-forced; only positions at or after the
        // last prompt token are sampled (and only those count against max_new).
        sampling = (pos >= n_prompt - 1);
        next = sampling ? needle_sample(sm, logits, m->state.topk) : prompt[pos + 1];
        if (print_ids && sampling && ngen == 0) {
            int top[8], i2;
            for (i2 = 0; i2 < 8; i2++) top[i2] = -1;
            for (i2 = 0; i2 < sm->vocab_size; i2++) {
                int j3 = 7;
                if (top[j3] >= 0 && logits[i2] <= logits[top[j3]]) continue;
                while (j3 > 0 && (top[j3 - 1] < 0 || logits[i2] > logits[top[j3 - 1]])) {
                    top[j3] = top[j3 - 1];
                    j3--;
                }
                top[j3] = i2;
            }
            printf("top8:");
            for (i2 = 0; i2 < 8 && top[i2] >= 0; i2++)
                printf(" %d:%.5g", top[i2], (double)logits[top[i2]]);
            printf("\n");
#ifdef NEEDLE_TRACE
            if (needle_trace_on) needle_trace_dump(m, pos);
#endif
        }
        pos++;
        if (sampling) {
            if (ngen < NEEDLE_CTX) gen_ids[ngen] = next;
            ngen++;
            if (print_ids) {
                if (ngen == 1) printf("gen:");
                printf(" %d", next);
            } else {
                needle_decode(&m->tokenizer, &next, 1, piece, (int)sizeof(piece));
                printf("%s", piece);
            }
#ifndef RISCV_VEXII
            fflush(stdout);
#endif
            if (next == (int)m->tokenizer.eos_id) break;
            if (ngen >= max_new) break;
        }
        token = next;
    }
    if (print_ids) {
        char text[4096];
        int n = ngen < NEEDLE_CTX ? ngen : NEEDLE_CTX;
        int w2 = needle_decode(&m->tokenizer, gen_ids, n, text, (int)sizeof(text));
        printf("\ngen_text:");
        for (int i = 0; i < w2; i++) putchar(text[i] == '\n' ? ' ' : text[i]);
        printf("\n");
    } else {
        printf("\n");
    }
    return ngen;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

#ifndef NEEDLE_NO_MAIN

#define NEEDLE_PROMPT_CAP NEEDLE_CTX

static const char *needle_default_prompt = "Hello";

static NEEDLE_UNUSED int needle_parse_int_list(const char *s, int *out, int cap) {
    int n = 0;
    while (*s) {
        int v = 0, any = 0;
        while (*s == ' ' || *s == ',') s++;
        if (!*s) break;
        if (n == cap) return -1;
        while (*s >= '0' && *s <= '9') {
            if (v > (INT32_MAX - (*s - '0')) / 10) return -1;
            v = v * 10 + (*s++ - '0');
            any = 1;
        }
        if (!any || (*s && *s != ' ' && *s != ',')) return -1;
        out[n++] = v;
    }
    return n;
}

static float needle_selftest_logits[16384];

int main(int argc, char **argv) {
    static Needle model;
    static int prompt_tokens[NEEDLE_PROMPT_CAP];
    static int token_list[NEEDLE_PROMPT_CAP];
    const char *prompt = needle_default_prompt;
    int use_tokens = 0, n_tokens = 0;
    int max_new = 16, dump_ids = 0, parse_only = 0, selftest = 0;
    float temperature = 0.0f;
    int top_k = 0;
    unsigned long long seed = 42;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--prompt") == 0 && i + 1 < argc) prompt = argv[++i];
        else if (strcmp(argv[i], "--tokens") == 0 && i + 1 < argc) {
            use_tokens = 1;
            n_tokens = needle_parse_int_list(argv[++i], token_list, NEEDLE_PROMPT_CAP);
        }
        else if (strcmp(argv[i], "--max-new") == 0 && i + 1 < argc) max_new = atoi(argv[++i]);
        else if (strcmp(argv[i], "--temperature") == 0 && i + 1 < argc)
            temperature = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--top-k") == 0 && i + 1 < argc) top_k = atoi(argv[++i]);
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc)
            seed = (unsigned long long)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--dump-ids") == 0) dump_ids = 1;
        else if (strcmp(argv[i], "--parse-only") == 0) parse_only = 1;
        else if (strcmp(argv[i], "--selftest") == 0) selftest = 1;
#ifdef NEEDLE_TRACE
        else if (strcmp(argv[i], "--trace") == 0) { needle_trace_on = 1; needle_trace_mlp_dump = 1; }
        else if (strcmp(argv[i], "--trace-raw") == 0) { needle_trace_on = 1; needle_trace_raw = 1; }
#endif
        else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--prompt TEXT | --tokens 1,2,3] [--max-new N]\n"
                   "          [--dump-ids] [--parse-only] [--selftest]\n"
                   "          [--temperature F] [--top-k N] [--seed N]\n", argv[0]);
            return 0;
        } else {
            printf("needle: unknown argument '%s' (try --help)\n", argv[i]);
            return 2;
        }
    }

    if (parse_only) {
        if (needle_parse_only(&model) != 0) return 1;
        return 0;
    }
    if (needle_build(&model) != 0) return 1;
    if (use_tokens) {
        if (n_tokens < 1) { printf("needle: invalid or overlong --tokens list\n"); return 1; }
        for (int i = 0; i < n_tokens; i++) {
            if ((uint32_t)token_list[i] >= model.header.vocab_size) {
                printf("needle: token %d outside vocabulary\n", token_list[i]);
                return 1;
            }
        }
    }

    if (dump_ids) {
        int n;
        if (use_tokens) {
            memcpy(prompt_tokens, token_list, (size_t)n_tokens * sizeof(int));
            n = n_tokens;
        } else {
            n = needle_encode(&model.tokenizer, prompt, prompt_tokens, NEEDLE_PROMPT_CAP);
            if (n < 0) { printf("needle: encode failed\n"); return 1; }
        }
        printf("prompt:");
        for (int i = 0; i < n; i++) printf(" %d", prompt_tokens[i]);
        printf("\n");
        if (max_new > 0) {
            NeedleSampler sm;
            sm.vocab_size = (int)model.header.out_vocab;
            sm.temperature = temperature;
            sm.top_k = top_k;
            sm.rng_state = seed ? seed : 42;
            if (needle_generate(&model, prompt_tokens, n, max_new, &sm, 1) < 0) {
                printf("needle: generation failed\n");
                return 1;
            }
        }
        return 0;
    }

    if (selftest) {
        int n = 0, ok = 1, run;
        if (model.header.out_vocab > sizeof(needle_selftest_logits) / sizeof(float)) return 1;
        int tok = (int)model.tokenizer.bos_id;
        if (tok < 0 || tok >= (int)model.tokenizer.n_pieces) tok = 1;
        for (run = 0; run < 3; run++) {
            needle_reset(&model);
            {
                float *lg = needle_forward(&model, tok, 0);
                if (lg == NULL) { printf("needle: selftest forward failed\n"); return 1; }
                if (run == 0) {
                    memcpy(needle_selftest_logits, lg,
                           (size_t)model.header.out_vocab * sizeof(float));
                    n = (int)model.header.out_vocab;
                } else if (memcmp(needle_selftest_logits, lg, (size_t)n * sizeof(float)) != 0) {
                    ok = 0;
                }
            }
        }
        printf("needle: selftest token=%d out_vocab=%d reproducible=%s\n",
               tok, n, ok ? "yes" : "NO");
        if (!ok) return 1;
        {
            int best = 0;
            for (int i = 1; i < n; i++)
                if (needle_selftest_logits[i] > needle_selftest_logits[best]) best = i;
            printf("needle: selftest argmax=%d logit=%g\n", best,
                   (double)needle_selftest_logits[best]);
        }
        return 0;
    }

    {
        NeedleSampler sm;
        int n_prompt;
        sm.vocab_size = (int)model.header.out_vocab;
        sm.temperature = temperature;
        sm.top_k = top_k;
        sm.rng_state = seed ? seed : 42;
        if (use_tokens) {
            memcpy(prompt_tokens, token_list, (size_t)n_tokens * sizeof(int));
            n_prompt = n_tokens;
        } else {
            n_prompt = needle_encode(&model.tokenizer, prompt, prompt_tokens,
                                     NEEDLE_PROMPT_CAP);
            if (n_prompt < 0) { printf("needle: encode failed\n"); return 1; }
        }
        if (n_prompt < 1) {
            printf("needle: prompt produced no tokens\n");
            return 1;
        }
        printf("prompt (%d tokens): ", n_prompt);
        {
            char piece[1024];
            needle_decode(&model.tokenizer, prompt_tokens, n_prompt, piece, (int)sizeof(piece));
            printf("%s\n", piece);
        }
        printf("completion: ");
        if (needle_generate(&model, prompt_tokens, n_prompt, max_new, &sm, 1) < 0) {
            printf("needle: generation failed\n");
            return 1;
        }
    }
    return 0;
}
#endif // NEEDLE_NO_MAIN
