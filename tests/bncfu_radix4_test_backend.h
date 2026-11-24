#ifndef BNCFU_RADIX4_TEST_BACKEND_H
#define BNCFU_RADIX4_TEST_BACKEND_H
#include <stddef.h>
#include <stdint.h>
#ifndef BNCFU_REG_DEPTH
#define BNCFU_REG_DEPTH 2
#endif
#if BNCFU_REG_DEPTH < 2 || BNCFU_REG_DEPTH > 8
#error "Test model requires 2..8 banks"
#endif
#define BNCFU_REUSE_REGS (BNCFU_REG_DEPTH - 1)
#define BNCFU_QTYPE_2B 2u
#define BNCFU_QTYPE_15B 3u
void bncfu_enable(void);
void bncfu_dma_fence(void);
void bncfu_config(unsigned qtype);
void bncfu_load(unsigned bank, const void *addr);
int32_t bncfu_bdot2(unsigned a, unsigned w);
extern size_t bncfu_model_dots, bncfu_model_weight_loads, bncfu_model_activation_loads;
#endif
