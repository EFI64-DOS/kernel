// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Parallel user execution. Only the BSP runs kernel services. Before touching
// mappings, signals, the run queue or user pointers it recalls all workers
// and waits for them to switch to the kernel CR3. No remote TLB entries survive.
#include <asm/smp.h>
#include <asm/cpu.h>
#include <asm/entry.h>
#include <cpuid.h>
#include <string.h>
#include "clock.h"
#include "vmm.h"
#include "fs.h"

extern unsigned char ApStart[],ApLong[],ApEnd[];
extern void ApSegments(unsigned,uintptr_t,uintptr_t);
extern void ApTls(uint64_t,uint64_t);
typedef struct {
    // ApSyscall accesses these two fields through MSR_KERNEL_GS_BASE.
    uintptr_t top, savedRsp;
    int online,phase;
    unsigned destination;
    SignalFrame context;
    uint64_t *owner,root,fs,gs,*faultAddress;
    void *ownerFx;
} Worker;
_Static_assert(offsetof(Worker,savedRsp)==8,"AP syscall scratch");
extern _Noreturn void ApIdle(uintptr_t,Worker *);
static Worker workers[SMP_LIMIT];
static _Alignas(16) unsigned char stacks[SMP_LIMIT-1][32768];
static unsigned char idtr[10];
static volatile uint32_t *lapic;
static unsigned count=1,configured=1;
enum { IDLE, OFFER, RUN };

static void ipi(unsigned destination,unsigned command) {
    while(lapic[0x300/4]&4096) ArchRelax();
    lapic[0x310/4]=destination<<24;
    lapic[0x300/4]=command;
}
static void delay(unsigned ms) {
    unsigned start=ClockUptimeMs();
    while(ClockUptimeMs()-start<ms) ArchRelax();
}

_Noreturn void ApWait(Worker *w) {
    for(;;) {
        int offer=OFFER;
        if(__atomic_compare_exchange_n(&w->phase,&offer,RUN,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            VmmSwitch(w->root);
            ApTls(w->fs,w->gs);
            UserRestoreSignal(&w->context);
        }
        __asm__ volatile("sti; hlt; cli" ::: "memory");
    }
}

static _Noreturn void secondary(Worker *w) {
    unsigned cpu=w-workers;
    ApSegments(cpu,w->top,(uintptr_t)w);
    if(!CpuFeaturesInit(cpu)) ArchHalt();
    __asm__ volatile("lidt %0"::"m"(idtr));
    lapic[0xf0/4]=0x1ff;
    __atomic_store_n(&w->online,1,__ATOMIC_RELEASE);
    ApIdle(w->top,w);
}

// Validate firmware table lengths before following ACPI physical pointers.
static int checksum(const unsigned char *p,unsigned length) {
    if(!VmmIdentityRange((uintptr_t)p,length)) return 0;
    unsigned char sum=0;
    while(length--) sum+=*p++;
    return sum==0;
}
static unsigned tableSize(const unsigned char *p,const char *signature) {
    if(!p || !VmmIdentityRange((uintptr_t)p,36) || memcmp(p,signature,4)) return 0;
    unsigned size;
    memcpy(&size,p+4,4);
    return size>=36 && size<=1048576 && checksum(p,size)?size:0;
}
static int processors(const unsigned char *rsdp,unsigned bsp,unsigned char ids[256]) {
    if(!rsdp || !checksum(rsdp,20) || memcmp(rsdp,"RSD PTR ",8)) return -1;
    int extended=rsdp[15]>=2 && checksum(rsdp,36);
    unsigned stride=extended?8:4;
    uintptr_t address=0;
    memcpy(&address,rsdp+(extended?24:16),stride);
    const unsigned char *rootTable=(void *)address;
    unsigned size=tableSize(rootTable,extended?"XSDT":"RSDT");
    for(unsigned off=36;off+stride<=size;off+=stride) {
        memcpy(&address,rootTable+off,stride);
        const unsigned char *madt=(void *)address;
        unsigned end=tableSize(madt,"APIC");
        if(end<44) continue;
        unsigned n=0;
        for(unsigned i=44;i+2<=end;) {
            unsigned len=madt[i+1];
            if(len<2 || i+len>end) return -1;
            unsigned id=255,flags=0;
            if(!madt[i] && len>=8) {
                id=madt[i+3];
                memcpy(&flags,madt+i+4,4);
            } else if(madt[i]==9 && len>=16) {
                memcpy(&id,madt+i+4,4);
                memcpy(&flags,madt+i+8,4);
            }
            if((flags&1) && id<255 && id!=bsp) {
                unsigned k=0;
                while(k<n && ids[k]!=id) k++;
                if(k==n) ids[n++]=id;
            }
            i+=len;
        }
        return n;
    }
    return -1;
}

// Legacy firmware may leave the RSDP in the EBDA or BIOS ROM area.
static const unsigned char *scan(uintptr_t base,unsigned bytes) {
    if(!VmmIdentityRange(base,bytes)) return NULL;
    for(uintptr_t p=base;p+20<=base+bytes;p+=16)
        if(!memcmp((void *)p,"RSD PTR ",8) && checksum((void *)p,20)) return (void *)p;
    return NULL;
}

void SmpInit(const BootInfo *info) {
    unsigned a,b,c,d;
    CpuFeaturesInit(0);
    __cpuid(1,a,b,c,d);
    workers[0].destination=b>>24;
    if(!(d&(1u<<9))) return;
    const unsigned char *rsdp=info->AcpiRsdp;
    if(!rsdp && !info->MemoryMap.Map) {
        if(VmmIdentityRange(0x40e,2)) {
            uintptr_t ebda=(uintptr_t)*(volatile uint16_t *)0x40e<<4;
            if(ebda>=0x80000 && ebda<=0x9fc00) rsdp=scan(ebda,1024);
        }
        if(!rsdp) rsdp=scan(0xe0000,0x20000);
    }
    unsigned char ids[256];
    int peers=processors(rsdp,b>>24,ids);
    if(peers<0) {
        if(!(c&(1u<<31)) || b>>24 || ((b>>16)&255)<2) return;
        peers=((b>>16)&255)-1;
        __cpuid(0x40000000,a,b,c,d);
        if(b!=0x54474354 || c!=0x43544743 || d!=0x47435447) return;
        for(int i=0;i<peers;i++) ids[i]=i+1;
    }
    configured=peers+1;
    if(!peers) return;
    __asm__ volatile("rdmsr":"=a"(a),"=d"(d):"c"(0x1b));
    if((a&0xc00)!=0x800 || d || VmmKernelRoot()>UINT32_MAX || !VmmKernelRoot()) return;
    lapic=(void *)(uintptr_t)(a&~4095u);
    if(!VmmIdentityRange((uintptr_t)lapic,4096)) return;
    uintptr_t page=0x8000;
    if(info->MemoryMap.Map) {
        const MemoryMapInfo *m=&info->MemoryMap;
        if(m->DescriptorSize<sizeof(EFI_MEMORY_DESCRIPTOR)) return;
        page=0;
        for(size_t i=0;i+m->DescriptorSize<=m->MapSize;i+=m->DescriptorSize) {
            EFI_MEMORY_DESCRIPTOR *e=(void *)((char *)m->Map+i);
            if(e->Type!=EfiConventionalMemory || e->PhysicalStart>=0xa0000) continue;
            uintptr_t candidate=e->PhysicalStart<0x8000?0x8000:e->PhysicalStart;
            if(candidate<e->PhysicalStart+4096*e->NumberOfPages) {page=candidate;break;}
        }
    }
    if(!page || !VmmIdentityRange(page,4096)) return;
    unsigned char *trampoline=(void *)page;
    memcpy(trampoline,ApStart,(uintptr_t)ApEnd-(uintptr_t)ApStart);
    uint64_t *boot=(void *)(trampoline+0x100);
    __asm__ volatile("rdmsr":"=a"(a),"=d"(d):"c"(0xc0000080));
    boot[0]=VmmKernelRoot()|((uint64_t)(0x101|(a&0x800))<<32);
    boot[1]=23|((page+0x130)<<16);
    boot[2]=(page+(uintptr_t)ApLong-(uintptr_t)ApStart)|(8ull<<32);
    boot[4]=(uintptr_t)secondary;
    boot[6]=0; boot[7]=0x00af9a000000ffff; boot[8]=0x00cf92000000ffff;
    __asm__ volatile("sidt %0":"=m"(idtr)::"memory");
    for(int i=0;i<peers && count<SMP_LIMIT;i++) {
        Worker *w=&workers[count];
        w->destination=ids[i];
        w->top=(uintptr_t)(stacks[count-1]+sizeof stacks[0]);
        boot[3]=w->top;
        boot[5]=(uintptr_t)w;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ipi(ids[i],0x4500);
        delay(10);
        ipi(ids[i],0x4600|(page>>12));
        delay(1);
        if(!__atomic_load_n(&w->online,__ATOMIC_ACQUIRE)) ipi(ids[i],0x4600|(page>>12));
        unsigned start=ClockUptimeMs();
        while(!__atomic_load_n(&w->online,__ATOMIC_ACQUIRE) && ClockUptimeMs()-start<200) ArchRelax();
        if(!__atomic_load_n(&w->online,__ATOMIC_ACQUIRE)) {
            // Never reuse a late processor's trampoline parameters.
            FsSerialPrintf("SMP: APIC %u failed to start\n",ids[i]);
            break;
        }
        count++;
    }
    FsSerialPrintf("SMP: %u of %u CPUs online\n",count,configured);
}

static unsigned dispatched;
void SmpRun(unsigned cpu,uint64_t cr3,uint64_t f,uint64_t g,uint64_t *frame,void *fx,uint64_t *fault) {
    Worker *w=&workers[cpu];
    dispatched|=1u<<cpu;
    w->faultAddress=fault;
    w->owner=frame;
    w->ownerFx=fx;
    w->root=cr3; w->fs=f; w->gs=g;
    memcpy(w->context.fx,fx,sizeof w->context.fx);
    memcpy(w->context.frame,frame-16,sizeof w->context.frame);
    __atomic_store_n(&w->phase,OFFER,__ATOMIC_RELEASE);
    ipi(w->destination,0x40f0);
}

// Recall all workers before waiting, so slow CPUs do not serialize IPIs.
unsigned SmpStop(void) {
    if(!dispatched) return 0;
    unsigned sampled=0;
    unsigned running=dispatched;
    dispatched=0;
    while(running) {
        unsigned cpu=__builtin_ctz(running);
        running&=running-1;
        Worker *w=&workers[cpu];
        int offer=OFFER;
        if(__atomic_compare_exchange_n(&w->phase,&offer,IDLE,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
            w->owner=NULL;
        else if(offer==RUN) {
            sampled|=1u<<cpu;
            ipi(w->destination,0x40f0);
        }
    }
    for(unsigned i=1;i<count;i++) {
        Worker *w=&workers[i];
        if(!w->owner) continue;
        while(__atomic_load_n(&w->phase,__ATOMIC_ACQUIRE)!=IDLE) ArchRelax();
        memcpy(w->ownerFx,w->context.fx,sizeof w->context.fx);
        memcpy(w->owner-16,w->context.frame,sizeof w->context.frame);
        w->owner=NULL;
    }
    return sampled;
}

int SmpInterrupt(unsigned vector,uint64_t *frame,const void *fx,unsigned *sampled) {
    uintptr_t offset=(uintptr_t)frame-(uintptr_t)stacks;
    if(offset>=sizeof stacks) {
        *sampled=SmpStop();
        return 0;
    }
    Worker *w=&workers[1+offset/sizeof stacks[0]];
    if(vector==240) lapic[0xb0/4]=0;
    if(!(frame[2]&3)) return 1;
    if(vector==14) __asm__ volatile("mov %%cr2,%0":"=r"(*w->faultAddress));
    memcpy(w->context.fx,fx,sizeof w->context.fx);
    memcpy(w->context.frame,frame-16,sizeof w->context.frame);
    VmmSwitch(VmmKernelRoot());
    __atomic_store_n(&w->phase,IDLE,__ATOMIC_RELEASE);
    ApIdle(w->top,w);
}

unsigned SmpMask(void) { return UINT32_MAX>>(32-count); }
unsigned SmpCount(void) { return count; }
unsigned SmpConfigured(void) { return configured; }
unsigned SmpApicId(unsigned cpu) { return workers[cpu].destination; }
