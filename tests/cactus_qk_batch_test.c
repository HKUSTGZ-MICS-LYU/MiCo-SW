// Host-only mask / ring regression for the opt-in batched KV8 scorer. No
// archive required: exercise windows that extend beyond the public context.
// Also build with EXTRA_CFLAGS='-DVLEN=512 -fsanitize=address,undefined'
// to exercise widened reads and an intentionally short final KV slot.
#define NEEDLE_CACT_BLOB_DEFINED 1
#define NEEDLE_NO_MAIN 1
#define NEEDLE_NO_TOKENIZER 1
#define NEEDLE_CTX 7
#define CACTUS_QK_BATCH 1
#include "../needle.c"

enum { K = 48, V = 64, H = 4, KV = 2, LAYERS = 2, STRIDE = KV * (K + V), PAD = 7 };
static _Alignas(64) int8_t q[H*K + 1], cache[LAYERS*NEEDLE_CTX*STRIDE + 1];
static float qs[H], ks[LAYERS*NEEDLE_CTX*KV];
static int tokens[NEEDLE_CTX];
static Needle model;

static int check(int layer, int head, int lo, int n) {
    const NeedleState *s = &model.state;
    const int kvh = head / (H/KV);
    const float inv = 1.0f / sqrtf((float)K);
    float scores[NEEDLE_CTX+1];
    for (int i = 0; i <= NEEDLE_CTX; ++i) scores[i] = 1234567.0f;
    int count = needle_self_scores(&model, layer, head, kvh, lo, n, inv, scores);
    for (int i = 0; i < n; ++i) {
        int slot = (lo+i) % NEEDLE_CTX;
        float expected = -1e30f;
        if (tokens[slot] != PAD) {
            int row = layer*NEEDLE_CTX + slot;
            int32_t sum = 0;
            for (int j = 0; j < K; ++j)
                sum += s->q_i8[head*K+j] * s->kv[row*STRIDE+kvh*K+j];
            expected = (float)sum * (qs[head] * ks[row*KV+kvh]) * inv;
            --count;
        }
        if (scores[i] != expected) return 1;
    }
    return count != 0 || scores[n] != 1234567.0f;
}

// End Q exactly at the last query. End the KV array exactly after the last
// slot, once with the 16 readable V bytes required for a widened dot and
// once with only 8. The second case must stay at 48 bytes even at VLEN=512.
static int check_last_slot(void) {
    static _Alignas(64) int8_t query[H*K], exact[NEEDLE_CTX*(KV*K+16)], short_v[NEEDLE_CTX*(KV*K+8)];
    memset(query, -3, sizeof(query));
    memset(exact, 2, sizeof(exact));
    memset(short_v, 2, sizeof(short_v));
    model.state.q_i8 = query;
    tokens[NEEDLE_CTX-1] = 0;
    qs[H-1] = ks[NEEDLE_CTX*KV-1] = 1.0f;
    for (int tail = 8; tail <= 16; tail += 8) {
        model.header.v_head_dim = tail / KV;
        model.state.kv = tail == 16 ? exact : short_v;
        float score = 0;
        int count = needle_self_scores(&model, 0, H-1, KV-1, NEEDLE_CTX-1, 1, 1.0f, &score);
        if (count != 1 || score != -6*K) return 1;
    }
    return 0;
}

int main(void) {
    model.header.qk_head_dim = K;
    model.header.v_head_dim = V;
    model.header.num_kv_heads = KV;
    model.tokenizer.pad_id = PAD;
    model.state.q_scale = qs;
    model.state.kv_k_scale = ks;
    model.state.tokens = tokens;
    for (int i = 0; i < H; ++i) qs[i] = (i+1) * 0.01f;
    for (int i = 0; i < LAYERS*NEEDLE_CTX*KV; ++i) ks[i] = (i+1) * 0.003f;
    for (size_t i = 0; i < sizeof(q); ++i) q[i] = (int)(i*37 % 256) - 128;
    for (size_t i = 0; i < sizeof(cache); ++i) cache[i] = 127 - (int)(i*19 % 256);
    int tested = 0;
    for (int offset = 0; offset <= 1; ++offset) {
        model.state.q_i8 = q + offset;
        model.state.kv = cache + offset;
        for (int mask = 0; mask < (1 << NEEDLE_CTX); ++mask) {
            for (int i = 0; i < NEEDLE_CTX; ++i) tokens[i] = (mask >> i) & 1 ? PAD : 0;
            for (int layer = 0; layer < LAYERS; ++layer)
                for (int head = 0; head < H; ++head)
                    for (int lo = 0; lo < NEEDLE_CTX; ++lo)
                        for (int n = 1; n <= NEEDLE_CTX; ++n) {
                            if (check(layer, head, lo, n)) {
                                printf("FAIL offset=%d mask=%d layer=%d head=%d lo=%d n=%d\n",
                                       offset, mask, layer, head, lo, n);
                                return 1;
                            }
                            ++tested;
                        }
        }
    }
    if (check_last_slot()) return 2;
    printf("BATCH_QK_PASS windows=%d\n", tested);
    return 0;
}
