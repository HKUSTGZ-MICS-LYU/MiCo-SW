/* Experimental CPU arithmetic differential gate; NOT complete Zve32x.
 * No riscv_vector.h, compiler autovectorization, FPU, compressed instructions,
 * nonzero-vstart, FOF, or masked memory. Register transport is unmasked e8 with
 * EEW==SEW. v0=mask, v8/v16=inputs, v24=old destination/output; LMUL1 or legal
 * LMUL2 widening/narrowing. Compare mask tails are architecturally agnostic.
 * Catalog and case order are an ABI checked by run_vicuna2_arch_tests.py.
 */
#include "sim_stdlib.h"
#include <stdint.h>
#include <limits.h>

#ifndef ARCH_VLEN
#define ARCH_VLEN 128
#endif
#ifndef ARCH_PROFILE
#define ARCH_PROFILE 0
#endif
#ifndef ARCH_CATALOG_ID
#define ARCH_CATALOG_ID 0
#endif
#ifndef ARCH_NEGATIVE
#define ARCH_NEGATIVE 0
#endif
#if ARCH_VLEN < 64 || (ARCH_VLEN & (ARCH_VLEN - 1)) || ARCH_VLEN > 4096
#error "ARCH_VLEN must be a power of two in [64,4096]"
#endif
#if !defined(__riscv_zve32x) || defined(__riscv_flen) || defined(__riscv_compressed)
#error "Build RV32IM Zve32x/ilp32, no F/D/C, without automatic vectorization"
#endif

enum Kind {BINARY, COMPARE, MERGE, WIDE, NARROW, REDUCE, SCALAR_OUT,
           SCALAR_IN, BROADCAST, MAC};
#define ARCH_OP_LIST(X) \
 X(ADD, "vadd.vv", BINARY) \
 X(SUB, "vsub.vv", BINARY) \
 X(AND, "vand.vv", BINARY) \
 X(OR, "vor.vv", BINARY) \
 X(XOR, "vxor.vv", BINARY) \
 X(SLL, "vsll.vv", BINARY) \
 X(SRL, "vsrl.vv", BINARY) \
 X(SRA, "vsra.vv", BINARY) \
 X(MIN, "vmin.vv", BINARY) \
 X(MINU, "vminu.vv", BINARY) \
 X(MAX, "vmax.vv", BINARY) \
 X(MAXU, "vmaxu.vv", BINARY) \
 X(MUL, "vmul.vv", BINARY) \
 X(MULH, "vmulh.vv", BINARY) \
 X(MULHU, "vmulhu.vv", BINARY) \
 X(MULHSU, "vmulhsu.vv", BINARY) \
 X(DIV, "vdiv.vv", BINARY) \
 X(DIVU, "vdivu.vv", BINARY) \
 X(REM, "vrem.vv", BINARY) \
 X(REMU, "vremu.vv", BINARY) \
 X(EQ, "vmseq.vv", COMPARE) \
 X(NE, "vmsne.vv", COMPARE) \
 X(LT, "vmslt.vv", COMPARE) \
 X(LTU, "vmsltu.vv", COMPARE) \
 X(LE, "vmsle.vv", COMPARE) \
 X(LEU, "vmsleu.vv", COMPARE) \
 X(MERGE_OP, "vmerge.vvm", MERGE) \
 X(WADD, "vwadd.vv", WIDE) \
 X(WADDU, "vwaddu.vv", WIDE) \
 X(WSUB, "vwsub.vv", WIDE) \
 X(WSUBU, "vwsubu.vv", WIDE) \
 X(WMUL, "vwmul.vv", WIDE) \
 X(WMULU, "vwmulu.vv", WIDE) \
 X(WMULSU, "vwmulsu.vv", WIDE) \
 X(NSRL, "vnsrl.wv", NARROW) \
 X(NSRA, "vnsra.wv", NARROW) \
 X(REDSUM, "vredsum.vs", REDUCE) \
 X(REDAND, "vredand.vs", REDUCE) \
 X(REDOR, "vredor.vs", REDUCE) \
 X(REDXOR, "vredxor.vs", REDUCE) \
 X(REDMIN, "vredmin.vs", REDUCE) \
 X(REDMINU, "vredminu.vs", REDUCE) \
 X(REDMAX, "vredmax.vs", REDUCE) \
 X(REDMAXU, "vredmaxu.vs", REDUCE) \
 X(MOVE_OUT, "vmv.x.s", SCALAR_OUT) \
 X(MOVE_IN, "vmv.s.x", SCALAR_IN) \
 X(SPLAT, "vmv.v.x", BROADCAST) \
 X(MACC, "vmacc.vv", MAC) \
 X(NMSAC, "vnmsac.vv", MAC) \
 X(MADD, "vmadd.vv", MAC) \
 X(NMSUB, "vnmsub.vv", MAC)
#define ENUM_OP(id, name, kind) OP_##id,
enum Op {ARCH_OP_LIST(ENUM_OP) OP_COUNT};
#undef ENUM_OP
struct OpInfo {const char *name; enum Kind kind;};
#define OP_INFO(id, name, kind) {name, kind},
static const struct OpInfo ops[] = {ARCH_OP_LIST(OP_INFO)};
#undef OP_INFO
static const char *kind_names[] = {"binary", "compare", "merge", "wide", "narrow",
                                  "reduce", "scalar_out", "scalar_in", "broadcast", "mac"};
enum {CORE_COUNT=27, VBYTES=ARCH_VLEN/8, GUARD=16, CAPACITY=2*VBYTES,
      BUF_SIZE=CAPACITY+2*GUARD, PROFILE_OPS=ARCH_PROFILE ? OP_COUNT : CORE_COUNT,
      EXPECT_CASES=ARCH_PROFILE ? 1656 : 972};
struct Buffer {uint8_t pre[GUARD], data[CAPACITY], post[GUARD];};
#define ONCHIP __attribute__((section(".onchip"), aligned(64)))
static struct Buffer a ONCHIP, b ONCHIP, old ONCHIP, mask ONCHIP, out ONCHIP;
static struct Buffer a_saved ONCHIP, b_saved ONCHIP, old_saved ONCHIP, mask_saved ONCHIP, want ONCHIP;
static uint32_t cases, checks, failures;
static volatile uint32_t current_case=UINT32_MAX, expected_pc, expected_armed, expected_seen;
static const uint32_t scalar_operand=0x8000007fu, scalar_unchanged=0x6b28ac41u;

static void text(const char *p) {while (*p) putchar(*p++);}
static void number(uint32_t n) {
    char digits[10]; unsigned size=0;
    do {digits[size++]=(char)('0'+n%10u); n/=10u;} while (n);
    while (size) putchar(digits[--size]);
}
static void field(const char *p, uint32_t n) {text(p); number(n);}
static void __attribute__((interrupt("machine"), aligned(4))) trap(void) {
    uintptr_t cause, pc, value;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    __asm__ volatile("csrr %0, mepc" : "=r"(pc));
    __asm__ volatile("csrr %0, mtval" : "=r"(value));
    if (expected_armed && cause==2 && pc==expected_pc) {
        expected_armed=0; ++expected_seen;
        __asm__ volatile("csrw mepc, %0" :: "r"(pc+4) : "memory");
        return;
    }
    field("VICUNA2_ARCH_UNEXPECTED_TRAP case=", current_case);
    field(" mcause=", (uint32_t)cause); field(" mepc=", (uint32_t)pc);
    field(" mtval=", (uint32_t)value); putchar('\n'); exit(1);
}
static uint32_t bits(unsigned sew) {return sew==32 ? UINT32_MAX : (1u<<sew)-1u;}
static int64_t signed_value(uint32_t raw, unsigned sew) {
    const uint32_t sign=1u<<(sew-1);
    const uint32_t value=raw&bits(sew);
    return (int64_t)value-((value&sign) ? ((int64_t)1<<sew) : 0);
}
static uint32_t raw(const uint8_t *p, unsigned sew) {
    uint32_t value=0;
    for (unsigned i=0; i<sew/8; ++i) value|=(uint32_t)p[i]<<(8*i);
    return value;
}
static void put_raw(uint8_t *p, unsigned sew, uint32_t value) {
    for (unsigned i=0; i<sew/8; ++i) p[i]=(uint8_t)(value>>(8*i));
}
static void copy_bytes(void *dst, const void *src, unsigned count) {
    uint8_t *d=dst; const uint8_t *s=src;
    for (unsigned i=0;i<count;++i) d[i]=s[i];
}
static void fill(struct Buffer *p, unsigned salt) {
    uint8_t *bytes=(uint8_t *)p;
    for (unsigned i=0;i<BUF_SIZE;++i) bytes[i]=(uint8_t)(0xa5u^salt^(37u*i));
}
static uint32_t sample_a(unsigned i, unsigned sew) {
    const uint32_t sign=1u<<(sew-1), max=bits(sew);
    switch(i%8) {
    case 0: case 1: return sign;
    case 2: return sign-1;
    case 3: return max;
    case 4: return 0;
    case 5: return 1;
    case 6: return sign+1;
    default: return 0x55u&max;
    }
}
static uint32_t sample_b(unsigned i, unsigned sew, unsigned mode) {
    if (mode==1 && (i&1)) return sample_a(i,sew); /* active equal compares */
    const uint32_t sign=1u<<(sew-1), max=bits(sew);
    switch(i%8) {
    case 0: return max;       /* signed MIN/-1 and shift masked by SEW-1 */
    case 1: case 3: return 0; /* division/remainder by zero */
    case 2: return 1;
    case 4: return sign;
    case 5: return max;
    case 6: return 63u&max;
    default: return 5;
    }
}
static void prepare(unsigned sew, enum Kind kind, unsigned mode) {
    fill(&a,1); fill(&b,2); fill(&old,3); fill(&mask,4); fill(&out,5);
    for (unsigned i=0;i<VBYTES/(sew/8);++i) {
        put_raw(a.data+i*(sew/8),sew,sample_a(i,sew));
        const unsigned bsew=kind==NARROW ? 2*sew : sew;
        put_raw(b.data+i*(bsew/8),bsew,sample_b(i,bsew,mode));
    }
    for (unsigned i=0;i<VBYTES;++i) mask.data[i]=mode==0 ? 0xff : mode==1 ? 0xaa : 0;
    copy_bytes(&a_saved,&a,BUF_SIZE); copy_bytes(&b_saved,&b,BUF_SIZE);
    copy_bytes(&old_saved,&old,BUF_SIZE); copy_bytes(&mask_saved,&mask,BUF_SIZE);
    copy_bytes(&want,&out,BUF_SIZE);
    copy_bytes(want.data,old.data,kind==WIDE ? 2*VBYTES : VBYTES);
}

/* Explicit non-x0 AVL source is essential for AVL=0: rs1=x0 with rd!=x0
 * means VLMAX, not zero. The helper never depends on compiler vector state. */
#define SETVL(e,l) __asm__ volatile("mv t0, %1\n\tvsetvli %0, t0, e" #e ", m" #l ", tu, mu" \
                                    : "=r"(actual) : "r"(vl) : "t0", "memory")
static uint32_t set_vl(unsigned sew, unsigned lmul, uint32_t vl) {
    uint32_t actual;
    if (lmul==2) {
        switch(sew) {case 8: SETVL(8,2); break; case 16: SETVL(16,2); break;
                     default: SETVL(32,2); break;}
    } else {
        switch(sew) {case 8: SETVL(8,1); break; case 16: SETVL(16,1); break;
                     default: SETVL(32,1); break;}
    }
    return actual;
}
#undef SETVL
static void load_registers(enum Kind kind) {
    set_vl(8,1,VBYTES);
    __asm__ volatile("vle8.v v0, (%0)\n\tvle8.v v8, (%1)" ::
                     "r"(mask.data),"r"(a.data) : "v0","v8","memory");
    set_vl(8,kind==NARROW ? 2 : 1,kind==NARROW ? 2*VBYTES : VBYTES);
    __asm__ volatile("vle8.v v16, (%0)" :: "r"(b.data) : "v16","v17","memory");
    set_vl(8,kind==WIDE ? 2 : 1,kind==WIDE ? 2*VBYTES : VBYTES);
    __asm__ volatile("vle8.v v24, (%0)" :: "r"(old.data) : "v24","v25","memory");
}
static void store_registers(enum Kind kind) {
    /* Raw e8 dump also avoids vsm.v's native EVL_MASK/SEW32 path entirely. */
    set_vl(8,kind==WIDE ? 2 : 1,kind==WIDE ? 2*VBYTES : VBYTES);
    __asm__ volatile("vse8.v v24, (%0)" :: "r"(out.data) : "memory");
}
#define DEST "v24","v25","memory"
#define EXEC(id,insn) case OP_##id: \
    if(mode) __asm__ volatile(insn " v24, v8, v16, v0.t" ::: DEST); \
    else __asm__ volatile(insn " v24, v8, v16" ::: DEST); break
#define NEXEC(id,insn) case OP_##id: \
    if(mode) __asm__ volatile(insn " v24, v16, v8, v0.t" ::: DEST); \
    else __asm__ volatile(insn " v24, v16, v8" ::: DEST); break
static __attribute__((noinline,noclone)) uint32_t execute_op(enum Op op,unsigned mode) {
    uint32_t scalar=scalar_unchanged;
    switch(op) {
    EXEC(ADD,"vadd.vv"); EXEC(SUB,"vsub.vv"); EXEC(AND,"vand.vv");
    EXEC(OR,"vor.vv"); EXEC(XOR,"vxor.vv"); EXEC(SLL,"vsll.vv");
    EXEC(SRL,"vsrl.vv"); EXEC(SRA,"vsra.vv"); EXEC(MIN,"vmin.vv");
    EXEC(MINU,"vminu.vv"); EXEC(MAX,"vmax.vv"); EXEC(MAXU,"vmaxu.vv");
    EXEC(MUL,"vmul.vv"); EXEC(MULH,"vmulh.vv"); EXEC(MULHU,"vmulhu.vv");
    EXEC(MULHSU,"vmulhsu.vv"); EXEC(DIV,"vdiv.vv"); EXEC(DIVU,"vdivu.vv");
    EXEC(REM,"vrem.vv"); EXEC(REMU,"vremu.vv"); EXEC(EQ,"vmseq.vv");
    EXEC(NE,"vmsne.vv"); EXEC(LT,"vmslt.vv"); EXEC(LTU,"vmsltu.vv");
    EXEC(LE,"vmsle.vv"); EXEC(LEU,"vmsleu.vv");
    case OP_MERGE_OP: __asm__ volatile("vmerge.vvm v24,v8,v16,v0" ::: DEST); break;
    EXEC(WADD,"vwadd.vv"); EXEC(WADDU,"vwaddu.vv"); EXEC(WSUB,"vwsub.vv");
    EXEC(WSUBU,"vwsubu.vv"); EXEC(WMUL,"vwmul.vv"); EXEC(WMULU,"vwmulu.vv");
    EXEC(WMULSU,"vwmulsu.vv"); NEXEC(NSRL,"vnsrl.wv"); NEXEC(NSRA,"vnsra.wv");
    NEXEC(REDSUM,"vredsum.vs"); NEXEC(REDAND,"vredand.vs");
    NEXEC(REDOR,"vredor.vs"); NEXEC(REDXOR,"vredxor.vs");
    NEXEC(REDMIN,"vredmin.vs"); NEXEC(REDMINU,"vredminu.vs");
    NEXEC(REDMAX,"vredmax.vs"); NEXEC(REDMAXU,"vredmaxu.vs");
    case OP_MOVE_OUT: __asm__ volatile("vmv.x.s %0,v16" : "=r"(scalar) :: "memory"); break;
    case OP_MOVE_IN: __asm__ volatile("vmv.s.x v24,%0" :: "r"(scalar_operand) : DEST); break;
    case OP_SPLAT: __asm__ volatile("vmv.v.x v24,%0" :: "r"(scalar_operand) : DEST); break;
    EXEC(MACC,"vmacc.vv"); EXEC(NMSAC,"vnmsac.vv");
    EXEC(MADD,"vmadd.vv"); EXEC(NMSUB,"vnmsub.vv");
    default: text("VICUNA2_ARCH_FAIL invalid_dispatch\n"); exit(1);
    }
    return scalar;
}
#undef EXEC
#undef NEXEC
#undef DEST

/* Independent scalar arithmetic: no vector intrinsic, decoded RTL predicate,
 * signed overflow, signed-left-shift, or implementation-defined right shift.
 * Division operands are widened to int64; MIN/-1 and divide-by-zero are
 * handled explicitly according to the ISA, not C's undefined behavior. */
static int64_t arithmetic_shift(int64_t value,unsigned shift) {
    const int64_t divisor=(int64_t)1<<shift;
    return value>=0 ? value/divisor : -((-value+divisor-1)/divisor);
}
static uint32_t oracle(enum Op op,uint32_t au,uint32_t bu,uint32_t du,unsigned sew) {
    const uint32_t m=bits(sew), shift=bu&(sew-1);
    const int64_t as=signed_value(au,sew), bs=signed_value(bu,sew);
    uint64_t value=0;
    switch(op) {
    case OP_ADD: case OP_REDSUM: value=(uint64_t)au+bu; break;
    case OP_SUB: value=(uint64_t)au-bu; break;
    case OP_AND: case OP_REDAND: value=au&bu; break;
    case OP_OR: case OP_REDOR: value=au|bu; break;
    case OP_XOR: case OP_REDXOR: value=au^bu; break;
    case OP_SLL: value=(uint64_t)au<<shift; break;
    case OP_SRL: value=au>>shift; break;
    case OP_SRA: value=(uint64_t)arithmetic_shift(as,shift); break;
    case OP_MIN: case OP_REDMIN: value=as<bs ? au : bu; break;
    case OP_MINU: case OP_REDMINU: value=au<bu ? au : bu; break;
    case OP_MAX: case OP_REDMAX: value=as>bs ? au : bu; break;
    case OP_MAXU: case OP_REDMAXU: value=au>bu ? au : bu; break;
    case OP_MUL: value=(uint64_t)au*bu; break;
    case OP_MULH: value=(uint64_t)(as*bs)>>sew; break;
    case OP_MULHU: value=((uint64_t)au*bu)>>sew; break;
    case OP_MULHSU: value=(uint64_t)(as*(int64_t)bu)>>sew; break;
    case OP_DIV: value=bs==0 ? m : (uint64_t)(as/bs); break;
    case OP_DIVU: value=bu==0 ? m : au/bu; break;
    case OP_REM: value=bs==0 ? au : (uint64_t)(as%bs); break;
    case OP_REMU: value=bu==0 ? au : au%bu; break;
    case OP_EQ: return au==bu;
    case OP_NE: return au!=bu;
    case OP_LT: return as<bs;
    case OP_LTU: return au<bu;
    case OP_LE: return as<=bs;
    case OP_LEU: return au<=bu;
    case OP_WADD: return (uint32_t)(as+bs)&bits(2*sew);
    case OP_WADDU: return (au+bu)&bits(2*sew);
    case OP_WSUB: return (uint32_t)(as-bs)&bits(2*sew);
    case OP_WSUBU: return (au-bu)&bits(2*sew);
    case OP_WMUL: return (uint32_t)(as*bs)&bits(2*sew);
    case OP_WMULU: return (uint32_t)((uint64_t)au*bu)&bits(2*sew);
    case OP_WMULSU: return (uint32_t)(as*(int64_t)bu)&bits(2*sew);
    case OP_NSRL: return (bu>>(au&(2*sew-1)))&m;
    case OP_NSRA: return (uint32_t)arithmetic_shift(signed_value(bu,2*sew),au&(2*sew-1))&m;
    case OP_MACC: value=(uint64_t)du+(uint64_t)au*bu; break;
    case OP_NMSAC: value=(uint64_t)du-(uint64_t)au*bu; break;
    case OP_MADD: value=(uint64_t)au*du+bu; break;
    case OP_NMSUB: value=(uint64_t)bu-(uint64_t)au*du; break;
    default: text("VICUNA2_ARCH_FAIL invalid_oracle\n"); exit(1);
    }
    return (uint32_t)value&m;
}
static unsigned mask_bit(unsigned lane,unsigned mode) {return mode==0 || (mode==1 && (lane&1));}
static uint32_t expected_vector(enum Op op,unsigned sew,unsigned vl,unsigned mode) {
    const enum Kind kind=ops[op].kind;
    const unsigned out_sew=kind==WIDE ? 2*sew : sew;
    uint32_t scalar=scalar_unchanged;
    if(kind==SCALAR_OUT) return (uint32_t)signed_value(raw(b_saved.data,sew),sew);
    if(kind==REDUCE) {
        if(vl) {
            uint32_t acc=raw(a_saved.data,sew);
            for(unsigned i=0;i<vl;++i) if(mask_bit(i,mode))
                acc=oracle(op,acc,raw(b_saved.data+i*(sew/8),sew),0,sew);
            put_raw(want.data,sew,acc);
        }
        return scalar;
    }
    for(unsigned i=0;i<vl;++i) {
        if(kind==SCALAR_IN && i!=0) continue;
        if(kind!=MERGE && !mask_bit(i,mode)) continue;
        const uint32_t av=raw(a_saved.data+i*(sew/8),sew);
        const unsigned bsew=kind==NARROW ? 2*sew : sew;
        const uint32_t bv=raw(b_saved.data+i*(bsew/8),bsew);
        const uint32_t dv=raw(old_saved.data+i*(out_sew/8),out_sew);
        if(kind==COMPARE) {
            const uint8_t bit=(uint8_t)(1u<<(i%8));
            if(oracle(op,av,bv,0,sew)) want.data[i/8]|=bit;
            else want.data[i/8]&=(uint8_t)~bit;
        } else {
            const uint32_t result=kind==MERGE ? (mask_bit(i,mode) ? bv : av) :
                kind==SCALAR_IN || kind==BROADCAST ? scalar_operand : oracle(op,av,bv,dv,sew);
            put_raw(want.data+i*(out_sew/8),out_sew,result);
        }
    }
    return scalar;
}
static void compare_inputs(const struct Buffer *value,const struct Buffer *saved) {
    const uint8_t *v=(const uint8_t *)value,*s=(const uint8_t *)saved;
    for(unsigned i=0;i<BUF_SIZE;++i) {++checks; failures+=v[i]!=s[i];}
}
static void run_case(enum Op op,unsigned sew,unsigned slot,unsigned mode) {
    const enum Kind kind=ops[op].kind;
    const unsigned max=VBYTES/(sew/8);
    const unsigned vl=slot==0 ? 0 : slot==1 ? 1 : slot==2 ? max-1 : max;
    const uint32_t before=failures;
    current_case=cases;
    prepare(sew,kind,mode);
    const uint32_t expected_scalar=expected_vector(op,sew,vl,mode);
    load_registers(kind);
    const uint32_t actual_vl=set_vl(sew,1,vl);
    uint32_t actual_type;
    __asm__ volatile("csrr %0, vtype" : "=r"(actual_type));
    checks+=2; failures+=actual_vl!=vl;
    failures+=actual_type!=(sew==8 ? 0u : sew==16 ? 8u : 16u);
    const uint32_t scalar=execute_op(op,mode);
    store_registers(kind);
    ++checks; failures+=scalar!=expected_scalar;
    unsigned reported=0;
    const uint8_t *got=(const uint8_t *)&out,*expected=(const uint8_t *)&want;
    for(unsigned i=0;i<BUF_SIZE;++i) {
        uint8_t valid=0xff;
        /* Mask destination tails are agnostic even under tu. All bits for
         * VL=0 must remain untouched; masked-off bits below VL obey mu. */
        if(kind==COMPARE && vl && i>=GUARD && i<GUARD+VBYTES) {
            const unsigned low=(i-GUARD)*8;
            valid=low>=vl ? 0 : vl-low>=8 ? 0xff : (uint8_t)((1u<<(vl-low))-1);
        }
        ++checks;
        if(((got[i]^expected[i])&valid)!=0) {
            ++failures;
            if(reported++<4) {
                field("VICUNA2_ARCH_MISMATCH case=",cases); field(" op=",op);
                field(" byte=",i); field(" valid_bits=",valid);
                field(" got=",got[i]); field(" expected=",expected[i]); putchar('\n');
            }
        }
    }
    compare_inputs(&a,&a_saved); compare_inputs(&b,&b_saved);
    compare_inputs(&old,&old_saved); compare_inputs(&mask,&mask_saved);
    field("VICUNA2_ARCH_CASE case=",cases); field(" op=",op); text(" name="); text(ops[op].name);
    field(" sew=",sew); field(" vl=",vl); field(" slot=",slot); field(" mask=",mode);
    field(" failures=",failures-before); text(" policy=tu_mu\n");
    ++cases;
}
static void illegal_e64(void) {
    current_case=UINT32_MAX;
    const uint32_t before=failures;
    uint32_t vl,type;
    expected_seen=0; expected_armed=0;
    __asm__ volatile("li t0,1\n\tvsetvli %0,t0,e64,m1,tu,mu\n\tcsrr %1,vtype"
                     : "=r"(vl),"=r"(type) :: "t0","memory");
    checks+=2; failures+=(type>>31)!=1; failures+=vl!=0;
    expected_armed=1;
    __asm__ volatile("la t0,1f\n\tsw t0,0(%0)\n\tfence rw,rw\n1:\tvadd.vv v24,v8,v16"
                     :: "r"(&expected_pc) : "t0","v24","memory");
    expected_armed=0;
    ++checks; failures+=expected_seen!=1;
    field("VICUNA2_ARCH_ILLEGAL case=0 name=e64_vill_then_vadd expected_mcause=2 seen=",expected_seen);
    field(" failures=",failures-before); putchar('\n');
    set_vl(8,1,0);
}
int main(void) {
    __asm__ volatile("csrw mtvec,%0" :: "r"((uintptr_t)trap) : "memory");
    const uintptr_t vs_mask=(uintptr_t)3u<<9,vs_initial=(uintptr_t)1u<<9;
    __asm__ volatile("csrc mstatus,%0\n\tcsrs mstatus,%1\n\tcsrw vstart,zero"
                     :: "r"(vs_mask),"r"(vs_initial) : "memory");
    uint32_t vlenb;
    __asm__ volatile("csrr %0,vlenb" : "=r"(vlenb));
    const char *profile=ARCH_PROFILE ? "extended-v1" : "core-v1";
    text("VICUNA2_ARCH_CONFIG profile="); text(profile);
    field(" vlen=",ARCH_VLEN); field(" vlenb=",vlenb); field(" ops=",PROFILE_OPS);
    field(" catalog=",ARCH_CATALOG_ID); field(" negative=",ARCH_NEGATIVE);
    text(" registers=v0_v8_v16_v24 memory=raw_e8_eew_eq_sew conformance=experimental\n");
    if(vlenb!=VBYTES) {text("VICUNA2_ARCH_FAIL vlen\n"); return 1;}
    for(unsigned op=0;op<PROFILE_OPS;++op) {
        field("VICUNA2_ARCH_OP op=",op); text(" name="); text(ops[op].name);
        text(" kind="); text(kind_names[ops[op].kind]); putchar('\n');
    }
    for(unsigned op=0;op<PROFILE_OPS;++op)
        for(unsigned sew=8;sew<=32;sew*=2) {
            const enum Kind kind=ops[op].kind;
            if((kind==WIDE || kind==NARROW) && sew==32) continue;
            const unsigned modes=kind==SCALAR_OUT || kind==SCALAR_IN || kind==BROADCAST ? 1 : 3;
            for(unsigned slot=0;slot<4;++slot)
                for(unsigned mode=0;mode<modes;++mode) run_case((enum Op)op,sew,slot,mode);
        }
    if(ARCH_NEGATIVE) illegal_e64();
    ++checks; failures+=cases!=EXPECT_CASES;
    text(failures ? "VICUNA2_ARCH_SMOKE FAIL profile=" : "VICUNA2_ARCH_SMOKE PASS profile=");
    text(profile); field(" cases=",cases); field(" checks=",checks); field(" failures=",failures);
    field(" expected_illegal=",ARCH_NEGATIVE); text(" unexpected_traps=0\n");
    return failures ? 1 : 0;
}
