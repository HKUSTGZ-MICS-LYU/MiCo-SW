// Standalone, no .cact: check the ROW/DEQUANT fake-quant contract and QK
// adapter without conflating them with rotated per-group A8 or uniform Q2.
#define NEEDLE_CACT_BLOB_DEFINED 1
#define NEEDLE_NO_MAIN 1
#define NEEDLE_NO_TOKENIZER 1
#define NEEDLE_MICO_QK 1
#include "../needle.c"

static int check_rows(void) {
    const float x[] = {127, -126.5f, -3.5f, -2.5f, -1.5f, -0.5f,
                       0, 0.5f, 1.5f, 2.5f, 3.5f, 126.5f, 4.5f};
    const int8_t q[] = {127, -126, -4, -2, -2, 0, 0, 0, 2, 2, 4, 126, 4};
    enum { N = sizeof(q) / sizeof(*q) };
    int8_t got[N];
    if (needle_quant_i8(got, x, N) != 1.0f || memcmp(got, q, sizeof(q))) return 1;
    const uint8_t packed[32] = {0x39, 0x01};
    const uint16_t norm = 0x3c00;
    const float book[] = {0, 0.13f, -0.08f, 0.19f};
    float wr[N], x2[N];
    NeedleCq w = {.packed = packed, .norms = &norm, .codebook = book,
                  .deq = wr, .out = 1, .in = N, .in_pad = 128, .group = 128,
                  .bits = 2, .norms_per_row = 1, .packed_row_bytes = 32};
    needle_cq_row_dequant(wr, &w, 0);
    for (int t = 0; t < 3; ++t) {
        // The non-binary scale distinguishes sum((q*s)*w) from sum(q*w)*s.
        const float scale = t == 0 ? 1.0f : t == 1 ? 0.1f : 0.0f;
        float want = 0, y = 0;
        for (int i = 0; i < N; ++i) {
            x2[i] = q[i] * scale;
            want += x2[i] * wr[i];
        }
        needle_cq_matvec(&y, &w, t == 0 ? x : x2);
        if (y != want) return 2 + t;
    }
    return 0;
}

int main(void) {
    int rc = check_rows();
    _Alignas(4) int8_t x[52], y[52];
    for (int i = 0; i < 52; ++i) {
        x[i] = (i * 13 % 256) - 128;
        y[i] = 127 - (i * 7 % 256);
    }
    for (int skip = 0; skip < 2; ++skip) {
        for (int n = 47; n <= 49; ++n) {
            int32_t want = 0;
            for (int i = 0; i < n; ++i) want += x[i + skip] * y[i];
            if (needle_dot_i8(x + skip, y, n) != want) rc = 5;
        }
    }
    printf("CX_QUANT_TEST rc=%d\n", rc);
    if (rc) exit(rc);
    return 0;
}
