#include "user.h"
#include <asm/smp.h>
#include "tty.h"
#include "proc.h"
#include "thread.h"
#include <stddef.h>
#include <stdint.h>

#include "font.h"
#include "keyboard.h"
#include "os_api.h"

extern volatile BOOLEAN gInEmu2;
extern void exit(int status);
extern uint8_t __ImageBase;

#pragma pack(push, 1)
typedef struct {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
} X64IdtGate;

typedef struct {
    uint16_t limit;
    uint64_t base;
} X64Idtr;
#pragma pack(pop)

_Static_assert(sizeof(X64IdtGate) == 16, "IDT gate must be 16 bytes");
_Static_assert(sizeof(X64Idtr) == 10 && offsetof(X64Idtr, base) == 2,
               "LIDT reads the base immediately after the limit");

static X64IdtGate gIdt[256] __attribute__((aligned(16)));
static uint16_t gKernelCodeSelector;

#define DECLARE_EXCEPTION(n) extern void x64_exception_##n(void)
DECLARE_EXCEPTION(0);  DECLARE_EXCEPTION(1);  DECLARE_EXCEPTION(2);  DECLARE_EXCEPTION(3);
DECLARE_EXCEPTION(4);  DECLARE_EXCEPTION(5);  DECLARE_EXCEPTION(6);  DECLARE_EXCEPTION(7);
DECLARE_EXCEPTION(8);  DECLARE_EXCEPTION(9);  DECLARE_EXCEPTION(10); DECLARE_EXCEPTION(11);
DECLARE_EXCEPTION(12); DECLARE_EXCEPTION(13); DECLARE_EXCEPTION(14); DECLARE_EXCEPTION(15);
DECLARE_EXCEPTION(16); DECLARE_EXCEPTION(17); DECLARE_EXCEPTION(18); DECLARE_EXCEPTION(19);
DECLARE_EXCEPTION(20); DECLARE_EXCEPTION(21); DECLARE_EXCEPTION(22); DECLARE_EXCEPTION(23);
DECLARE_EXCEPTION(24); DECLARE_EXCEPTION(25); DECLARE_EXCEPTION(26); DECLARE_EXCEPTION(27);
DECLARE_EXCEPTION(28); DECLARE_EXCEPTION(29); DECLARE_EXCEPTION(30); DECLARE_EXCEPTION(31);
DECLARE_EXCEPTION(32); DECLARE_EXCEPTION(240);
extern void x64_exception_unexpected(void);

static void set_gate(unsigned vector, void (*handler)(void))
{
    uint64_t address = (uint64_t)(uintptr_t)handler;
    gIdt[vector].offset_low = (uint16_t)address;
    gIdt[vector].selector = gKernelCodeSelector;
    gIdt[vector].ist = 0;
    gIdt[vector].attributes = vector==3 ? 0xEE : 0x8E; // Allow user INT3 only.
    gIdt[vector].offset_middle = (uint16_t)(address >> 16);
    gIdt[vector].offset_high = (uint32_t)(address >> 32);
    gIdt[vector].reserved = 0;
}

void ExceptionInstall(void)
{
    static void (*const handlers[32])(void) = {
        x64_exception_0, x64_exception_1, x64_exception_2, x64_exception_3,
        x64_exception_4, x64_exception_5, x64_exception_6, x64_exception_7,
        x64_exception_8, x64_exception_9, x64_exception_10, x64_exception_11,
        x64_exception_12, x64_exception_13, x64_exception_14, x64_exception_15,
        x64_exception_16, x64_exception_17, x64_exception_18, x64_exception_19,
        x64_exception_20, x64_exception_21, x64_exception_22, x64_exception_23,
        x64_exception_24, x64_exception_25, x64_exception_26, x64_exception_27,
        x64_exception_28, x64_exception_29, x64_exception_30, x64_exception_31
    };
    __asm__ __volatile__("mov %%cs, %0" : "=r"(gKernelCodeSelector));
    for (unsigned i = 0; i < 256; ++i)
        set_gate(i, i < 32 ? handlers[i] : x64_exception_unexpected);
    set_gate(240,x64_exception_240);
    set_gate(32, x64_exception_32);
    X64Idtr idtr = { (uint16_t)(sizeof(gIdt) - 1), (uint64_t)(uintptr_t)gIdt };
    __asm__ __volatile__("lidt %0" : : "m"(idtr) : "memory");
}

static void draw_bsod_line(unsigned row, const char *text)
{
    unsigned col = 0;
    while (col < 80 && text[col]) {
        ConsoleDrawVgaCell(col, row, (uint8_t)text[col], 0x1F);
        ++col;
    }
    while (col < 80) ConsoleDrawVgaCell(col++, row, ' ', 0x1F);
}

static void show_bsod(const char *title, unsigned code, uint64_t address, uint64_t rva)
{
    char line[80];
    for (unsigned y = 0; y < 25; ++y) draw_bsod_line(y, "");
    draw_bsod_line(3, "EFI64-DOS SYSTEM ERROR");
    draw_bsod_line(5, title);
    const char hex[] = "0123456789ABCDEF";
    const char prefix[] = "Exception: 0x";
    unsigned p = 0;
    while (prefix[p]) { line[p] = prefix[p]; ++p; }
    for (int shift = 28; shift >= 0; shift -= 4) line[p++] = hex[(code >> shift) & 15];
    line[p] = 0;
    draw_bsod_line(7, line);
    p = 0;
    const char rip[] = "Address: 0x";
    while (rip[p]) { line[p] = rip[p]; ++p; }
    for (int shift = 60; shift >= 0; shift -= 4) line[p++] = hex[(address >> shift) & 15];
    line[p] = 0;
    draw_bsod_line(8, line);
    p = 0;
    const char rvaC[] = "RVA: 0x";
    while (rvaC[p]) { line[p] = rip[p]; ++p; }
    for (int shift = 60; shift >= 0; shift -= 4) line[p++] = hex[(rva >> shift) & 15];
    line[p] = 0;
    draw_bsod_line(9, line);
    draw_bsod_line(11, "Press any key to return to the command prompt.");
}

static void wait_for_key(void)
{
    CHAR8 key;
    while (!KbdTryGetChar(&key)) __asm__ __volatile__("pause");
}

void X64ExceptionDispatch(uint64_t vector, uint64_t *frame,const void *fx)
{
    unsigned sampled;
    if (SmpInterrupt(vector,frame,fx,&sampled)) return;
    if (vector == 32) {
        KbdTimerInterrupt();
        ThreadSamplePeers(sampled);
        ProcTick((frame[2] & 3) == 3,sampled);
        TtyTick();
        // Preempt only user frames. The exception stub saved all GPRs,
        // FP state and the IRET frame on this thread's private stack.
        if ((frame[2] & 3) == 3) {
            __asm__ volatile("sti" ::: "memory");
            ThreadUserTick(frame,(void *)fx);
            UserTimer(frame,fx);
            __asm__ volatile("cli" ::: "memory");
            ThreadParallel();
        }
        return;
    }
    uint64_t rip = frame[1]; // normalized vector, error code, RIP, CS, RFLAGS
    uint64_t rva = rip - (uint64_t)(uintptr_t)&__ImageBase;
    uint64_t cr2 = 0;
    if (vector == 14) __asm__ __volatile__("mov %%cr2, %0" : "=r"(cr2));
    if ((frame[2] & 3) == 3 && (vector != 14 || (frame[0] & 4)))
        return UserException(frame,fx,cr2);
    show_bsod(vector == 14 ? "Kernel page fault" : "Unhandled x64 processor exception",
              (unsigned)vector, vector == 14 ? cr2 : rip, rva);
    wait_for_key();

    if (gInEmu2) {
        // exit() long-jumps to the shell, bypassing IRET's restoration of IF.
        if (frame[3] & 0x200) __asm__ volatile("sti" : : : "memory");
        exit(0x80 | (int)(vector & 0x7F));
    }
    if (vector == 1 || vector == 3 || vector == 4 || vector == 5) return;
    for (;;) __asm__ __volatile__("cli; hlt");
}

void KernelMemoryAllocationFailure(size_t requested)
{
    (void)requested;
    show_bsod("Kernel heap allocation failed", 0x4D454D, 0, 0);
    wait_for_key();
    if (gInEmu2) exit(0x80 | 12);
}
