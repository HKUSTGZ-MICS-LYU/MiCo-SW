// Signed Q8 x Q8, static storage. Same binary can be run on the blocking
// and overlapping VPU implementations. All checks are outside the timers.
#ifdef SOC
#include "sim_stdlib.h"
#else
#include <stdio.h>
#endif
#include "mico_qnn.h"
#ifndef REF
#error "Build with OPT='cfu ref' on MiCoSoc, OPT=ref on host"
#endif

enum { N = 65, D = 128, RUNS = 5 };
static _Alignas(64) int8_t q[2*D+8], keys[N*D+8];
static int32_t got[2*N+1], want[2*N];

static inline unsigned tick(void) {
#ifdef SOC
    unsigned t;
    __asm__ volatile("rdcycle %0" : "=r"(t) :: "memory");
    return t;
#else
    return 0;
#endif
}

static int check(int n, int dim, int stride, int off, int mat, int timed) {
    int count = mat ? 2*n : n;
    unsigned times[RUNS];
    Tensor2D_Q8 x = {{mat ? 2u : 1u,dim},q+off,1,8}, w = {{n,dim},keys,1,8};
    for (int t = -1; t < (timed ? RUNS : 0); ++t) {
        // Force both operands dirty between calls. Keeping a stale register
        // or merely replacing fence.i with a compiler barrier is incorrect.
        q[off] = 112-t;
        keys[0] = -113+t;
        if (mat) MiCo_Q8_MatMul_Ref(want,&x,&w);
        else {
            w.shape[0] = 1;
            for (int j=0; j<n; ++j) {
                w.data = keys + j*stride;
                MiCo_Q8_MatMul_Ref(want+j,&x,&w);
            }
        }
        for (int i=0; i<count; ++i) got[i]=~want[i];
        got[count]=0x12345678;
        unsigned a=tick();
        if (mat) MiCo_Q8_MatMul(got,&x,&w);
        else MiCo_Q8_MatVecStrided(got,q+off,keys,n,dim,stride);
        unsigned b=tick();
        if (got[count]!=0x12345678) return 2;
        for (int j=0; j<count; ++j) if (got[j]!=want[j]) {
            printf("VPU_BAD n=%d dim=%d stride=%d off=%d mat=%d trial=%d row=%d got=%d ref=%d\n",
                   n,dim,stride,off,mat,t,j,got[j],want[j]);
            return 1;
        }
        if (t>=0) times[t]=b-a;
    }
    if (timed) {
        printf("VPU_CASE rows=%d dim=%d stride=%d mat=%d cycles",n,dim,stride,mat);
        for (int i=0;i<RUNS;++i) printf(" %u",times[i]);
        putchar('\n');
    }
    return 0;
}

int main(void) {
    for (int i=0;i<2*D+8;++i) q[i]=(i*37%256)-128;
    for (int i=0;i<N*D+8;++i) keys[i]=127-((i*19+i/23)%256);
    if (check(0,48,96,0,0,0) || check(3,0,0,0,0,0) || check(1,17,17,0,0,0) ||
        check(5,64,72,4,0,0) || check(5,64,73,0,0,0) || check(7,71,80,0,0,0) ||
        check(3,19,19,0,1,0) || check(1,128,128,0,1,0) || check(27,103,104,0,0,0) ||
        check(32,48,96,0,0,1) || check(65,64,120,0,0,1) || check(32,128,128,0,1,1))
        return 1;
    puts("VPU_SCHEDULE_PASS");
    return 0;
}
