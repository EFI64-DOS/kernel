// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <asm/entry.h>
#include "user.h"
#include <string.h>

void ArchBuildGates(unsigned char *code, int last) {
    // Return from _start: mov r10d,eax; xor eax,eax; syscall; ud2
    memcpy(code, "\x41\x89\xc2\x31\xc0\x0f\x05\x0f\x0b", 9);
    for (int i = 1; i <= last; ++i) {
        unsigned char *stub = code + ARCH_GATE_SIZE * i;
        // mov r10,rcx; mov eax,imm32; syscall; ret
        memcpy(stub, "\x49\x89\xca\xb8\0\0\0\0\x0f\x05\xc3", 11);
        stub[4] = i;
    }
}

// The interrupt dispatcher passes a pointer to the error-code slot.
int ArchSignalStackValid(uint64_t root, const uint64_t *frame) {
    return VmmUserRange(root,frame[4]-64,64,1);
}

void ArchSaveSignal(SignalFrame *save, uint64_t *frame, const void *fx, uintptr_t entry) {
    memcpy(save->fx,fx,sizeof save->fx);
    memcpy(save->frame,frame-16,sizeof save->frame);
    frame[1]=entry;
    frame[3]&=~0x500ull;
}

void ArchDeliverSignal(uint64_t root, uint64_t *frame, uintptr_t entry) {
    uintptr_t sp = frame[4] - sizeof(uint64_t);
    if (!VmmUserRange(root,sp,sizeof(uint64_t),1)) {
        UserFault(14, 6, frame[1], sp);
        return;
    }
    // MS x64 has no red zone. Never restore a kernel context from this stack.
    memcpy((void *)sp,&frame[1],sizeof(uint64_t));
    frame[4] = sp;
    frame[1] = entry;
}
