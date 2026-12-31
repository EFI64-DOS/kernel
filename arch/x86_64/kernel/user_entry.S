#include "../include/asm/vector.h"
.text
.globl UserLoadGdt
UserLoadGdt:
    lgdt (%rcx)
    pushq $8
    leaq 1f(%rip), %rax
    pushq %rax
    lretq
1:  movw $0x10, %ax
    movw %ax, %ss
    movw %ax, %ds
    movw %ax, %es
    movw $0x28, %ax
    ltr %ax
    ret

# UserEnter(argc, argv, api, userRsp, rip). The first field of activeUser
# holds the continuation on the calling thread's supervisor stack.
.globl UserEnter
UserEnter:
    movq 40(%rsp), %rax
    pushfq
    cli
    pushq %rbx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $512, %rsp
    fxsave64 (%rsp)
    movq activeUser(%rip), %r10
    movq %rsp, (%r10)
    # A fork child starts with a validated copy of the parent's syscall frame.
    cmpl $-1, %ecx
    jne freshImage
    movw $0x1b, %ax
    movw %ax, %ds
    movw %ax, %es
    movq syscallTop(%rip), %rsp
    subq $(ARCH_VECTOR_SIZE+32+ARCH_SYSCALL_BYTES), %rsp
    xor %eax, %eax
    jmp syscallReturn
freshImage:
    cmpl $0,cpuAvx(%rip)
    je 2f
    vzeroupper
2:
    pushq $0x1b
    pushq %r9
    pushq $0x202
    pushq $0x23
    pushq %rax
    movw $0x1b, %ax
    movw %ax, %ds
    movw %ax, %es
    fxrstor64 cleanFx(%rip)
    xor %eax,%eax
    xor %ebx,%ebx
    xor %ebp,%ebp
    xor %edi,%edi
    xor %esi,%esi
    xor %r9d,%r9d
    xor %r10d,%r10d
    xor %r11d,%r11d
    xor %r12d,%r12d
    xor %r13d,%r13d
    xor %r14d,%r14d
    xor %r15d,%r15d
    iretq

.globl UserLeave
UserLeave:
    cli
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl %ecx, %eax
    movq activeUser(%rip), %r10
    movq (%r10), %rsp
    fxrstor64 (%rsp)
    addq $512, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rbx
    popfq
    ret

# SYSCALL leaves RSP unchanged. No access through the user stack, even
# temporarily. Interrupts stay masked until all scratch state is private.
.globl UserSyscall
UserSyscall:
    movq %rsp, savedUserRsp(%rip)
    movq syscallTop(%rip), %rsp
    pushq savedUserRsp(%rip)
    pushq %rcx
    # Frame copied by fork: vector state, ArchSyscallFrame.
    pushq %rbx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    pushq %rdx
    pushq %r10
    pushq %r8
    pushq %r9
    pushq $0
    pushq %r11
    subq $(ARCH_VECTOR_SIZE+32), %rsp
    save_vector %rsp,32
    fxrstor64 cleanFx(%rip)
    movq %rcx, %r11
    # Both return addresses must be canonical and in the user PML4 slot.
    shrq $39, %r11
    cmpq $128, %r11
    jne badReturn
    movq (ARCH_VECTOR_SIZE+32+ARCH_SYSCALL_BYTES-8)(%rsp), %r11
    shrq $39, %r11
    cmpq $128, %r11
    jne badReturn
    leaq (ARCH_VECTOR_SIZE+32)(%rsp), %rdx
    movq %rax, %rcx
    call syscall_dispatch
    cli
syscallReturn:
    load_vector %rsp,32
    addq $(ARCH_VECTOR_SIZE+32), %rsp
    popq %r11
    addq $8,%rsp
    popq %r9
    popq %r8
    popq %r10
    popq %rdx
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rbx
    popq %rcx
    # Keep arithmetic flags and DF, never restore privileged flags.
    andl $0xcd5,%r11d
    orl $0x202,%r11d
    popq %rsp
    sysretq
badReturn:
    # Invalid return addresses bypass syscall_dispatch. Recall peers before exit.
    call SmpStop
    movl $141, %ecx
    jmp UserLeave

.data
.p2align 4
cleanFx:
    .short 0x37f
    .zero 22
    .long 0x1f80
    .zero 484
savedUserRsp:
    .quad 0
