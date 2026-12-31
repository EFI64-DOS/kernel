// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <asm/vector.h>

enum { ARCH_GATE_SIZE = 16, ARCH_ENTRY_SPACE = 40 }; // return PC and shadow space
typedef struct {
    _Alignas(16) unsigned char fx[ARCH_VECTOR_SIZE];
    uint64_t frame[22]; // r15..rax, vector, error, RIP, CS, flags, RSP, SS
    uint32_t mask;
    int error;
} SignalFrame;
_Static_assert(sizeof(SignalFrame)%16==0,"signal frame alignment");
extern _Noreturn void UserRestoreSignal(SignalFrame *);

extern int UserEnter(int, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
extern _Noreturn void UserLeave(int);

void ArchBuildGates(unsigned char *code, int last);
int ArchSignalStackValid(uint64_t root, const uint64_t *frame);
void ArchSaveSignal(SignalFrame *save, uint64_t *frame, const void *fx, uintptr_t entry);
void ArchDeliverSignal(uint64_t root, uint64_t *frame, uintptr_t entry);
static inline int ArchUserWriteFault(unsigned vector, uint64_t error) {
    return vector == 14 && (error & 15) == 7;
}
static inline int ArchFaultSignal(unsigned vector) {
    return vector == 6 ? 4 : vector == 0 ? 8 : 11;
}

// Push order in UserSyscall, also copied on fork.
typedef struct {
    uintptr_t flags,pad,r9,r8,r10,rdx,r15,r14,r13,r12,rsi,rdi,rbp,rbx,rip,rsp;
} ArchSyscallFrame;
_Static_assert(sizeof(ArchSyscallFrame)==ARCH_SYSCALL_BYTES,"syscall frame");
