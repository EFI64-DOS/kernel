// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <asm/context.h>

extern void ThreadStart(void);

uint64_t *ArchInitStack(uint8_t *top, ThreadEntryFn entry, void *arg) {
    // ThreadStart calls C with a 16-byte aligned stack and shadow space.
    uint64_t *sp = (uint64_t *)((((uintptr_t)top) & ~(uintptr_t)15) - 32);

    // Build initial stack frame matching SwitchContext's pop order:
    *(--sp) = (uint64_t)(uintptr_t)ThreadStart; // Return address for `ret`
    *(--sp) = 0;                                     // rbx
    *(--sp) = 0;                                     // rbp
    *(--sp) = 0;                                     // rdi
    *(--sp) = 0;                                     // rsi
    *(--sp) = (uint64_t)(uintptr_t)entry;            // r12 -> ThreadStart passes fn
    *(--sp) = (uint64_t)(uintptr_t)arg;              // r13 -> ThreadStart passes arg
    *(--sp) = 0;                                     // r14
    *(--sp) = 0;                                     // r15

    // Initial FXSAVE area plus the 8-byte alignment slot in SwitchContext.
    sp -= 65;
    __asm__ volatile("fxsave64 (%0)"::"r"(sp):"memory");

    return sp;
}
