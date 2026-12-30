// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <asm/smp.h>
#include <cpuid.h>
#include <stdio.h>
#include <string.h>

int cpuAvx;
static char vendor[13],model[49],features[256];
static unsigned family,stepping,modelId;
static void flag(unsigned word,unsigned bit,const char *name) {
    if((word&(1u<<bit)) && strlen(features)+strlen(name)+2<=sizeof features) {
        strcat(features," ");
        strcat(features,name);
    }
}

int CpuFeaturesInit(unsigned cpu) {
    unsigned a,b,c,d;
    __cpuid(0,a,b,c,d);
    unsigned max=a;
    if(!cpu) {
        memcpy(vendor,&b,4);
        memcpy(vendor+4,&d,4);
        memcpy(vendor+8,&c,4);
    }
    __cpuid(1,a,b,c,d);
    unsigned signature=a,ecx=c,edx=d;
    int avx=0;
    if(max>=13 && (c&(1u<<26)) && (c&(1u<<28))) {
        __cpuid_count(13,0,a,b,c,d);
        if((a&7)==7) {
            uintptr_t cr4;
            __asm__ volatile("mov %%cr4,%0":"=r"(cr4));
            __asm__ volatile("mov %0,%%cr4"::"r"(cr4|(1u<<18)):"memory");
            __asm__ volatile("xsetbv"::"c"(0),"a"(7),"d"(0):"memory");
            avx=1;
        }
    }
    if(cpu && avx!=cpuAvx) return 0;
    if(!cpu) cpuAvx=avx;
    __cpuid(0x80000000,a,b,c,d);
    unsigned ext=a;
    d=0;
    if(ext>=0x80000001) __cpuid(0x80000001,a,b,c,d);
    if(d&(1u<<27))
        __asm__ volatile("wrmsr"::"c"(0xc0000103u),"a"(cpu),"d"(0):"memory");
    if(cpu) return 1;
    family=(signature>>8)&15;
    modelId=(signature>>4)&15;
    stepping=signature&15;
    if(family==6 || family==15) modelId|=(signature>>12)&0xf0;
    if(family==15) family+=(signature>>20)&255;
    flag(edx,0,"fpu"); flag(edx,4,"tsc"); flag(edx,9,"apic");
    flag(edx,23,"mmx"); flag(edx,24,"fxsr"); flag(edx,25,"sse"); flag(edx,26,"sse2");
    flag(ecx,0,"sse3"); flag(ecx,1,"pclmulqdq"); flag(ecx,9,"ssse3");
    flag(ecx,13,"cx16"); flag(ecx,19,"sse4_1"); flag(ecx,20,"sse4_2");
    flag(ecx,23,"popcnt"); flag(ecx,25,"aes"); flag(ecx,30,"rdrand");
    flag(d,11,"syscall"); flag(d,20,"nx"); flag(d,27,"rdtscp"); flag(d,29,"lm");
    if(avx) {
        flag(ecx,26,"xsave"); flag(ecx,28,"avx"); flag(ecx,12,"fma"); flag(ecx,29,"f16c");
    }
    if(max>=7) {
        __cpuid_count(7,0,a,b,c,d);
        flag(b,3,"bmi1"); flag(b,8,"bmi2"); flag(b,18,"rdseed");
        if(avx) flag(b,5,"avx2");
    }
    if(ext>=0x80000004) {
        for(unsigned i=0;i<3;i++) {
            __cpuid(0x80000002+i,a,b,c,d);
            unsigned part[]={a,b,c,d};
            memcpy(model+16*i,part,16);
        }
    }
    return 1;
}

// CPU topology is fixed at boot. Build a single read-only snapshot.
const char *SmpInfo(void) {
    static char text[SMP_LIMIT*512];
    if(!text[0]) {
        size_t used=0;
        for(unsigned i=0;i<SmpCount();i++) {
            int n=snprintf(text+used,sizeof text-used,
                "processor\t: %u\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\n"
                "model name\t: %s\nstepping\t: %u\napicid\t\t: %u\nflags\t\t:%s\n\n",
                i,vendor,family,modelId,model[0]?model:vendor,stepping,SmpApicId(i),features);
            if(n<=0 || (size_t)n>=sizeof text-used) break;
            used+=n;
        }
    }
    return text;
}
