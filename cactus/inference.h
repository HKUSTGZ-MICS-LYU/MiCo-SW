// Batch one, greedy. Print machine-readable IDs; the host decodes them using
// the original RAW tokenizer, including Mirage's out-of-vocabulary references.
#ifdef CX_MIRAGE
#include "mirage.h"
#include "ground.h"
#elif defined(CX_WHISTLE)
#include "whistle.h"
#endif

static float *cx_step(int token, int pos) {
    float *logits = needle_forward(&model, token, pos);
    if (!logits) return NULL;
    for (unsigned i = 0; i < model.header.out_vocab; ++i)
        if (!isfinite(logits[i])) return NULL;
    return logits;
}

static int cx_run(void) {
    const uint8_t *input = cx_case_start + CX_LAYOUT_BYTES + CX_PROBE_BYTES;
    if (needle_build(&model)) return -1;
    printf("CX_READY %s context=%d arena=%u\n", CX_FAMILY, NEEDLE_CTX, (unsigned)model.required_bytes);
    int ids[CX_MAX_NEW+1];
    int count = 0, pos = 0, token;
#ifdef CX_NEEDLE3
    _Static_assert(CX_PROMPT * 4 == CX_DATA_BYTES && CX_PROMPT >= 1, "invalid prompt");
    for (; pos < CX_PROMPT-1; ++pos) {
        token = (int)rd_u32(input + 4*pos);
        if (!cx_step(token, pos)) return -1;
    }
    token = (int)rd_u32(input + 4*pos);
#else
    float *mem = cx_alloc(CX_ROWS * CX_D);
    int rows;
#ifdef CX_WHISTLE
    _Static_assert(CX_DATA_BYTES == CX_SAMPLES * 2 && CX_SAMPLES <= 480000, "invalid PCM size");
    const int16_t *pcm = (const int16_t *)(const void *)input;
    int signal = 0;
    for (int i = 0; i < CX_SAMPLES; ++i) signal |= pcm[i];
    if (!signal) {
        printf("CX_SILENCE\nCX_TOKENS\n");
        return 0;
    }
    rows = whistle_encode(&model, pcm, CX_SAMPLES, mem);
#else
    _Static_assert(CX_DATA_BYTES == 512*512*3, "invalid RGB size");
    size_t mark = cx_mark();
    float *enc = cx_alloc(256*512), *stage8 = cx_alloc(64*64*128), *stage16 = cx_alloc(32*32*256);
    if (mirage_encode(input, CX_HEIGHT, CX_WIDTH, enc, stage8, stage16)) return -1;
    int ndet = 0, nreg = 0;
    float boxes[96][5];
    rows = mirage_ground(enc, stage8, stage16, CX_HEIGHT, CX_WIDTH, mem, &ndet, &nreg, boxes);
    cx_reset(mark);
    if (rows < 1 || ndet < 0 || ndet > 64 || nreg < 0 || nreg > 32) return -1;
    printf("CX_SLOTS %d %d\n", ndet, nreg);
    for (int i = 0; i < ndet + nreg; ++i) {
        printf("CX_BOX");
        for (int j = 0; j < 5; ++j) {
            if (!isfinite(boxes[i][j])) return -1;
            printf(" %d", (int)lrintf(boxes[i][j] * (j == 4 ? 1000000 : 1)));
        }
        printf("\n");
    }
#endif
    if (rows < 1 || rows > CX_ROWS) return -1;
    for (int i = 0; i < rows * CX_D; ++i) if (!isfinite(mem[i])) return -1;
    printf("CX_MEMORY %d %d\n", rows, CX_D);
    if (cx_prepare_cross(mem, rows)) return -1;
    printf("CX_POOL peak=%u capacity=%u\n", (unsigned)(cx_peak * 4), (unsigned)sizeof(cx_pool));
    float *first = cx_step(CX_BOS, pos++);
    if (!first) return -1;
    token = CX_TAG;
#ifdef CX_WHISTLE
    if (token < 0) token = 8192 + needle_argmax(first + 8192, 7);
#endif
    ids[count++] = token;
#endif
    for (int i = 0; i < CX_MAX_NEW; ++i) {
        float *logits = cx_step(token, pos++);
        if (!logits) return -1;
        token = needle_argmax(logits, 8192);
#ifdef CX_MIRAGE
        for (int j = 8203; j < 8203 + ndet; ++j) if (logits[j] > logits[token]) token = j;
        for (int j = 8267; j < 8267 + nreg; ++j) if (logits[j] > logits[token]) token = j;
#endif
        ids[count++] = token;
        if (token == CX_EOS) break;
#ifdef CX_END_TURN
        if (token == CX_END_TURN) break;
#endif
    }
    printf("CX_TOKENS");
    for (int i = 0; i < count; ++i) printf(" %d", ids[i]);
    printf("\n");
    return 0;
}
