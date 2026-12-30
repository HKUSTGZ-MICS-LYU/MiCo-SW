// Whistle audio v1, private to cactus.c. The loader validates the physical
// archive layout. Keep the encoder separate from the causal decoder KV state.
#ifndef CACTUS_WHISTLE_H
#define CACTUS_WHISTLE_H

enum {
    WH_FFT = 512, WH_WIN = 400, WH_HOP = 160, WH_MEL = 80, WH_CHANNELS = 128,
    WH_D = 512, WH_LANES = 4, WH_LAYERS = 8, WH_KERNEL = 9,
    WH_HEADS = 8, WH_KV = 2, WH_QK = 48, WH_V = 64,
};

// Select floor(.99 * (blocks-1)) in ascending order. For at most 1500
// complete 20 ms blocks, the largest 16 integer energies suffice. Even the
// smallest nonzero PCM16 block RMS is above the gain threshold of 1e-6.
static float wh_gain(const int16_t *pcm, int samples) {
    int blocks = samples / 320;
    if (!blocks) return 1.0f / 32768.0f;
    int rank = blocks - 1 - 99 * (blocks - 1) / 100;
    uint64_t top[16] = {0};
    for (int b = 0; b < blocks; b++) {
        uint64_t energy = 0;
        for (int i = 0; i < 320; i++) {
            int x = pcm[320 * b + i];
            energy += (uint32_t)(x * x);
        }
        if (energy <= top[rank]) continue;
        int j = rank;
        while (j && energy > top[j - 1]) {
            top[j] = top[j - 1];
            j--;
        }
        top[j] = energy;
    }
    return top[rank] ? (float)(0.1 / sqrt((double)top[rank] / 320.0)) : 1.0f / 32768.0f;
}

// Radix-2, unnormalised forward transform; input is in bit-reversed order.
static void wh_fft(float *re, float *im, const float *cosine, const float *sine) {
    for (int span = 2; span <= WH_FFT; span *= 2) {
        int step = WH_FFT / span;
        for (int base = 0; base < WH_FFT; base += span) {
            for (int j = 0; j < span / 2; j++) {
                int a = base + j, b = a + span / 2;
                float c = cosine[j * step], s = sine[j * step];
                float r = re[b] * c + im[b] * s, i = im[b] * c - re[b] * s;
                re[b] = re[a] - r;
                im[b] = im[a] - i;
                re[a] += r;
                im[a] += i;
            }
        }
    }
}

// [n,80] standardised log-mel power. The gain applies to the incomplete
// tail too. The window is symmetric (not periodic); padding is zero on both
// sides. Only the first n=max(2,samples/160) frames are retained.
static void wh_frontend(float *features, const int16_t *pcm, int samples, int n) {
    size_t mark = cx_mark();
    float gain = wh_gain(pcm, samples);
    const float *mel = cx_f("mel", 0);
    const double tau = 6.28318530717958647693;
    float *win = cx_alloc(WH_WIN), *re = cx_alloc(WH_FFT), *im = cx_alloc(WH_FFT);
    float *c = cx_alloc(WH_FFT / 2), *s = cx_alloc(WH_FFT / 2);
    uint8_t *rev8 = (uint8_t *)cx_alloc(256 / sizeof(float));
    for (int i = 0; i < WH_WIN; i++) win[i] = (float)(0.5 - 0.5 * cos(tau * i / (WH_WIN - 1)));
    for (int i = 0; i < WH_FFT / 2; i++) {
        c[i] = (float)cos(tau * i / WH_FFT);
        s[i] = (float)sin(tau * i / WH_FFT);
    }
    // Reverse the high eight bits by lookup; bit zero becomes bit eight.
    rev8[0] = 0;
    for (int i = 1; i < 256; i++) rev8[i] = rev8[i / 2] / 2 + (i & 1) * 128;
    // Each triangular mel filter has a short support in the [257,80] bank.
    uint16_t lo[WH_MEL], hi[WH_MEL];
    for (int m = 0; m < WH_MEL; m++) {
        int l = 0, r = WH_FFT / 2 + 1;
        while (l < r && !mel[l * WH_MEL + m]) l++;
        while (r > l && !mel[(r - 1) * WH_MEL + m]) r--;
        lo[m] = l;
        hi[m] = r;
    }
    for (int t = 0; t < n; t++) {
        memset(re, 0, WH_FFT * sizeof(float));
        memset(im, 0, WH_FFT * sizeof(float));
        for (int j = 0; j < WH_WIN; j++) {
            int i = t * WH_HOP + j - WH_WIN / 2;
            if (i >= 0 && i < samples) re[rev8[j / 2] + (j & 1) * 256] = pcm[i] * gain * win[j];
        }
        wh_fft(re, im, c, s);
        for (int j = 0; j <= WH_FFT / 2; j++) re[j] = re[j] * re[j] + im[j] * im[j];
        for (int m = 0; m < WH_MEL; m++) {
            float power = 0.0f;
            for (int j = lo[m]; j < hi[m]; j++) power += re[j] * mel[j * WH_MEL + m];
            features[t * WH_MEL + m] = logf(power + 0x1p-24f);
        }
    }
    for (int m = 0; m < WH_MEL; m++) {
        double mean = 0.0, ss = 0.0;
        for (int t = 0; t < n; t++) mean += features[t * WH_MEL + m];
        mean /= n;
        for (int t = 0; t < n; t++) {
            double d = features[t * WH_MEL + m] - mean;
            ss += d * d;
        }
        float denom = (float)sqrt(ss / (n - 1)) + 1e-5f;
        for (int t = 0; t < n; t++) {
            float *v = features + t * WH_MEL + m;
            *v = (*v - (float)mean) / denom;
        }
    }
    cx_reset(mark);
}

// Time-frequency-channel layout, 3x3 stride 2, padding 1, dilation 1.
// The first stage broadcasts a single input channel; the others are depthwise.
// offset is the input centre of the first output row relative to this tile.
static void wh_spatial(float *y, int rows, const float *x, int height, int width,
                       int channels, int offset, const float *w) {
    for (int t = 0; t < rows; t++) {
        for (int f = 0; f < width / 2; f++, y += WH_CHANNELS) {
            memset(y, 0, WH_CHANNELS * sizeof(float));
            for (int dy = 0; dy < 3; dy++) {
                int ti = 2 * t + offset + dy - 1;
                if (ti < 0 || ti >= height) continue;
                for (int dx = 0; dx < 3; dx++) {
                    int fi = 2 * f + dx - 1;
                    if (fi < 0 || fi >= width) continue;
                    const float *a = x + (ti * width + fi) * channels;
                    const float *b = w + (3 * dy + dx) * WH_CHANNELS;
                    for (int j = 0; j < WH_CHANNELS; j++) y[j] += a[channels == 1 ? 0 : j] * b[j];
                }
            }
        }
    }
}

static void wh_silu(float *x, int n) {
    for (int i = 0; i < n; i++) x[i] = needle_silu(x[i]);
}

static void wh_stem(float *out, const int16_t *pcm, int samples, int n, int frames) {
    size_t mark = cx_mark();
    const float *w = cx_f("stem.w", 0), *dw1 = cx_f("stem.dw_1", 0), *dw2 = cx_f("stem.dw_2", 0);
    const NeedleCq *pw1 = cx_q("stem.pw_1", 0), *pw2 = cx_q("stem.pw_2", 0);
    enum { TILE = 32, F1 = WH_MEL / 2, F2 = WH_MEL / 4, F3 = WH_MEL / 8, C = WH_CHANNELS };
    float *features = cx_alloc(n * WH_MEL), *flat = cx_alloc(frames * F3 * C);
    wh_frontend(features, pcm, samples, n);
    // A full first stage would need 30.72 MB for 30 s. Work backwards from
    // the requested output tile, including its left halo at each stage.
    for (int start = 0; start < frames; start += TILE) {
        size_t tile = cx_mark();
        int end = start + TILE < frames ? start + TILE : frames;
        int l2 = start ? 2 * start - 1 : 0, l1 = l2 ? 2 * l2 - 1 : 0;
        int r2 = 2 * end < (n + 3) / 4 ? 2 * end : (n + 3) / 4;
        int r1 = 2 * r2 < (n + 1) / 2 ? 2 * r2 : (n + 1) / 2;
        int n1 = r1 - l1, n2 = r2 - l2, n3 = end - start;
        float *a = cx_alloc(n1 * F1 * C), *b = cx_alloc(n2 * F2 * C), *d = cx_alloc(n2 * F2 * C);
        wh_spatial(a, n1, features, n, WH_MEL, 1, 2 * l1, w);
        wh_silu(a, n1 * F1 * C);
        wh_spatial(d, n2, a, n1, F1, C, 2 * l2 - l1, dw1);
        cx_mm(b, d, pw1, n2 * F2, 0);
        wh_silu(b, n2 * F2 * C);
        // Reuse d and a for the smaller final stage, keeping cx_mm disjoint.
        wh_spatial(d, n3, b, n2, F2, C, 2 * start - l2, dw2);
        cx_mm(a, d, pw2, n3 * F3, 0);
        // PyTorch flattens [time,channel,frequency], not [time,frequency,channel].
        for (int t = 0; t < n3; t++)
            for (int j = 0; j < C; j++)
                for (int f = 0; f < F3; f++)
                    flat[((start + t) * C + j) * F3 + f] = needle_silu(a[(t * F3 + f) * C + j]);
        cx_reset(tile);
    }
    cx_mm(out, flat, cx_q("stem.out", 0), frames, 1);
    cx_reset(mark);
}

// The three mHC projections are physically stacked across encoder layers.
static void wh_phi(float *y, const float *x, const NeedleCq *all, int layer, int rows) {
    NeedleCq w = *all;
    w.out /= WH_LAYERS;
    int first = layer * w.out;
    w.packed += first * w.packed_row_bytes;
    w.norms += first * w.norms_per_row;
    if (w.deq) w.deq += first * w.in;
    cx_mm(y, x, &w, rows, 0); // wh_mix has already applied the shared row A8.
}

// Compute all mix coefficients from the same pre-block stream. Save only
// post and res while the block runs, not the large normalised lane tensor.
static void wh_mix(float *u, float *post, float *res, const float *stream, int layer, int rows) {
    enum { L = WH_LANES, D = WH_D };
    size_t mark = cx_mark();
    float *nx = cx_alloc(rows * L * D), *pre = cx_alloc(rows * L);
    for (int t = 0; t < rows; t++) {
        needle_rms_unit(nx + t * L * D, stream + t * L * D, L * D);
        cx_a8(nx + t * L * D, L * D);
    }
    wh_phi(pre, nx, cx_q("encoder.mhc_phi_pre", 0), layer, rows);
    wh_phi(post, nx, cx_q("encoder.mhc_phi_post", 0), layer, rows);
    wh_phi(res, nx, cx_q("encoder.mhc_phi_res", 0), layer, rows);
    float ap = cx_f("encoder.mhc_a_pre", 0)[layer], ao = cx_f("encoder.mhc_a_post", 0)[layer];
    float ar = cx_f("encoder.mhc_a_res", 0)[layer];
    const float *bp = cx_f("encoder.mhc_b_pre", 0) + layer * L;
    const float *bo = cx_f("encoder.mhc_b_post", 0) + layer * L;
    const float *br = cx_f("encoder.mhc_b_res", 0) + layer * L * L;
    for (int t = 0; t < rows; t++, stream += L * D, u += D) {
        memset(u, 0, D * sizeof(float));
        for (int j = 0; j < L; j++) {
            int hot = j == layer % L, idx = t * L + j;
            float p = needle_sigmoid(ap * pre[idx] + bp[j] + (hot ? 4.0f : -4.0f));
            post[idx] = 2.0f * needle_sigmoid(ao * post[idx] + bo[j] + (hot ? 0.0f : -4.0f));
            for (int d = 0; d < D; d++) u[d] += p * stream[j * D + d];
        }
        float logits[L * L];
        for (int j = 0; j < L * L; j++) logits[j] = ar * res[t * L * L + j] + br[j];
        needle_sinkhorn(res + t * L * L, logits, L, 20);
    }
    cx_reset(mark);
}

static void wh_hada(Needle *m, float *x, int layer, int first, int rows) {
    const float *norm = cx_f(first ? "encoder%02d.pre_hada_norm_0" : "encoder%02d.pre_hada_norm", layer);
    // Bind the two half-step MLPs to Needle's existing read-only Monarch path.
    NeedleLayer wl = {0};
#define WH_HADA(key) wl.key = (float *)cx_f(first ? "encoder%02d.hadamard_mlp_0." #key : \
                                                     "encoder%02d.hadamard_mlp." #key, layer)
    WH_HADA(d1); WH_HADA(d2); WH_HADA(b2); WH_HADA(d3); WH_HADA(d4);
    WH_HADA(w1a); WH_HADA(w1b); WH_HADA(w2a); WH_HADA(w2b); WH_HADA(w3a); WH_HADA(w3b);
    WH_HADA(cond_v); WH_HADA(cond_u);
#undef WH_HADA
    for (int t = 0; t < rows; t++, x += WH_D) {
        needle_zcrmsnorm_row(m->state.xn, x, norm, WH_D);
        needle_hadamard_mlp(m, &wl, m->state.xn, m->state.r1);
        for (int d = 0; d < WH_D; d++) x[d] += 0.5f * m->state.r1[d];
    }
}

static void wh_norm(float *out, const float *x, const float *scale, int rows) {
    for (int t = 0; t < rows; t++)
        needle_zcrmsnorm_row(out + t * WH_D, x + t * WH_D, scale, WH_D);
}

// Bidirectional GQA: unlike decoder attention there are no taps, masking,
// window, or cached positions. Both the A8 projections and the per-head Q8,
// K8 and V8 round trips are part of the inference contract.
static void wh_attention(float *x, const NeedleState *rope, int layer, int rows) {
    enum { D = WH_D, H = WH_HEADS, K = WH_KV, QK = WH_QK, V = WH_V };
    size_t mark = cx_mark();
    float *y = cx_alloc(rows * D), *gate = cx_alloc(rows * D);
    float *q = cx_alloc(rows * H * QK), *k = cx_alloc(rows * K * QK), *v = cx_alloc(rows * K * V);
    wh_norm(y, x, cx_f("encoder%02d.ZCRMSNorm_0", layer), rows);
    // Q, K, V and the gate share the same row-quantised input.
    for (int t = 0; t < rows; t++) cx_a8(y + t * D, D);
    cx_mm(q, y, cx_q("encoder%02d.q_proj", layer), rows, 0);
    cx_mm(k, y, cx_q("encoder%02d.k_proj", layer), rows, 0);
    cx_mm(v, y, cx_q("encoder%02d.v_proj", layer), rows, 0);
    cx_mm(gate, y, cx_q("encoder%02d.gate_proj", layer), rows, 0);
    const float *q_norm = cx_f("encoder%02d.q_norm", layer), *k_norm = cx_f("encoder%02d.k_norm", layer);
    // Reserve readable bytes even after the very last packed key. Earlier
    // keys can overlap the next one: the extra lanes of Q are exactly zero.
    int8_t *qi = (int8_t *)(void *)cx_alloc((QK + NEEDLE_QK_PAD) / sizeof(float));
    int8_t *ki = (int8_t *)(void *)cx_alloc((rows * K * QK + NEEDLE_QK_PAD) / sizeof(float));
#if NEEDLE_QK_PAD
    memset(qi + QK, 0, NEEDLE_QK_PAD);
    memset(ki + rows*K*QK, 0, NEEDLE_QK_PAD);
#endif
    float *ks = cx_alloc(rows * K), *scores = cx_alloc(rows), *sum = cx_alloc(V);
    Tensor2D_F32 sc = {{1, (size_t)rows}, scores};
    for (int i = 0; i < rows * K; i++) {
        float *key = k + i * QK;
        needle_zcrmsnorm_row(key, key, k_norm, QK);
        needle_rope(key, rope, QK / 2, i / K);
        ks[i] = needle_quant_i8(ki + i * QK, key, QK);
        cx_a8(v + i * V, V);
    }
#if CACTUS_QK_BATCH
    int32_t dots[CX_ROWS];
    const float denom = sqrtf((float)QK);
#endif
    for (int i = 0; i < rows * H; i++) {
        int head = (i % H) / (H / K);
        float *query = q + i * QK;
        needle_zcrmsnorm_row(query, query, q_norm, QK);
        needle_rope(query, rope, QK / 2, i / H);
        float qs = needle_quant_i8(qi, query, QK);
#if CACTUS_QK_BATCH
        MiCo_Q8_MatVecStrided(dots, qi, ki + head*QK, rows, QK + NEEDLE_QK_PAD, K*QK);
        for (int t = 0; t < rows; ++t)
            scores[t] = dots[t] * (qs * ks[t*K+head]) / denom;
#else
        for (int t = 0; t < rows; t++) {
            int j = t * K + head;
            scores[t] = needle_dot_i8(qi, ki + j * QK, QK) * (qs * ks[j]) / sqrtf((float)QK);
        }
#endif
        MiCo_softmax2d_f32(&sc, &sc, -1);
        memset(sum, 0, V * sizeof(float));
        for (int t = 0; t < rows; t++) {
            const float *value = v + (t * K + head) * V;
            for (int d = 0; d < V; d++) sum[d] += scores[t] * value[d];
        }
        for (int d = 0; d < V; d++) gate[i * V + d] = needle_sigmoid(gate[i * V + d]) * sum[d];
    }
    cx_mm(y, gate, cx_q("encoder%02d.out_proj", layer), rows, 1);
    wh_norm(y, y, cx_f("encoder%02d.post_attn_norm", layer), rows);
    float g = needle_sigmoid(cx_f("encoder%02d.attn_gate", layer)[0]);
    for (int i = 0; i < rows * D; i++) x[i] += g * y[i];
    cx_reset(mark);
}

static void wh_conv(float *x, int layer, int rows) {
    size_t mark = cx_mark();
    float *h = cx_alloc(rows * WH_D), *g = cx_alloc(rows * 2 * WH_D);
    wh_norm(h, x, cx_f("encoder%02d.conv_norm", layer), rows);
    cx_mm(g, h, cx_q("encoder%02d.pw1", layer), rows, 1);
    for (int t = 0; t < rows; t++) {
        float *a = g + t * 2 * WH_D;
        for (int j = 0; j < WH_D; j++) a[j] *= needle_sigmoid(a[WH_D + j]);
    }
    // Symmetrically padded depthwise temporal convolution. Archive is [K,D].
    const float *dw = cx_f("encoder%02d.dw", layer);
    memset(h, 0, rows * WH_D * sizeof(float));
    for (int t = 0; t < rows; t++) {
        for (int k = 0; k < WH_KERNEL; k++) {
            int src = t + k - WH_KERNEL / 2;
            if (src < 0 || src >= rows) continue;
            for (int j = 0; j < WH_D; j++) h[t * WH_D + j] += dw[k * WH_D + j] * g[2 * src * WH_D + j];
        }
    }
    wh_norm(h, h, cx_f("encoder%02d.conv_out_norm", layer), rows);
    wh_silu(h, rows * WH_D);
    cx_mm(g, h, cx_q("encoder%02d.pw2", layer), rows, 1);
    for (int i = 0; i < rows * WH_D; i++) x[i] += g[i];
    cx_reset(mark);
}

// 16 kHz mono PCM16 -> caller-owned [ceil(max(2,samples/160)/8),512].
// Returns the frame count before decoder PE/memory quantisation, or -1.
static int whistle_encode(Needle *m, const int16_t *pcm, int samples, float *out) {
    if (!m || !out || samples < 0 || samples > 480000 || (!pcm && samples)) return -1;
    enum { L = WH_LANES, D = WH_D, HALF = WH_QK / 2 };
    int n = samples / WH_HOP;
    if (n < 2) n = 2;
    int rows = (n + 7) / 8;
    size_t mark = cx_mark();
    wh_stem(out, pcm, samples, n, rows);
    // Encoder clips can be 375 rows, longer than the 320-token decoder.
    NeedleState rope = {.rope_cos = cx_alloc(rows * HALF), .rope_sin = cx_alloc(rows * HALF)};
    for (int j = 0; j < HALF; j++) {
        float freq = 1.0f / powf(m->header.rope_theta, (float)j / HALF);
        for (int t = 0; t < rows; t++) {
            rope.rope_cos[t * HALF + j] = cosf(t * freq);
            rope.rope_sin[t * HALF + j] = sinf(t * freq);
        }
    }
    float *stream = cx_alloc(rows * L * D), *x = cx_alloc(rows * D);
    float *post = cx_alloc(rows * L), *res = cx_alloc(rows * L * L);
    for (int i = 0; i < rows * L; i++) memcpy(stream + i * D, out + (i / L) * D, D * sizeof(float));
    for (int l = 0; l < WH_LAYERS; l++) {
        // Keep u in out so that the lane update receives block(u) - u.
        wh_mix(out, post, res, stream, l, rows);
        memcpy(x, out, rows * D * sizeof(float));
        wh_hada(m, x, l, 1, rows);
        wh_attention(x, &rope, l, rows);
        wh_conv(x, l, rows);
        wh_hada(m, x, l, 0, rows);
        for (int t = 0; t < rows; t++) {
            float *lane = stream + t * L * D;
            for (int j = 0; j < L; j++) {
                for (int d = 0; d < D; d++) {
                    float acc = 0.0f;
                    for (int i = 0; i < L; i++) acc += res[(t * L + j) * L + i] * lane[i * D + d];
                    m->state.mhc_new[j * D + d] = acc + post[t * L + j] * (x[t * D + d] - out[t * D + d]);
                }
            }
            memcpy(lane, m->state.mhc_new, L * D * sizeof(float));
        }
    }
    for (int t = 0; t < rows; t++) {
        for (int d = 0; d < D; d++) {
            float mean = 0.0f;
            for (int i = 0; i < L; i++) mean += stream[(t * L + i) * D + d];
            out[t * D + d] = mean / L;
        }
    }
    wh_norm(out, out, cx_f("encoder.final_norm", 0), rows);
    cx_reset(mark);
    return rows;
}

#endif // CACTUS_WHISTLE_H
