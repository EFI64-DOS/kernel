// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "thread.h"

static inline __attribute__((always_inline)) uintptr_t ArchStackPointer(void) {
    uintptr_t sp;
    __asm__ volatile("mov %%rsp,%0":"=r"(sp));
    return sp;
}
uint64_t *ArchInitStack(uint8_t *top, ThreadEntryFn entry, void *arg);
extern void SwitchContext(uint64_t **oldRsp, uint64_t *newRsp);

typedef struct {
    uint64_t rbx, rbp, rdi, rsi, r12, r13, r14, r15, rsp, rip;
} Emu2JmpBuf;

extern int Emu2SetJmp(Emu2JmpBuf *env);
extern __attribute__((noreturn)) void Emu2LongJmp(Emu2JmpBuf *env, int val);
