#ifndef NEEDLE_CONFIG_H
#define NEEDLE_CONFIG_H

// Build-time configuration for the Needle 3 bare-metal runtime.
//
// Everything the model itself needs (geometry, quantisation, tokenizer) lives
// inside the .cact archive that is fused into .rodata, so this header only
// carries deployment and platform policy.

// ---------------------------------------------------------------------------
// Embedded payloads
// ---------------------------------------------------------------------------

// The archive to fuse into the ELF.  Override on the command line:
//   make MAIN=needle NEEDLE_CACT=data/needle/needle3.cact
#ifndef NEEDLE_CACT
#define NEEDLE_CACT "../data/needle/needle3.cact"
#endif

// The archive must start 64-byte aligned so that every blob inside it (all of
// which are 64-byte aligned relative to the file start) is aligned too.
// nn.h's INCLUDE_FILE uses MICO_ALIGN, which is also used for MiCo_alloc and
// other weight sections, so we deliberately do not touch it here.
#define NEEDLE_INCLUDE_FILE(section, filename, symbol) __asm__ (                 \
    ".section " #section "\n"                                                    \
    ".balign 64\n"                                                               \
    ".global " #symbol "_start\n"                                                \
    ".global " #symbol "_data\n"                                                 \
    #symbol "_start:\n"                                                          \
    #symbol "_data:\n"                                                           \
    ".incbin \"" filename "\"\n"                                                 \
    ".global " #symbol "_end\n"                                                  \
    #symbol "_end:\n"                                                            \
    ".balign 64\n"                                                               \
    ".section \".text\"\n")

// ---------------------------------------------------------------------------
// Deployment envelope
// ---------------------------------------------------------------------------

// Maximum number of tokens the KV cache holds.  The shipped archive declares
// max_seq_len = 8192, which costs ~4.4 KB/token over 20 layers (36.7 MB) and is
// far beyond a small SoC.  Reduce it for constrained targets; the runtime
// fails loudly at init when the arena does not fit rather than silently
// truncating context.
#ifndef NEEDLE_CTX
#define NEEDLE_CTX 512
#endif

// Static arena for every dynamic allocation.  There is no malloc on the
// bare-metal path: the runtime computes its requirement from the parsed header
// and refuses to start when it exceeds this budget, reporting the shortfall.
//
// The shipped 20-layer archive needs ~5.7 MB at NEEDLE_CTX=512: the fp32
// copies of the FP16 records are ~2.4 MB (the engram tables' fp16 norms are
// deliberately read on the fly, not copied, which would cost another 2.2 MB),
// the int8 KV cache is ~2.3 MB and the per-head scales ~0.33 MB.  The default
// is therefore 8 MB; a 2-layer rung fits in well under 1 MB.
#ifndef NEEDLE_ARENA_KB
#define NEEDLE_ARENA_KB 8192
#endif

// Longest prompt the tokenizer will encode, in bytes.  The escaped text (every
// space becomes the 3-byte U+2581 meta symbol) is bounded by 3x this, and the
// BPE symbol arrays are this long.
#ifndef NEEDLE_MAX_PROMPT
#define NEEDLE_MAX_PROMPT 1024
#endif

// KV cache precision.  The archive declares kv_bits; the model was post-trained
// for a specific value and leaving it to a runtime flag would silently serve
// the wrong numerics, so this is only an assert against the header.
#ifndef NEEDLE_KV_BITS_EXPECTED
#define NEEDLE_KV_BITS_EXPECTED 8
#endif

// ---------------------------------------------------------------------------
// Kernel knobs
// ---------------------------------------------------------------------------

// Private LOCAL kernel only. Each group reserves 128 * 16 int32 entries.
// The MiCo-Lib kernel has its own MICO_CQ_LUT_GROUPS setting.
#ifndef NEEDLE_LUT_GROUPS
#define NEEDLE_LUT_GROUPS 8
#endif

// ---------------------------------------------------------------------------
// Bring-up instrumentation
// ---------------------------------------------------------------------------

// Dump the magnitude of every traced intermediate so the C forward can be
// bisected against the numpy reference's trace.
// #define NEEDLE_TRACE

#endif // NEEDLE_CONFIG_H
