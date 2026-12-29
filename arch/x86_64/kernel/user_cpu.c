#include "user.h"
#include <stddef.h>

#pragma pack(push, 1)
typedef struct {
    uint32_t reserved;
    uint64_t rsp[3], reserved2, ist[7], reserved3;
    uint16_t reserved4, iomap;
} Tss;
typedef struct {
    uint16_t limit;
    uint64_t base;
} Gdtr;
#pragma pack(pop)
_Static_assert(sizeof(Tss) == 104 && offsetof(Tss, rsp) == 4, "x64 TSS layout");
static Tss tss;
static uint64_t gdt[] __attribute__((aligned(16))) = {0,
                                                      0x00af9a000000ffff,
                                                      0x00cf92000000ffff, // kernel CS 08, SS 10
                                                      0x00cff2000000ffff,
                                                      0x00affa000000ffff, // user SS 1b, CS 23
                                                      0,
                                                      0};
extern void UserLoadGdt(const Gdtr *);
extern void UserSyscall(void);
UserProcess *activeUser;
uintptr_t syscallTop;
int userEnabled;

static void wrmsr(unsigned id, uint64_t value) {
    __asm__ volatile("wrmsr" ::"c"(id), "a"((unsigned)value), "d"(value >> 32) : "memory");
}

void UserCpuInit(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x80000001));
    int nx = !!(edx & (1u << 20));
    VmmInit(nx);
    if (!(edx & (1u << 11)) || !VmmKernelRoot())
        return;
    uintptr_t base = (uintptr_t)&tss;
    tss.iomap = sizeof(tss);
    gdt[5] = (sizeof(tss) - 1) | ((base & 0xffffff) << 16) | (0x89ull << 40) | ((base & 0xff000000) << 32);
    gdt[6] = base >> 32;
    Gdtr gdtr = {sizeof(gdt) - 1, (uintptr_t)gdt};
    UserLoadGdt(&gdtr);
    __asm__ volatile("rdmsr" : "=a"(eax), "=d"(edx) : "c"(0xc0000080));
    wrmsr(0xc0000080, ((uint64_t)edx << 32) | eax | 1 | (nx ? 1 << 11 : 0));
    wrmsr(0xc0000081, (0x10ull << 48) | (8ull << 32));
    wrmsr(0xc0000082, (uintptr_t)UserSyscall);
    wrmsr(0xc0000084, 0x47700); // TF, IF, DF, IOPL, NT and AC
    userEnabled = 1;
}

// Single CPU. Scheduler and process binding call this with interrupts masked.
void UserLoadTls(void) {
    uint64_t fs=0,gs=0;
    if (activeUser) UserTls(&fs,&gs);
    wrmsr(0xc0000100,fs);
    wrmsr(0xc0000101,gs);
}

void UserActivate(ThreadSpace space) {
    activeUser = space.process;
    if (userEnabled) UserLoadTls();
    syscallTop = tss.rsp[0] = space.kernelStack;
    VmmSwitch(space.root);
}
