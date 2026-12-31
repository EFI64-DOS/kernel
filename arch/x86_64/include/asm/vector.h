// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
// FXSAVE legacy area followed by the high halves of YMM0..15. Only
// x87/SSE/AVX are enabled in XCR0. The kernel itself uses baseline SSE2.
#define ARCH_VECTOR_SIZE 768
#define ARCH_SYSCALL_BYTES 128
#ifdef __ASSEMBLER__
.macro save_vector base, offset
    fxsave64 \offset(\base)
    cmpl $0, cpuAvx(%rip)
    je 9f
    .irp reg,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    vextractf128 $1,%ymm\reg,(\offset+512+16*\reg)(\base)
    .endr
    vzeroupper
9:
.endm

.macro load_vector base, offset
    fxrstor64 \offset(\base)
    cmpl $0, cpuAvx(%rip)
    je 9f
    .irp reg,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    vinsertf128 $1,(\offset+512+16*\reg)(\base),%ymm\reg,%ymm\reg
    .endr
9:
.endm
#endif
