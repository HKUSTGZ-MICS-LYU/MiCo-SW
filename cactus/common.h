// Private to cactus.c. The generated names refer only to the modality tail
// between final_norm and RAW. cx_check_case verifies the entire directory
// against the shape-checked Python archive before either walk can run.
typedef struct {
    const float *f;
    NeedleCq q;
} CxWeight;
static CxWeight cx_weights[NEEDLE_MODAL_TENSORS];
_Static_assert(sizeof(cx_names) / sizeof(*cx_names) == NEEDLE_MODAL_TENSORS, "wrong name map");

static int needle_modal_bind(Needle *m, NeedleWalkCtx *ctx, int first) {
    if (first + NEEDLE_MODAL_TENSORS + 1 != (int)m->header.num_tensors) return -1;
    for (int i = 0; i < NEEDLE_MODAL_TENSORS; ++i) {
        NeedleRecord r = needle_record(&m->header, m->archive, first + i);
        const uint8_t *src = m->archive + r.offset;
        CxWeight *w = &cx_weights[i];
        switch (r.dtype) {
        case NEEDLE_DTYPE_CQ:
            if (ctx->pass) needle_cq_bind(&w->q, &m->header, m->archive, &r);
            break;
        case NEEDLE_DTYPE_FP16:
            WALK_FP16(m, ctx->pass, first + i, cx_names[i], r.nbytes / 2, w->f);
            break;
        case NEEDLE_DTYPE_FP32:
            if (ctx->pass) w->f = (const float *)(const void *)src;
            break;
        default: return -1;
        }
    }
    return 0;
}

// No snprintf on the Vexii runtime. Our internal names use at most one
// two-digit layer number. Resolve once per layer, never once per MAC.
static const CxWeight *cx_find(const char *pattern, int index, int cq) {
    char name[96];
    size_t n = 0;
    if (index < 0 || index > 99 || strlen(pattern) >= sizeof(name)) exit(1);
    while (*pattern) {
        if (*pattern != '%') name[n++] = *pattern++;
        else {
            int padded = pattern[1] == '0';
            pattern += padded ? 4 : 2;  // %02d or %d
            if (padded || index >= 10) name[n++] = '0' + index / 10;
            name[n++] = '0' + index % 10;
        }
    }
    name[n] = 0;
    for (int i = 0; i < NEEDLE_MODAL_TENSORS; ++i) {
        if (strcmp(name, cx_names[i])) continue;
        const CxWeight *w = &cx_weights[i];
        if (cq ? w->q.packed != NULL : w->f != NULL) return w;
        break;
    }
    printf("CX_FAIL weight %s\n", name);
    exit(1);
    __builtin_unreachable();  // Vexii sim_stdlib declares exit without noreturn.
}

static const float *cx_f(const char *pattern, int index) { return cx_find(pattern, index, 0)->f; }
static const NeedleCq *cx_q(const char *pattern, int index) { return &cx_find(pattern, index, 1)->q; }

// The encoder's transient activations and persistent decoder cross KV never
// overlap. Explicit marks release an entire stage, with no heap fragmentation.
#ifndef CX_POOL_KB
#ifdef CX_MIRAGE
#define CX_POOL_KB (20 * 1024)
#else
#define CX_POOL_KB (10 * 1024)
#endif
#endif
static float cx_pool[CX_POOL_KB * 256] __attribute__((aligned(64)));
static size_t cx_used, cx_peak;
static size_t cx_mark(void) { return cx_used; }
static void cx_reset(size_t mark) {
    if (mark > cx_used) exit(1);
    cx_used = mark;
}
static float *cx_alloc(size_t n) {
    size_t base = cx_used;
    if (n > sizeof(cx_pool) / sizeof(float) - base) {
        printf("CX_FAIL pool: used=%u request=%u floats\n", (unsigned)base, (unsigned)n);
        exit(1);
    }
    cx_used += (n + 15u) & ~(size_t)15u;
    if (cx_used > cx_peak) cx_peak = cx_used;
    return cx_pool + base;
}

static void cx_a8(float *x, int n) {
    if (n < 1 || n > NEEDLE_DEQ_MAX_IN) exit(1);
    float scale = needle_quant_i8(needle_row_q, x, n);
    for (int i = 0; i < n; ++i) x[i] = scale * needle_row_q[i];
}

// [rows,in] @ CQ[out,in]. Decode each weight row once across ALL frames,
// keeping only O(in) expanded weights and at most a byte per activation.
static void cx_mm(float *y, const float *x, const NeedleCq *w, int rows, int a8) {
    size_t mark = cx_mark();
    const int in = w->in, out = w->out;
    if (in < 1 || in > NEEDLE_DEQ_MAX_IN || rows < 1) exit(1);
    int8_t *q = NULL;
    float *scale = NULL;
    if (a8) {
        q = (int8_t *)cx_alloc(((size_t)rows * in + 3) / 4);
        scale = cx_alloc(rows);
        for (int r = 0; r < rows; ++r)
            scale[r] = needle_quant_i8(q + r*in, x + r*in, in);
    }
    for (int o = 0; o < out; ++o) {
        needle_cq_row_dequant(needle_row_w, w, o);
        for (int r = 0; r < rows; ++r) {
            float s = 0;
            if (a8) {
                const int8_t *xr = q + r*in;
                for (int j = 0; j < in; ++j) s += (xr[j] * scale[r]) * needle_row_w[j];
            } else {
                const float *xr = x + r*in;
                for (int j = 0; j < in; ++j) s += xr[j] * needle_row_w[j];
            }
            y[r*out+o] = s;
        }
    }
    cx_reset(mark);
}
