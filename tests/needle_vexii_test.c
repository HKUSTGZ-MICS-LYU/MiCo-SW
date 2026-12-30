// All decoder blocks, five cached steps and all logits, small enough for RTL.
// Use the same NumPy fixture as needle_forward_test, without the host tracer.
#define NEEDLE_NO_MAIN 1
#define NEEDLE_NO_TOKENIZER 1
#define NEEDLE_MICO_QK 1
#define NEEDLE_ARENA_KB 256
#define NEEDLE_CTX 16
#include "../needle.c"
#include NEEDLE_GOLDEN

int main(void) {
    static Needle m;
    if (needle_build(&m) || m.header.out_vocab != NEEDLE_G_OUT_VOCAB ||
        m.header.num_layers != NEEDLE_G_NUM_LAYERS || m.header.d_model != NEEDLE_G_D_MODEL)
        exit(1);
    for (int i = 0; i < NEEDLE_G_TOKENS_LEN; ++i) {
        const float *y = needle_forward(&m, NEEDLE_G_TOKENS[i], i);
        if (!y || needle_argmax(y, NEEDLE_G_OUT_VOCAB) != NEEDLE_G_KV8_ARGMAX_ALL[i]) exit(1);
        for (int j = 0; j < NEEDLE_G_OUT_VOCAB; ++j) {
            float want = NEEDLE_G_KV8_LOGITS[i * NEEDLE_G_OUT_VOCAB + j];
            float mag = fabsf(want);
            if (!isfinite(y[j]) || fabsf(y[j] - want) > 5e-5f * (mag > 1 ? mag : 1)) {
                printf("CX_TINY_FAIL step=%d logit=%d\n", i, j);
                exit(1);
            }
        }
    }
    printf("CX_TINY_PASS steps=%d logits=%d\n", NEEDLE_G_TOKENS_LEN,
           NEEDLE_G_TOKENS_LEN * NEEDLE_G_OUT_VOCAB);
    return 0;
}
