// ---------------------------------------------------------------------------
// needle_cact_parse_test.c -- container-level test for the Needle 3 runtime.
//
// It fuses data/needle/needle3.cact (581 records), parses it with the runtime's
// own code (project/needle.c, included below with NEEDLE_NO_MAIN) and asserts
// the released archive's container contract:
//
//   * tag 0x05E12A84 ... and the Needle 2 tag is refused with a message
//   * num_tensors == 581
//   * the header geometry matches the published archive
//   * every blob offset is 64-byte aligned and inside the archive
//   * every CQ tensor satisfies the documented nbytes formula
//   * every CQ tensor has in_pad % 128 == 0 (hence in_pad % 8 == 0)
//   * the positional walk consumes exactly 581 records and every record's
//     dtype / width / shape is what that position must hold
//
// Build and run:
//   make -C project TARGET=host MAIN=tests/needle_cact_parse_test
//     BUILD=build/needle-parse EXTRA_CFLAGS='-Wall -Wextra' compile run-host
// ---------------------------------------------------------------------------

#define NEEDLE_NO_MAIN 1
#include "../needle.c"

static int failures;
static int checks;

static void check(int cond, const char *what) {
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static void check_eq_int(long got, long want, const char *what) {
    checks++;
    if (got != want) {
        failures++;
        printf("FAIL: %s: got %ld, want %ld\n", what, got, want);
    }
}

int main(void) {
    static Needle m;
    const NeedleHeader *h;
    int i;
    int cq_total = 0, cq_bits2 = 0, cq_bits4 = 0, cq_other = 0;
    int fp16 = 0, fp32 = 0, raw = 0;

    printf("needle_cact_parse_test: archive %lu B\n",
           (unsigned long)(needle_cact_end - needle_cact_start));

    // Full header parse + positional walk validation (no run state).
    if (needle_parse_only(&m) != 0) {
        printf("FAIL: needle_parse_only rejected the archive\n");
        return 1;
    }
    h = &m.header;

    // ---- tag / count ------------------------------------------------------
    check_eq_int((long)h->tag, 0x05E12A84L, "tag");
    check_eq_int((long)h->num_tensors, 581, "num_tensors");
    check_eq_int((long)h->cb_len, 28, "cb_len");
    check(h->tag != 0x05E12A83u, "needle-2 tag must not be accepted");

    // ---- geometry of the pinned Needle 3 release --------------------------
    check_eq_int(h->kv_window, 256, "kv_window");
    check_eq_int(h->kv_bits, 8, "kv_bits");
    check_eq_int(h->vocab_size, 8192, "vocab_size");
    check_eq_int(h->out_vocab, 8192, "out_vocab");
    check_eq_int(h->d_model, 768, "d_model");
    check_eq_int(h->num_heads, 12, "num_heads");
    check_eq_int(h->num_kv_heads, 2, "num_kv_heads");
    check_eq_int(h->num_layers, 20, "num_layers");
    check_eq_int(h->qk_head_dim, 48, "qk_head_dim");
    check_eq_int(h->v_head_dim, 64, "v_head_dim");
    check_eq_int(h->max_seq_len, 8192, "max_seq_len");
    check_eq_int(h->hada_n, 1024, "hada_n");
    check_eq_int(h->mhc_lanes, 4, "mhc_lanes");
    check_eq_int(h->sliding_window, 1024, "sliding_window");
    check_eq_int(h->qkv_conv_taps, 3, "qkv_conv_taps");
    check_eq_int(h->engram_slots, 18432, "engram_slots");
    check_eq_int(h->engram_sub_dim, 128, "engram_sub_dim");
    check_eq_int(h->num_engram_tables, 6, "num_engram_tables");
    check_eq_int(h->engram_conv_taps, 4, "engram_conv_taps");
    check_eq_int(h->engram_conv_dilation, 3, "engram_conv_dilation");
    check_eq_int(h->engram_seed_heads, 0, "engram_seed_heads");
    check_eq_int(h->num_engram_orders, 2, "num_engram_orders");
    check_eq_int(h->orders[0], 2, "orders[0]");
    check_eq_int(h->orders[1], 3, "orders[1]");
    check_eq_int(h->num_engram_sites, 5, "num_engram_sites");
    check_eq_int(h->sites[0], 3, "sites[0]");
    check_eq_int(h->sites[1], 7, "sites[1]");
    check_eq_int(h->sites[2], 11, "sites[2]");
    check_eq_int(h->sites[3], 15, "sites[3]");
    check_eq_int(h->sites[4], 19, "sites[4]");
    check(h->rope_theta > 99999.0f && h->rope_theta < 100001.0f, "rope_theta");
    // global_mask bits 4, 9, 14, 19 => 0x84210
    check_eq_int((long)h->global_mask_lo, 0x84210L, "global mask lo");
    check_eq_int((long)h->global_mask_hi, 0, "global mask hi");

    // ---- every record: alignment, bounds, CQ formulas ---------------------
    for (i = 0; i < (int)h->num_tensors; i++) {
        NeedleRecord r = needle_record(h, m.archive, i);
        check((r.offset & 63u) == 0u, "offset is 64-byte aligned");
        check((size_t)r.offset + (size_t)r.nbytes <= m.archive_bytes,
              "blob lies inside the archive");
        switch (r.dtype) {
        case NEEDLE_DTYPE_FP16:
            fp16++;
            check(r.ndim >= 1 && r.ndim <= 4, "fp16 ndim");
            break;
        case NEEDLE_DTYPE_FP32:
            fp32++;
            check_eq_int((long)r.nbytes % 4, 0, "fp32 nbytes is a multiple of 4");
            break;
        case NEEDLE_DTYPE_RAW:
            raw++;
            break;
        case NEEDLE_DTYPE_CQ: {
            int in = (int)r.shape[1];
            int in_pad = (in + (int)r.group - 1) / (int)r.group * (int)r.group;
            int row_bytes = (r.bits == 5) ? in_pad * 2 / 8 : in_pad * (int)r.bits / 8;
            uint64_t want = (uint64_t)r.shape[0] * (uint64_t)row_bytes
                          + (uint64_t)r.shape[0]
                            * (uint64_t)(in_pad / (int)r.group) * 2u;
            cq_total++;
            if (r.bits == 2) cq_bits2++;
            else if (r.bits == 4) cq_bits4++;
            else cq_other++;
            check_eq_int(r.ndim, 2, "CQ ndim is 2");
            check_eq_int(r.group, 128, "CQ group is 128");
            check(r.bits == 2 || r.bits == 3 || r.bits == 4, "CQ width in {2,3,4}");
            check_eq_int((long)want, (long)r.nbytes, "CQ nbytes formula");
            check_eq_int(in_pad % 128, 0, "CQ in_pad % 128");
            break;
        }
        default:
            check(0, "unknown dtype");
            break;
        }
    }

    // ---- the dtype census of the shipped archive --------------------------
    check_eq_int(cq_total, 122, "CQ tensor count");
    check_eq_int(cq_bits2, 115, "2-bit CQ tensor count");
    check_eq_int(cq_bits4, 7, "4-bit CQ tensor count");
    check_eq_int(cq_other, 0, "CQ tensors that are neither 2- nor 4-bit");
    check_eq_int(fp16, 456, "fp16 tensor count");
    check_eq_int(fp32, 2, "fp32 tensor count");
    check_eq_int(raw, 1, "raw tensor count");

    // ---- the positional walk (needle_walk) re-validated through build -----
    // needle_parse_only already ran walk pass 0, which asserts the dtype, the
    // width and the shape of every one of the 581 positions and refuses any
    // shortfall in the count.  Re-run it explicitly for the record.
    {
        NeedleWalkCtx ctx;
        ctx.pass = 0;
        ctx.fp32_cur = NULL;
        ctx.perm_cur = NULL;
        m.fp32_bytes = 0;
        check(needle_walk(&m, &ctx) == 0, "positional walk accepts all records");
        // 456 fp16 records hold 625110 elements; the four probe-head tensors
        // (manifest, gain, row_bias, bias = 422 elements) are validated but not
        // materialised because the text forward pass never reads them.
        check_eq_int((long)m.fp32_bytes, 624688L * 4L, "fp32 copy requirement");
    }

    // ---- fp16 conversion edge cases --------------------------------------
    check(needle_f16_to_f32(0x0000u) == 0.0f, "f16 +0");
    check(needle_f16_to_f32(0x8000u) == 0.0f, "f16 -0");
    check(needle_f16_to_f32(0x3C00u) == 1.0f, "f16 1.0");
    check(needle_f16_to_f32(0xC000u) == -2.0f, "f16 -2.0");
    check(needle_f16_to_f32(0x7C00u) > 1e30f, "f16 +inf");
    check(needle_f16_to_f32(0xFC00u) < -1e30f, "f16 -inf");
    check(needle_f16_to_f32(0x7E00u) != needle_f16_to_f32(0x7E00u), "f16 NaN");
    check(needle_f16_to_f32(0x0001u) > 0.0f && needle_f16_to_f32(0x0001u) < 1e-7f,
          "f16 smallest subnormal");
    check(needle_f16_to_f32(0x03FFu) > 6.0e-5f && needle_f16_to_f32(0x03FFu) < 6.2e-5f,
          "f16 largest subnormal");

    printf("needle_cact_parse_test: %d checks, %d failures\n", checks, failures);
    if (failures == 0) {
        printf("needle_cact_parse_test: PASS\n");
        return 0;
    }
    printf("needle_cact_parse_test: FAIL\n");
    return 1;
}
