// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>

#define ARCH_MACHINE "x86_64"
#define ARCH_PE_MACHINE 0x8664

static inline void ArchIrqEnable(void) {
    __asm__ volatile("sti" ::: "memory");
}
static inline uintptr_t ArchIrqSave(void) {
    uintptr_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void ArchIrqRestore(uintptr_t flags) {
    if (flags & 512) ArchIrqEnable();
}
static inline void ArchRelax(void) {
    __asm__ volatile("pause");
}
static inline _Noreturn void ArchHalt(void) {
    for (;;) __asm__ volatile("cli; hlt");
}
