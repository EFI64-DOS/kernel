#include "../include/asm/vector.h"
.text

.extern X64ExceptionDispatch

.macro EXCEPTION_NOERR n
.global x64_exception_\n
x64_exception_\n:
    pushq $0
    pushq $\n
    jmp x64_exception_common
.endm

.macro EXCEPTION_ERR n
.global x64_exception_\n
x64_exception_\n:
    pushq $\n
    jmp x64_exception_common
.endm

EXCEPTION_NOERR 0
EXCEPTION_NOERR 1
EXCEPTION_NOERR 2
EXCEPTION_NOERR 3
EXCEPTION_NOERR 4
EXCEPTION_NOERR 5
EXCEPTION_NOERR 6
EXCEPTION_NOERR 7
EXCEPTION_ERR   8
EXCEPTION_NOERR 9
EXCEPTION_ERR   10
EXCEPTION_ERR   11
EXCEPTION_ERR   12
EXCEPTION_ERR   13
EXCEPTION_ERR   14
EXCEPTION_NOERR 15
EXCEPTION_NOERR 16
EXCEPTION_ERR   17
EXCEPTION_NOERR 18
EXCEPTION_NOERR 19
EXCEPTION_NOERR 20
EXCEPTION_ERR   21
EXCEPTION_NOERR 22
EXCEPTION_NOERR 23
EXCEPTION_NOERR 24
EXCEPTION_NOERR 25
EXCEPTION_NOERR 26
EXCEPTION_NOERR 27
EXCEPTION_NOERR 28
EXCEPTION_ERR   29
EXCEPTION_ERR   30
EXCEPTION_NOERR 31
EXCEPTION_NOERR 32

.global x64_exception_unexpected
x64_exception_unexpected:
    pushq $0
    pushq $255
    jmp x64_exception_common

x64_exception_common:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rsp, %r12
    andq $-16, %rsp
    subq $(ARCH_VECTOR_SIZE+32), %rsp
    save_vector %rsp,32       # leave MS x64 shadow space for the call
    movq 120(%r12), %rcx      # vector
    leaq 128(%r12), %rdx      # error code, RIP, CS, RFLAGS
    cld
    leaq 32(%rsp),%r8
    call X64ExceptionDispatch
    load_vector %rsp,32
    movq %r12, %rsp

    jmp restoreException
# Only a kernel-owned snapshot of an interrupted Ring 3 frame reaches here.
.global UserRestoreSignal
UserRestoreSignal:
    cli
    load_vector %rcx,0
    leaq ARCH_VECTOR_SIZE(%rcx),%rsp
restoreException:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp            # normalized vector and error code
    iretq

EXCEPTION_NOERR 240
# Re-execute SYSCALL on the scheduler CPU. No kernel work is performed
# here and no memory is accessed through the incoming user stack.
.global ApSyscall
ApSyscall:
    swapgs
    movq %rsp,%gs:8
    movq %gs:0,%rsp
    pushq $0x1b
    pushq %gs:8
    swapgs
    pushq $0x202
    pushq $0x23
    subq $2,%rcx
    pushq %rcx
    pushq $0
    pushq $241
    jmp x64_exception_common

.global ApIdle
ApIdle:
    movq %rcx,%rsp
    movq %rdx,%rcx
    subq $32,%rsp
    call ApWait
    ud2
