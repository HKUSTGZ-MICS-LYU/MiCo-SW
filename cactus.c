// One offline input and one unmodified .cact per ELF. See CACTUS_VEXII.md
// in MiCo-python. No SDK, OS argv, filesystem or heap on the target.
#include CACTUS_HEADER
#define NEEDLE_NO_MAIN 1
#define NEEDLE_NO_TOKENIZER 1
#define NEEDLE_MICO_QK 1
#include "needle.c"

#if NEEDLE_CQ_MODE != NEEDLE_CQ_MODE_ROW || defined(USE_ALT_LAYOUT)
#error "The Cactus deployment uses row-wise A8 with standard-layout Q8 attention"
#endif

NEEDLE_INCLUDE_FILE(".rodata", CX_CASE_DATA, cx_case);
extern const uint8_t cx_case_start[], cx_case_end[];
static Needle model;

static int cx_check_case(void) {
    return (size_t)(needle_cact_end - needle_cact_start) == CX_MODEL_BYTES &&
           (size_t)(cx_case_end - cx_case_start) == CX_LAYOUT_BYTES + CX_PROBE_BYTES + CX_DATA_BYTES &&
           CX_LAYOUT_BYTES <= CX_MODEL_BYTES &&
           memcmp(needle_cact_start, cx_case_start, CX_LAYOUT_BYTES) == 0;
}

#ifdef NEEDLE_MODAL_TENSORS
#include "cactus/common.h"
#include "cactus/cross.h"
#endif

#ifdef CACTUS_PROBE
// Short RTL bring-up: decoder layer 0, BOS at position 0 (identity RoPE).
// Input is the precomputed norm_in vector, NOT an encoder or full forward.
// Validate both projected A8 vectors and the exact signed MiCo Q.K result.
static int cx_run(void) {
    if (needle_parse_header(&model)) return -1;
    const NeedleHeader *h = &model.header;
    const uint8_t *probe = cx_case_start + CX_LAYOUT_BYTES;
    const float *x = (const float *)(const void *)probe;
    if (h->qk_head_dim != 48 || CX_PROBE_BYTES != h->d_model * 4 + 96) return -1;
    int8_t qk[2][48 + NEEDLE_QK_PAD] __attribute__((aligned(16)));
#if NEEDLE_QK_PAD
    memset(qk, 0, sizeof(qk));
#endif
    for (int i = 0; i < 2; ++i) {
        NeedleRecord proj = needle_record(h, model.archive, 2+i);
        NeedleRecord taps = needle_record(h, model.archive, 5+i);
        NeedleRecord norm = needle_record(h, model.archive, 8+i);
        if (proj.dtype != NEEDLE_DTYPE_CQ || proj.shape[0] < 48 || proj.shape[1] != h->d_model ||
            taps.dtype != NEEDLE_DTYPE_FP16 || taps.nbytes < 96 ||
            norm.dtype != NEEDLE_DTYPE_FP16 || norm.nbytes != 96) return -1;
        NeedleCq w;
        needle_cq_bind(&w, h, model.archive, &proj);
        float z[48], gamma[48];
        needle_cq_rows(z, &w, x, 0, 48);
        for (int j = 0; j < 48; ++j) {
            z[j] *= needle_f16_to_f32(rd_u16(model.archive + taps.offset + 2*j));
            gamma[j] = needle_f16_to_f32(rd_u16(model.archive + norm.offset + 2*j));
        }
        needle_zcrmsnorm_row(z, z, gamma, 48);
        needle_quant_i8(qk[i], z, 48);
    }
#if CACTUS_QK_BATCH
    int32_t dot;
    MiCo_Q8_MatVecStrided(&dot, qk[0], qk[1], 1, sizeof(qk[0]), sizeof(qk[0]));
#else
    int dot = needle_dot_i8(qk[0], qk[1], 48);
#endif
    printf("CX_PROBE %s QK=%d expected=%d\n", CX_FAMILY, dot, CX_PROBE_DOT);
    return dot != CX_PROBE_DOT || memcmp(qk[0], probe + h->d_model * 4, 48) ||
           memcmp(qk[1], probe + h->d_model * 4 + 48, 48);
}
#else
#include "cactus/inference.h"
#endif

int main(void) {
    if (!cx_check_case() || cx_run()) {
        printf("CX_FAIL %s\n", CX_FAMILY);
        exit(1);  // Vexii startup treats any return from main as success.
    }
#ifdef CACTUS_PROBE
    printf("CX_PROBE_PASS %s\n", CX_FAMILY);
#else
    printf("CX_PASS %s\n", CX_FAMILY);
#endif
    return 0;
}
