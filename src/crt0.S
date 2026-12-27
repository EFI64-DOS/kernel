.text
.global KernelMain
.extern ConsoleInit
.extern HeapInit
.extern KbdInit
.extern ExceptionInstall
.extern KernelShell
.extern _exit
.global Emu2SetJmp
.global Emu2LongJmp
.global SwitchContext

SwitchContext:
    pushq %rbx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq  %rsp, (%rcx)      # Save current thread's RSP into *oldRsp
    movq  %rdx, %rsp        # Load next thread's RSP

    popq  %r15
    popq  %r14
    popq  %r13
    popq  %r12
    popq  %rsi
    popq  %rdi
    popq  %rbp
    popq  %rbx
    ret                     # Jumps to next thread's saved RIP!

Emu2SetJmp:
    movq %rbx, 0x00(%rcx)
    movq %rbp, 0x08(%rcx)
    movq %rdi, 0x10(%rcx)
    movq %rsi, 0x18(%rcx)
    movq %r12, 0x20(%rcx)
    movq %r13, 0x28(%rcx)
    movq %r14, 0x30(%rcx)
    movq %r15, 0x38(%rcx)
    leaq 8(%rsp), %rax
    movq %rax, 0x40(%rcx)
    movq (%rsp), %rax
    movq %rax, 0x48(%rcx)
    xorl %eax, %eax
    ret

Emu2LongJmp:
    movl %edx, %eax
    testl %eax, %eax
    jnz  1f
    incl %eax
1:
    movq 0x00(%rcx), %rbx
    movq 0x08(%rcx), %rbp
    movq 0x10(%rcx), %rdi
    movq 0x18(%rcx), %rsi
    movq 0x20(%rcx), %r12
    movq 0x28(%rcx), %r13
    movq 0x30(%rcx), %r14
    movq 0x38(%rcx), %r15
    movq 0x40(%rcx), %rsp
    jmpq *0x48(%rcx)

KernelMain:
    pushq %rbp
    movq  %rsp, %rbp
    pushq %r12
    subq  $0x28, %rsp          # 32 bytes MS x64 shadow space + 8 bytes alignment
    movq  %rcx, %r12           # Save BootInfo*

    movq  %r12, %rcx
    call  ConsoleInit

    movq  %r12, %rcx
    call  HeapInit

    movq  %r12, %rcx
    call  KbdInit

    call  ExceptionInstall

    movq  %r12, %rcx
    call  KernelShell

    movl  %eax, %ecx
    call  _exit

1:
    cli
    hlt
    jmp   1b

// RCX/RDX/R8 are argc, argv, OsApi or legacy service table. R9 points past the app stack.
.global EdosInvoke
EdosInvoke:
    movq 40(%rsp), %rax
    movq %rsp, %r10
    movq %r9, %rsp
    andq $-16, %rsp
    subq $560, %rsp
    movq %r10, 32(%rsp)
    fxsave64 48(%rsp)
    fninit
    movl $0x1f80, 40(%rsp)
    ldmxcsr 40(%rsp)
    call *%rax
    fxrstor64 48(%rsp)
    movq 32(%rsp), %rsp
    ret
