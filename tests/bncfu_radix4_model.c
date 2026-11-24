/* Host-only instruction model. Executes the production kernel's scheduling,
 * including independent W cursors and full-vector aligned DMA loads.
 * It does not model RTL cycle timing, caches, or bus response ordering.
 */
#include "bitnet_cfu_radix4.h"
#include "bncfu_radix4_test_backend.h"
#include <assert.h>
#include <string.h>
static uint8_t banks[BNCFU_REG_DEPTH][BNCFU_RADIX4_LANES];
static unsigned cursor[BNCFU_REG_DEPTH];
static unsigned mode;
size_t bncfu_model_dots, bncfu_model_weight_loads, bncfu_model_activation_loads;
void bncfu_enable(void) {}
void bncfu_dma_fence(void) {}
void bncfu_config(unsigned qtype) {
    assert(qtype == BNCFU_QTYPE_2B || qtype == BNCFU_QTYPE_15B);
#if !defined(BNCFU_WITH_Q2) || !BNCFU_WITH_Q2
    /* Model the actual absence of the -2 datapath, not just a qtype default. */
    assert(qtype == BNCFU_QTYPE_15B);
#endif
    mode = qtype;
    memset(cursor, 0, sizeof(cursor));
}
void bncfu_load(unsigned bank, const void *addr) {
    assert(bank < BNCFU_REG_DEPTH);
    assert((uintptr_t)addr % BNCFU_RADIX4_LANES == 0);
    memcpy(banks[bank], addr, BNCFU_RADIX4_LANES);
    cursor[bank] = 0;
    if (bank) ++bncfu_model_weight_loads;
    else ++bncfu_model_activation_loads;
}
int32_t bncfu_bdot2(unsigned a, unsigned w) {
    assert((mode == BNCFU_QTYPE_2B || mode == BNCFU_QTYPE_15B)
        && a == 0 && w > 0 && w < BNCFU_REG_DEPTH);
    assert(cursor[w] < 4);
    int32_t result = 0;
    for (size_t i = 0; i < BNCFU_RADIX4_LANES; ++i) {
        const unsigned code = (banks[w][cursor[w] * (BNCFU_RADIX4_LANES / 4) + i / 4]
            >> (2 * (i % 4))) & 3u;
        const int digit = mode == BNCFU_QTYPE_15B
            ? (code == 1 ? 1 : code == 3 ? -1 : 0)
            : (code < 2 ? (int)code : (int)code - 4);
        const unsigned raw_a = banks[a][i];
        const int activation = raw_a < 128 ? (int)raw_a : (int)raw_a - 256;
        result += digit * activation;
    }
    ++cursor[w];
    ++bncfu_model_dots;
    return result;
}
