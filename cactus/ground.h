#ifndef CACTUS_GROUND_H
#define CACTUS_GROUND_H

// MirageGrounding, single 512px canvas. Inputs and intermediates stay HWC
// (including padding) until the valid image cells are compacted for decoding.
// mir_dw and mir_pw use the same [tap, channel] and [in, out] layouts here
// as in the stem. No activation quantisation in this part of the model.
typedef struct {
    int size, rows, cols;   // square pitch and top-left valid rectangle
} mg_grid;

static mg_grid mg_shape(int height, int width, int stride) {
    return (mg_grid){512 / stride, (height + stride - 1) / stride,
                     (width + stride - 1) / stride};
}

// The low-resolution skip is nearest-neighbour upsampled by exactly two.
static void mg_fuse(float *dst, mg_grid grid, const float *stage, int channels,
                    const float *kernel, const float *skip) {
    if (grid.rows < grid.size || grid.cols < grid.size)
        memset(dst, 0, grid.size * grid.size * 128 * sizeof(float));
    for (int y = 0; y < grid.rows; ++y) {
        for (int x = 0; x < grid.cols; ++x) {
            int i = y * grid.size + x;
            float *row = dst + i * 128;
            mir_pw(row, stage + i * channels, kernel, channels, 128);
            if (skip) {
                const float *up = skip + ((y / 2) * (grid.size / 2) + x / 2) * 128;
                for (int c = 0; c < 128; ++c) row[c] += up[c];
            }
        }
    }
}

static void mg_norm_silu(float *dst, const float *src, const float *scale) {
    needle_zcrmsnorm_row(dst, src, scale, 128);
    for (int c = 0; c < 128; ++c) dst[c] = needle_silu(dst[c]);
}

static void mg_block(float *x, mg_grid grid, const float *norm,
                     const float *dw, const float *pw) {
    size_t mark = cx_mark();
    int len = grid.size * grid.size * 128;
    float *h = cx_alloc(len), *d = cx_alloc(len);
    if (grid.rows < grid.size || grid.cols < grid.size)
        memset(h, 0, len * sizeof(float));
    for (int r = 0; r < grid.rows; ++r) {
        for (int c = 0; c < grid.cols; ++c) {
            int off = (r * grid.size + c) * 128;
            mg_norm_silu(h + off, x + off, norm);
        }
    }
    mir_dw(d, h, dw, grid.size, 128, 1);
    // Skip invalid residuals: their (zero) values must not leak into the
    // next block, even though this convolution could have reached them.
    for (int r = 0; r < grid.rows; ++r) {
        for (int c = 0; c < grid.cols; ++c) {
            int off = (r * grid.size + c) * 128;
            mir_pw(h, d + off, pw, 128, 128);
            for (int j = 0; j < 128; ++j) x[off + j] += h[j];
        }
    }
    cx_reset(mark);
}

// Return the final SiLU features and [prob(2), size(4), offset(4)] per cell.
static void mg_dense(float *feat, float *head, const float *enc, const float *s8,
                     const float *s16, int height, int width) {
    mg_grid mid = mg_shape(height, width, 16), fine = mg_shape(height, width, 8);
    size_t mark = cx_mark();
    float *coarse = cx_alloc(16 * 16 * 128), *neck = cx_alloc(32 * 32 * 128);
    mg_fuse(coarse, mg_shape(height, width, 32), enc, 512, cx_f("dense/coarse/kernel", 0), NULL);
    mg_fuse(neck, mid, s16, 256, cx_f("dense/mid/kernel", 0), coarse);
    mg_block(neck, mid, cx_f("dense/neck_norm/scale", 0),
             cx_f("dense/neck_dw", 0), cx_f("dense/neck_pw/kernel", 0));
    mg_fuse(feat, fine, s8, 128, cx_f("dense/fine/kernel", 0), neck);
    cx_reset(mark);
    for (int i = 0; i < 3; ++i) {
        mg_block(feat, fine, cx_f("dense/block_norm_%d/scale", i),
                 cx_f("dense/dw_%d", i), cx_f("dense/pw_%d/kernel", i));
    }
    const float *norm = cx_f("dense/final_norm/scale", 0);
    const float *kernel = cx_f("dense/out/kernel", 0), *bias = cx_f("dense/bias", 0);
    memset(head, 0, 64 * 64 * 10 * sizeof(float));
    for (int r = 0; r < fine.rows; ++r) {
        for (int c = 0; c < fine.cols; ++c) {
            int i = r * 64 + c;
            float *f = feat + i * 128, *p = head + i * 10;
            mg_norm_silu(f, f, norm);
            mir_pw(p, f, kernel, 128, 10);
            for (int j = 0; j < 10; ++j) p[j] += bias[j];
            p[0] = needle_sigmoid(p[0]);
            p[1] = needle_sigmoid(p[1]);
        }
    }
}

static int mg_peak(const float *head, int i, int group) {
    int r = i / 64, c = i % 64;
    float score = head[10 * i + group];
    if (score < 0.3f) return 0;
    for (int y = r - 1; y <= r + 1; ++y) {
        if (y < 0 || y >= 64) continue;
        for (int x = c - 1; x <= c + 1; ++x) {
            if (x >= 0 && x < 64 && head[10 * (64 * y + x) + group] > score)
                return 0;
        }
    }
    return 1;
}

static float mg_read_order(const float box[5]) {
    float x = (box[0] + box[2]) * 0.5f, y = (box[1] + box[3]) * 0.5f;
    return (int)(y / 62.5f) * 10000.0f + x;
}

// Stable score top-k in row-major order, then stable reading order within
// that top-k. Coordinates here are still unrounded, on the padded canvas.
static int mg_proposals(float boxes[][5], const float *head, int group, int height, int width) {
    int rank[64], count = 0, limit = group ? 32 : 64;
    for (int i = 0; i < 64 * 64; ++i) {
        if (!mg_peak(head, i, group)) continue;
        float score = head[10 * i + group];
        int k = count;
        while (k > 0 && head[10 * rank[k - 1] + group] < score) {
            if (k < limit) rank[k] = rank[k - 1];
            --k;
        }
        if (k < limit) rank[k] = i;
        if (count < limit) ++count;
    }
    for (int j = 0; j < count; ++j) {
        int i = rank[j];
        const float *p = head + i * 10;
        float box[5];
        for (int a = 0; a < 2; ++a) {
            int lane = 2 * group + a;
            float centre = (a ? i / 64 : i % 64) + p[6 + lane];
            float half = fabsf(p[2 + lane]) * 0.5f;
            float bound = (a ? height : width) * (1000.0f / 512);
            for (int end = 0; end < 2; ++end) {
                float v = (centre + (end ? half : -half)) * (1000.0f / 64);
                box[a + 2 * end] = v < 0 ? 0 : v > bound ? bound : v;
            }
        }
        box[4] = p[group];
        int k = j;
        float key = mg_read_order(box);
        while (k > 0 && mg_read_order(boxes[k - 1]) > key) {
            memcpy(boxes[k], boxes[k - 1], sizeof(box));
            --k;
        }
        memcpy(boxes[k], box, sizeof(box));
    }
    return count;
}

static int mg_centre(const float *box, int size) {
    int x = (int)((box[0] + box[2]) * (size * 0.5f));
    int y = (int)((box[1] + box[3]) * (size * 0.5f));
    return (y < size ? y : size - 1) * size + (x < size ? x : size - 1);
}

static void mg_box_pool(float *dst, const float *enc, mg_grid grid, const float *box) {
    uint8_t index[256];
    int n = 0, centre = mg_centre(box, 16);
    for (int i = 0; i < 256; ++i) {
        int x = i % 16, y = i / 16;
        float u = (x + 0.5f) / 16, v = (y + 0.5f) / 16;
        // Always include the centre, even on padding or for a tiny box.
        if (i == centre || (x < grid.cols && y < grid.rows &&
                            box[0] <= u && u <= box[2] && box[1] <= v && v <= box[3]))
            index[n++] = (uint8_t)i;
    }
    float scale = 1.0f / n;
    memset(dst, 0, 512 * sizeof(float));
    for (int i = 0; i < n; ++i) {
        const float *src = enc + index[i] * 512;
        for (int c = 0; c < 512; ++c) dst[c] += scale * src[c];
    }
}

// PE is indexed before compaction: [sin(row), cos(row), sin(col), cos(col)].
static int mg_cells(float *out, const float *enc, mg_grid grid) {
    size_t mark = cx_mark();
    float *axis = cx_alloc(16 * 256);
    float gate = needle_sigmoid(*cx_f("pe_gate", 0));
    for (int k = 0; k < 128; ++k) {
        float freq = expf(k * (-logf(10000.0f) / 127));
        for (int i = 0; i < 16; ++i) {
            axis[i * 256 + k] = gate * sinf(i * freq);
            axis[i * 256 + k + 128] = gate * cosf(i * freq);
        }
    }
    int n = 0;
    for (int y = 0; y < grid.rows; ++y) {
        for (int x = 0; x < grid.cols; ++x) {
            const float *cell = enc + (y * 16 + x) * 512;
            float *dst = out + n++ * 512;
            for (int c = 0; c < 256; ++c) {
                dst[c] = cell[c] + axis[y * 256 + c];
                dst[c + 256] = cell[c + 256] + axis[x * 256 + c];
            }
        }
    }
    cx_reset(mark);
    return n;
}

static void mg_slots(float *out, const float *feat, const float *enc, int height, int width,
                     float boxes[][5], int ndet, int nreg) {
    int n = ndet + nreg;
    if (!n) return;
    size_t mark = cx_mark();
    float *pooled = cx_alloc(n * 512), *proj = cx_alloc(n * 512);
    float *input = cx_alloc(192), *tag = cx_alloc(512);
    const float *kernel = cx_f("slot_proj/kernel", 0), *norm = cx_f("slot_norm/scale", 0);
    const NeedleCq *embedding = &model.weights.embedding;
    mg_grid grid = mg_shape(height, width, 32);
    for (int i = 0; i < n; ++i) {
        float box[4];
        for (int j = 0; j < 4; ++j) {
            // Slot geometry uses torch.round (ties to even) on the canvas.
            // Only the reported boxes are rescaled to source coordinates.
            float v = boxes[i][j];
            int k = (int)v;
            float frac = v - k;
            if (frac > 0.5f || (frac == 0.5f && (k & 1))) ++k;
            box[j] = k / 1000.0f;
            float src = v * 512 / (j & 1 ? height : width);
            boxes[i][j] = src > 1000.0f ? 1000.0f : src;
            for (int b = 0; b < 8; ++b) {
                float angle = box[j] * (3.14159265358979323846f * (1 << b));
                input[128 + 16 * j + b] = sinf(angle);
                input[136 + 16 * j + b] = cosf(angle);
            }
        }
        memcpy(input, feat + mg_centre(box, 64) * 128, 128 * sizeof(float));
        mir_pw(proj + i * 512, input, kernel, 192, 512);
        mg_box_pool(pooled + i * 512, enc, grid, box);
    }
    cx_mm(out, pooled, cx_q("slot_pool/kernel", 0), n, 0);
    for (int i = 0; i < n; ++i) {
        float *row = out + i * 512;
        for (int c = 0; c < 512; ++c) row[c] += proj[i * 512 + c];
        needle_zcrmsnorm_row(row, row, norm, 512);
        // Regions use a fixed embedding range even with fewer than 64 objects.
        int id = embedding->out - 96 + (i < ndet ? i : 64 + i - ndet);
        needle_cq_row_dequant(tag, embedding, id);
        for (int c = 0; c < 512; ++c) row[c] += tag[c] * sqrtf(512.0f);
    }
    cx_reset(mark);
}

// enc[256,512], s8[64,64,128], s16[32,32,256] and out[352,512] do not alias.
// Return memory length in rows, with live object slots followed by regions.
static int mirage_ground(const float *enc, const float *s8, const float *s16,
                         int height, int width, float *out, int *ndet, int *nreg,
                         float boxes[96][5]) {
    if (!enc || !s8 || !s16 || !out || !ndet || !nreg || !boxes ||
        height < 1 || height > 512 || width < 1 || width > 512) return -1;
    size_t mark = cx_mark();
    float *feat = cx_alloc(64 * 64 * 128), *head = cx_alloc(64 * 64 * 10);
    mg_dense(feat, head, enc, s8, s16, height, width);
    *ndet = mg_proposals(boxes, head, 0, height, width);
    *nreg = mg_proposals(boxes + *ndet, head, 1, height, width);
    int cells = mg_cells(out, enc, mg_shape(height, width, 32));
    mg_slots(out + cells * 512, feat, enc, height, width, boxes, *ndet, *nreg);
    cx_reset(mark);
    return cells + *ndet + *nreg;
}

#endif
