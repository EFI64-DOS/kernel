// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Run on a homogeneous QEMU CPU topology with up to 32 logical CPUs.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/sysinfo.h>
#include <cpuid.h>

static unsigned ready,go,seen;
static int avx,rdtscp;
static _Thread_local volatile unsigned local;

static void *compute(void *arg) {
    unsigned marker=(uintptr_t)arg;
    local=marker;
    __atomic_fetch_add(&ready,1,__ATOMIC_RELEASE);
    while(!__atomic_load_n(&go,__ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    unsigned mask=0;
    for(unsigned round=0;round<6;round++) {
        unsigned v=marker;
        if(avx) __asm__ volatile("vmovd %0,%%xmm5; vinsertf128 $1,%%xmm5,%%ymm5,%%ymm5"
                                 ::"r"(marker):"xmm5");
        for(int i=0;i<100000;i++) {
            unsigned a,b,c,d;
            if(rdtscp) __asm__ volatile("rdtscp":"=a"(a),"=d"(d),"=c"(c));
            else {
                __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(1));
                c=b>>24;
            }
            if(c<32) mask|=1u<<c;
        }
        if(avx) __asm__ volatile("vextractf128 $1,%%ymm5,%%xmm5; vmovd %%xmm5,%0"
                                 :"=r"(v)::"xmm5");
        if(v!=marker || local!=marker || gettid()<=0) return (void *)1;
    }
    __atomic_fetch_or(&seen,mask,__ATOMIC_RELAXED);
    return NULL;
}

#define CHECK(expr) do { if(!(expr)) {printf("FAIL line %d\n",__LINE__);return 1;} } while(0)
int main(void) {
    unsigned a,b,c,d;
    __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(1));
    avx=(c&0x18000000)==0x18000000;
    __cpuid(0x80000001,a,b,c,d);
    rdtscp=!!(d&(1u<<27));
    cpu_set_t set,back;
    CHECK(!sched_getaffinity(0,sizeof set,&set));
    unsigned n=CPU_COUNT(&set);
    printf("CPUs %u online %d configured %d mask %x AVX %d RDTSCP %d\n",
           n,get_nprocs(),get_nprocs_conf(),(unsigned)set.bits,avx,rdtscp);
    CHECK(n && n==sysconf(_SC_NPROCESSORS_ONLN));
    CHECK(get_nprocs_conf()>=get_nprocs());
    CHECK(!pthread_setaffinity_np(pthread_self(),sizeof set,&set));
    CHECK(!pthread_getaffinity_np(pthread_self(),sizeof back,&back) && back.bits==set.bits);
    cpu_set_t one={1};
    CHECK(!sched_setaffinity(0,sizeof one,&one));
    CHECK(!sched_getaffinity(0,sizeof back,&back) && back.bits==1);
    CHECK(!sched_setaffinity(0,sizeof set,&set));
    pthread_t threads[32];
    unsigned jobs=n>32?32:n;
    for(unsigned i=0;i<jobs;i++)
        CHECK(!pthread_create(&threads[i],NULL,compute,(void *)(uintptr_t)(i+1)));
    while(__atomic_load_n(&ready,__ATOMIC_ACQUIRE)<jobs) sched_yield();
    __atomic_store_n(&go,1,__ATOMIC_RELEASE);
    for(unsigned i=0;i<jobs;i++) {
        void *result;
        CHECK(!pthread_join(threads[i],&result) && !result);
    }
    printf("CPU execution mask %x\n",seen);
    cpu_set_t ran={seen};
    CHECK(CPU_COUNT(&ran)>=jobs);
    puts("PASS SMP, affinity, TLS and vector context");
    return 0;
}
