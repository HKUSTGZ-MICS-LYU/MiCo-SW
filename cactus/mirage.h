// Private Mirage vision backbone. The caller binds the released 512px archive,
// expands FP16 weights, and provides the cx_* scratch arena and CQ projections.
#ifndef CACTUS_MIRAGE_H
#define CACTUS_MIRAGE_H

#include <string.h>

enum {
    mir_dim = 512, mir_grid = 16, mir_cells = mir_grid * mir_grid, mir_regs = 4,
    mir_heads = 4, mir_qk = 32, mir_v = 64, mir_taps = 65
};

// Shared with grounding. Non-aliasing HWC buffers, [9,C] depthwise weights,
// padding 1 and stride 1 or 2. Unlike the library's NCHW path, the packed
// archive has all channels of a given spatial tap contiguous.
static void mir_dw(float *restrict y, const float *x, const float *weight,
                   int size, int channels, int stride) {
    for (int r = 0; r < size; r += stride) {
        for (int c = 0; c < size; c += stride, y += channels) {
            for (int d = 0; d < channels; ++d) y[d] = 0.0f;
            for (int i = 0; i < 3; ++i) {
                int row = r + i - 1;
                if (row < 0 || row >= size) continue;
                for (int j = 0; j < 3; ++j) {
                    int col = c + j - 1;
                    if (col < 0 || col >= size) continue;
                    const float *src = x + (row * size + col) * channels;
                    const float *w = weight + (3 * i + j) * channels;
                    for (int d = 0; d < channels; ++d) y[d] += w[d] * src[d];
                }
            }
        }
    }
}

// One row, non-aliasing, plain (not CQ) weights [in,out], no bias.
static void mir_pw(float *restrict y, const float *x, const float *weight, int in, int out) {
    for (int j = 0; j < out; ++j) y[j] = 0.0f;
    for (int i = 0; i < in; ++i) {
        const float *w = weight + i * out;
        for (int j = 0; j < out; ++j) y[j] += x[i] * w[j];
    }
}

static void mir_stem_norm(float *row, const float *scale, int channels) {
    needle_zcrmsnorm_row(row, row, scale, channels);
    for (int d = 0; d < channels; ++d) row[d] = needle_silu(row[d]);
}

static void mir_stem(const uint8_t *rgb, int height, int width, float *x, float *s8, float *s16) {
    size_t mark = cx_mark();
    float *s2 = cx_alloc(256 * 256 * 32);
    float *s4 = cx_alloc(128 * 128 * 64);
    float *dw = cx_alloc(128 * 128 * 32);
    float *stages[] = {s2, s4, s8, s16, x};
    const float *w0 = cx_f("stem/w0", 0);
    const float *norm0 = cx_f("stem/norm_0/scale", 0);
    memset(s2, 0, 256 * 256 * 32 * sizeof(float));
    for (int r = 0; 2 * r < height; ++r) {
        for (int c = 0; 2 * c < width; ++c) {
            // RGB letterbox bytes are real image samples; only taps outside
            // the canvas are zero after normalisation. The layout is HWIO.
            float patch[27];
            for (int tap = 0; tap < 9; ++tap) {
                int row = 2 * r + tap / 3 - 1, col = 2 * c + tap % 3 - 1;
                for (int d = 0; d < 3; ++d) {
                    patch[3 * tap + d] = (row < 0 || col < 0) ? 0.0f :
                        rgb[(row * 512 + col) * 3 + d] / 127.5f - 1.0f;
                }
            }
            float *dst = s2 + (r * 256 + c) * 32;
            mir_pw(dst, patch, w0, 27, 32);
            mir_stem_norm(dst, norm0, 32);
        }
    }
    for (int i = 1; i <= 4; ++i) {
        int size = 256 >> i, channels = 32 << i, stride = 2 << i;
        const float *pw = cx_f("stem/pw_%d/kernel", i);
        const float *norm = cx_f("stem/norm_%d/scale", i);
        mir_dw(dw, stages[i-1], cx_f("stem/dw_%d", i), size * 2, channels / 2, 2);
        for (int r = 0; r < size; ++r) {
            for (int c = 0; c < size; ++c) {
                int pos = r * size + c;
                float *dst = stages[i] + pos * channels;
                if (r * stride >= height || c * stride >= width) {
                    memset(dst, 0, channels * sizeof(float));
                    continue;
                }
                mir_pw(dst, dw + pos * (channels / 2), pw, channels / 2, channels);
                mir_stem_norm(dst, norm, channels);
            }
        }
    }
    cx_reset(mark);
}

// Compact valid-cell index -> full 16x16 grid position, in row-major order.
static int mir_cell(int t, int cols) {
    return (t / cols) * mir_grid + t % cols;
}

// Not needle_fwht: Mirage interleaves sum/difference and alternates the sign
// of the second input. The nine passes consume src and leave the result in dst.
static void mir_fwht(float *dst, float *src) {
    for (int k = 1; k < mir_dim; k *= 2) {
        for (int base = 0; base < mir_dim; base += 2 * k) {
            for (int j = 0; j < k; ++j) {
                float a = src[base + j], b = src[base + j + k];
                if (j & 1) b = -b;
                dst[base + 2 * j] = a + b;
                dst[base + 2 * j + 1] = a - b;
            }
        }
        float *tmp = src;
        src = dst;
        dst = tmp;
    }
    for (int d = 0; d < mir_dim; ++d) src[d] *= 1.0f / sqrtf((float)mir_dim);
}

// Input is spatial in the body, compact (with registers) in the top blocks.
// Output always has just the active rows. Zero halos implement the centred,
// non-wrapping 65-tap neighbourhood of each output channel.
static void mir_hconv(float *y, const float *x, int rows, int cols, int layer, int top) {
    const float *norm = cx_f(top ? "top_%d/hconv_norm/scale" : "body_%d/hconv_norm/scale", layer);
    const float *gate = cx_f(top ? "top_%d/hconv/gate_conv" : "body_%d/hconv/gate_conv", layer);
    const float *bias = cx_f(top ? "top_%d/hconv/gate_bias" : "body_%d/hconv/gate_bias", layer);
    const float *value = cx_f(top ? "top_%d/hconv/value_conv" : "body_%d/hconv/value_conv", layer);
    const float *out = cx_f(top ? "top_%d/hconv/out_conv" : "body_%d/hconv/out_conv", layer);
    size_t mark = cx_mark();
    const int padded = mir_dim + mir_taps - 1;
    float *up = cx_alloc(padded), *zp = cx_alloc(padded);
    float *u = up + mir_taps / 2, *z = zp + mir_taps / 2;
    memset(up, 0, padded * sizeof(float));
    memset(zp, 0, padded * sizeof(float));
    for (int t = 0; t < rows; ++t) {
        int pos = top ? t : mir_cell(t, cols);
        needle_zcrmsnorm_row(z, x + pos * mir_dim, norm, mir_dim);
        mir_fwht(u, z);
        for (int d = 0; d < mir_dim; ++d) {
            float g = 0.0f, v = 0.0f;
            for (int j = 0; j < mir_taps; ++j) {
                g += up[d + j] * gate[d * mir_taps + j];
                v += up[d + j] * value[d * mir_taps + j];
            }
            g += bias[d];
            // GELU(approximate='tanh'), using (1 + tanh(a))/2 = sigmoid(2a).
            z[d] = g * needle_sigmoid(1.5957691216f * (g + 0.044715f * g * g * g)) * v;
        }
        for (int d = 0; d < mir_dim; ++d) {
            float sum = 0.0f;
            for (int j = 0; j < mir_taps; ++j) sum += zp[d + j] * out[d * mir_taps + j];
            u[d] = sum;
        }
        mir_fwht(y + t * mir_dim, u);
    }
    cx_reset(mark);
}

static void mir_body(float *x, int cells, int cols, int layer) {
    size_t mark = cx_mark();
    float *z = cx_alloc(mir_cells * mir_dim), *v = cx_alloc(mir_cells * mir_dim);
    float *g = cx_alloc(mir_cells * mir_dim);
    const float *norm = cx_f("body_%d/mix_norm/scale", layer);
    const float *bv = cx_f("body_%d/mix/b_value", layer);
    const float *bg = cx_f("body_%d/mix/b_gate", layer);
    for (int p = 0; p < mir_cells * mir_dim; p += mir_dim)
        needle_zcrmsnorm_row(z + p, x + p, norm, mir_dim);
    // The biased intermediate must cover even the masked positions: the
    // following depthwise convolution reads them at the letterbox boundary.
    mir_dw(v, z, cx_f("body_%d/mix/dw_value", layer), mir_grid, mir_dim, 1);
    mir_dw(g, z, cx_f("body_%d/mix/dw_gate", layer), mir_grid, mir_dim, 1);
    for (int p = 0; p < mir_cells * mir_dim; p += mir_dim)
        for (int d = 0; d < mir_dim; ++d)
            v[p+d] = (v[p+d] + bv[d]) * needle_silu(g[p+d] + bg[d]);
    mir_dw(z, v, cx_f("body_%d/mix/dw_down", layer), mir_grid, mir_dim, 1);
    for (int t = 0; t < cells; ++t) {
        int p = mir_cell(t, cols) * mir_dim;
        for (int d = 0; d < mir_dim; ++d) x[p+d] += z[p+d];
    }

    mir_hconv(v, x, cells, cols, layer, 0);
    const float *gamma = cx_f("body_%d/grn/gamma", layer);
    const float *beta = cx_f("body_%d/grn/beta", layer);
    float *spread = cx_alloc(mir_dim);
    memset(spread, 0, mir_dim * sizeof(float));
    for (int t = 0; t < cells; ++t) {
        const float *h = v + t * mir_dim;
        for (int d = 0; d < mir_dim; ++d) spread[d] += h[d] * h[d];
    }
    float sum = 0.0f;
    for (int d = 0; d < mir_dim; ++d) {
        spread[d] = sqrtf(spread[d] + 1e-6f);
        sum += spread[d];
    }
    for (int d = 0; d < mir_dim; ++d) spread[d] /= sum / mir_dim + 1e-6f;
    for (int t = 0; t < cells; ++t) {
        const float *h = v + t * mir_dim;
        float *dst = x + mir_cell(t, cols) * mir_dim;
        for (int d = 0; d < mir_dim; ++d)
            dst[d] += h[d] + gamma[d] * (h[d] * spread[d]) + beta[d];
    }
    cx_reset(mark);
}

// Half-split RoPE, first 8 pairs use the row, last 8 the column. Registers
// have coordinates (0,0) but still receive the per-head Q/K normalisation.
static void mir_rope(float *q, float *k, int cells, int cols, int layer,
                     const float *cosine, const float *sine) {
    const float *qn = cx_f("top_%d/self_attn/q_norm/scale", layer);
    const float *kn = cx_f("top_%d/self_attn/k_norm/scale", layer);
    const int half = mir_qk / 2, axis = mir_qk / 4;
    for (int t = 0; t < cells + mir_regs; ++t) {
        int row = t < cells ? t / cols : 0, col = t < cells ? t % cols : 0;
        for (int h = 0; h <= mir_heads; ++h) {
            float *p = h == mir_heads ? k + t * mir_qk : q + (t * mir_heads + h) * mir_qk;
            needle_zcrmsnorm_row(p, p, h == mir_heads ? kn : qn, mir_qk);
            for (int j = 0; j < half; ++j) {
                int index = (j < axis ? row : col) * axis + (j % axis);
                float a = p[j], b = p[j + half];
                p[j] = a * cosine[index] - b * sine[index];
                p[j + half] = b * cosine[index] + a * sine[index];
            }
        }
    }
}

static void mir_top(float *x, int cells, int cols, int layer, const float *cosine, const float *sine) {
    size_t mark = cx_mark();
    int n = cells + mir_regs;
    float *z = cx_alloc(n * mir_dim);
    float *q = cx_alloc(n * mir_heads * mir_qk), *k = cx_alloc(n * mir_qk);
    float *v = cx_alloc(n * mir_v), *gate = cx_alloc(n * mir_heads * mir_v);
    float *scores = cx_alloc(n), *head = cx_alloc(mir_v);
    const float *norm = cx_f("top_%d/attn_norm/scale", layer);
    for (int t = 0; t < n; ++t)
        needle_zcrmsnorm_row(z + t * mir_dim, x + t * mir_dim, norm, mir_dim);
    // Vision uses the archive's CQ weights but no fake activation or KV quantisation.
    cx_mm(q, z, cx_q("top_%d/self_attn/q_proj/kernel", layer), n, 0);
    cx_mm(k, z, cx_q("top_%d/self_attn/k_proj/kernel", layer), n, 0);
    cx_mm(v, z, cx_q("top_%d/self_attn/v_proj/kernel", layer), n, 0);
    cx_mm(gate, z, cx_q("top_%d/self_attn/gate_proj/kernel", layer), n, 0);
    mir_rope(q, k, cells, cols, layer, cosine, sine);
    // All queries see the same complete, single-head compact K/V stream.
    const float scale = 1.0f / sqrtf((float)mir_qk);
    for (int h = 0; h < n * mir_heads; ++h) {
        const float *query = q + h * mir_qk;
        for (int t = 0; t < n; ++t) {
            float dot = 0.0f;
            for (int d = 0; d < mir_qk; ++d) dot += query[d] * k[t * mir_qk + d];
            scores[t] = dot * scale;
        }
        softmax(scores, n);
        memset(head, 0, mir_v * sizeof(float));
        for (int t = 0; t < n; ++t)
            for (int d = 0; d < mir_v; ++d) head[d] += scores[t] * v[t * mir_v + d];
        for (int d = 0; d < mir_v; ++d)
            gate[h * mir_v + d] = head[d] * needle_sigmoid(gate[h * mir_v + d]);
    }
    cx_mm(z, gate, cx_q("top_%d/self_attn/out_proj/kernel", layer), n, 0);
    const float *post = cx_f("top_%d/post_attn_norm/scale", layer);
    float gain = needle_sigmoid(*cx_f("top_%d/attn_gate", layer));
    for (int p = 0; p < n * mir_dim; p += mir_dim) {
        needle_zcrmsnorm_row(z + p, z + p, post, mir_dim);
        for (int d = 0; d < mir_dim; ++d) x[p+d] += gain * z[p+d];
    }
    mir_hconv(z, x, n, cols, layer, 1);
    for (int i = 0; i < n * mir_dim; ++i) x[i] += z[i];
    cx_reset(mark);
}

// Input: letterboxed uint8 RGB[512,512,3], valid top-left height x width.
// Distinct caller-owned float outputs: enc[256,512], s8[64,64,128],
// s16[32,32,256]. All grids retain their full pitch and zero padding.
static int mirage_encode(const uint8_t *rgb, int height, int width, float *enc, float *s8, float *s16) {
    if (!rgb || !enc || !s8 || !s16 || height < 1 || height > 512 || width < 1 || width > 512)
        return -1;
    size_t mark = cx_mark();
    int cols = (width + 31) / 32, cells = ((height + 31) / 32) * cols;
    float *x = cx_alloc((mir_cells + mir_regs) * mir_dim);
    mir_stem(rgb, height, width, x, s8, s16);
    for (int i = 0; i < 16; ++i) mir_body(x, cells, cols, i);

    // Spatial mixing is finished. Compact in ascending order (src >= dst)
    // so padding never becomes an attention key, then append four registers.
    for (int t = 0; t < cells; ++t) {
        int src = mir_cell(t, cols);
        if (src != t) memcpy(x + t * mir_dim, x + src * mir_dim, mir_dim * sizeof(float));
    }
    memcpy(x + cells * mir_dim, cx_f("registers", 0), mir_regs * mir_dim * sizeof(float));
    const int axis = mir_qk / 4;
    float *cosine = cx_alloc(mir_grid * axis), *sine = cx_alloc(mir_grid * axis);
    for (int j = 0; j < axis; ++j) {
        float freq = 1.0f / powf(10000.0f, (float)j / axis);
        for (int p = 0; p < mir_grid; ++p) {
            cosine[p * axis + j] = cosf(p * freq);
            sine[p * axis + j] = sinf(p * freq);
        }
    }
    // Accumulate level memory directly into the uncompressed output. Each
    // level observes its block's input, not the residual after the block.
    memset(enc, 0, mir_cells * mir_dim * sizeof(float));
    const float *gates = cx_f("level_gates", 0);
    float *row = cx_alloc(mir_dim);
    for (int i = 0; i < 12; ++i) {
        const float *norm = cx_f("level_norm_%d/scale", i);
        for (int t = 0; t < cells; ++t) {
            float *dst = enc + mir_cell(t, cols) * mir_dim;
            needle_zcrmsnorm_row(row, x + t * mir_dim, norm, mir_dim);
            for (int d = 0; d < mir_dim; ++d) dst[d] += row[d] * gates[i * mir_dim + d];
        }
        mir_top(x, cells, cols, i, cosine, sine);
    }
    const float *norm = cx_f("enc_norm/scale", 0);
    for (int t = 0; t < cells; ++t) {
        float *dst = enc + mir_cell(t, cols) * mir_dim;
        needle_zcrmsnorm_row(row, x + t * mir_dim, norm, mir_dim);
        for (int d = 0; d < mir_dim; ++d) dst[d] += row[d];
    }
    cx_reset(mark);
    return 0;
}

#endif // CACTUS_MIRAGE_H
