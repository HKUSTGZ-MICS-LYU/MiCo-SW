// Whistle and Mirage share the same 8-head cross decoder. One memory
// projection per input, not per token; 120 bytes per (layer, row, head).
enum { CX_D = 512, CX_H = 8, CX_K = 48, CX_V = 64, CX_L = 8, CX_ROWS = 375 };
typedef struct {
    float ks, vs;
    int8_t k[CX_K], v[CX_V];
} CxKV;
typedef struct {
    CxKV *kv;
    const NeedleCq *query, *gate, *out;
    const float *norm, *qnorm, *post;
    float gain;
} CxCross;
static CxCross cx_cross[CX_L];
static int cx_rows;

#ifdef CX_WHISTLE
static void cx_audio_pe(float *mem, int rows) {
    const float gate = needle_sigmoid(*cx_f("pe_gate", 0));
    for (int j = 0; j < CX_D/2; ++j) {
        float freq = expf(j * (-logf(10000.0f) / (CX_D/2 - 1)));
        for (int i = 0; i < rows; ++i) {
            mem[i*CX_D+j] += gate * sinf(i*freq);
            mem[i*CX_D+j+CX_D/2] += gate * cosf(i*freq);
        }
    }
}
#endif

static int cx_prepare_cross(float *mem, int rows) {
    if (rows < 1 || rows > CX_ROWS) return -1;
    cx_rows = rows;
#ifdef CX_WHISTLE
    cx_audio_pe(mem, rows);
#endif
    for (int i = 0; i < rows; ++i) cx_a8(mem + i*CX_D, CX_D);
    for (int l = 0; l < CX_L; ++l) {
        CxCross *c = &cx_cross[l];
        c->query = cx_q("layer%02d.cross.q_proj", l);
        c->gate = cx_q("layer%02d.cross.gate_proj", l);
        c->out = cx_q("layer%02d.cross.out_proj", l);
        c->norm = cx_f("layer%02d.cross_norm", l);
        c->qnorm = cx_f("layer%02d.cross_q_norm", l);
        c->post = cx_f("layer%02d.post_cross_norm", l);
        c->gain = needle_sigmoid(*cx_f("layer%02d.cross_gate", l));
        const float *knorm = cx_f("layer%02d.cross_k_norm", l);
        c->kv = (CxKV *)cx_alloc(rows * CX_H * sizeof(CxKV) / sizeof(float));
        size_t mark = cx_mark();
        float *buf = cx_alloc(rows * CX_D);
        cx_mm(buf, mem, cx_q("layer%02d.cross.k_proj", l), rows, 0);
        for (int i = 0; i < rows*CX_H; ++i) {
            float *k = buf + i*CX_K;
            needle_zcrmsnorm_row(k, k, knorm, CX_K);
            c->kv[i].ks = needle_quant_i8(c->kv[i].k, k, CX_K);
        }
        cx_mm(buf, mem, cx_q("layer%02d.cross.v_proj", l), rows, 0);
        for (int i = 0; i < rows*CX_H; ++i)
            c->kv[i].vs = needle_quant_i8(c->kv[i].v, buf + i*CX_V, CX_V);
        cx_reset(mark);
    }
    return 0;
}

// s->blk is the residual after self-attention. Reuse only scratch that
// self-attention has finished with; in particular preserve nx and u for mHC.
static void needle_cross(Needle *m, int layer) {
    const CxCross *c = &cx_cross[layer];
    NeedleState *s = &m->state;
    needle_zcrmsnorm_row(s->xn, s->blk, c->norm, CX_D);
    needle_cq_matvec(s->q, c->query, s->xn);
    needle_cq_matvec(s->gate_out, c->gate, s->xn);
#if CACTUS_QK_BATCH
    // A widened load includes the first V bytes. Zero Q's extra lanes.
    enum { DOT_BYTES = CX_K + NEEDLE_QK_PAD };
    _Static_assert(offsetof(CxKV, k) + DOT_BYTES <= sizeof(CxKV), "K read exceeds CxKV");
    _Alignas(64) int8_t qi[DOT_BYTES] = {0};
    int32_t dots[CX_ROWS];
    const float denom = sqrtf((float)CX_K);
#endif
    for (int h = 0; h < CX_H; ++h) {
        float score[CX_ROWS];
        float *q = s->q + h*CX_K;
        needle_zcrmsnorm_row(q, q, c->qnorm, CX_K);
#if CACTUS_QK_BATCH
        float qs = needle_quant_i8(qi, q, CX_K);
        const int8_t *keys = (const int8_t *)(const void *)c->kv + h*sizeof(CxKV) + offsetof(CxKV, k);
        MiCo_Q8_MatVecStrided(dots, qi, keys, cx_rows, DOT_BYTES, CX_H*sizeof(CxKV));
        for (int i = 0; i < cx_rows; ++i)
            score[i] = dots[i] * (qs * c->kv[i*CX_H+h].ks) / denom;
#else
        float qs = needle_quant_i8(s->q_i8, q, CX_K);
        for (int i = 0; i < cx_rows; ++i) {
            const CxKV *p = &c->kv[i*CX_H+h];
            int32_t dot = needle_dot_i8(s->q_i8, p->k, CX_K);
            score[i] = dot * (qs * p->ks) / sqrtf((float)CX_K);
        }
#endif
        Tensor2D_F32 sc = {{1, (size_t)cx_rows}, score};
        MiCo_softmax2d_f32(&sc, &sc, -1);
        float *v = s->attn_out + h*CX_V;
        memset(v, 0, CX_V * sizeof(float));
        for (int i = 0; i < cx_rows; ++i) {
            const CxKV *p = &c->kv[i*CX_H+h];
            for (int j = 0; j < CX_V; ++j) v[j] += score[i] * (p->vs * p->v[j]);
        }
    }
    for (int j = 0; j < CX_D; ++j) s->attn_out[j] *= needle_sigmoid(s->gate_out[j]);
    needle_cq_matvec(s->r1, c->out, s->attn_out);
    needle_zcrmsnorm_row(s->r1, s->r1, c->post, CX_D);
    for (int j = 0; j < CX_D; ++j) s->blk[j] += c->gain * s->r1[j];
}
