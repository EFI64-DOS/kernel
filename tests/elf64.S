// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Run with one argument "hello" and a malformed ELF at /bin/badelf.
.globl _start
.text
_start:
    mov $1,%ebx
    test %rdx,%rdx
    jnz fail
    test $15,%rsp
    jnz fail
    cmpq $2,(%rsp)
    jne fail
    mov 16(%rsp),%rax
    cmpl $0x6c6c6568,(%rax)
    jne fail
    lea message(%rip),%rax
    cmp %rax,pointer(%rip)
    jne fail
    cmpq $0,result(%rip)
    jne fail
    inc %ebx
    mov $9999,%eax
    syscall
    cmp $-38,%rax
    jne fail
    mov $1,%eax
    mov $1,%edi
    movabs $0xffff800000000000,%rsi
    mov $1,%edx
    syscall
    cmp $-14,%rax
    jne fail
    inc %ebx
    mov $9,%eax
    xor %edi,%edi
    mov $4096,%esi
    mov $3,%edx
    mov $34,%r10d
    mov $-1,%r8
    xor %r9d,%r9d
    syscall
    test %rax,%rax
    js fail
    mov %rax,%rdi
    movq $123,(%rdi)
    mov $11,%eax
    syscall
    test %rax,%rax
    jne fail
    inc %ebx
    mov $57,%eax
    syscall
    test %rax,%rax
    js fail
    jz child
    mov %rax,%rdi
    lea result(%rip),%rsi
    xor %edx,%edx
    xor %r10d,%r10d
    mov $61,%eax
    syscall
    cmp %rdi,%rax
    jne fail
    cmpl $1792,result(%rip)
    jne fail
    inc %ebx
    lea invalid(%rip),%rdi
    lea 8(%rsp),%rsi
    xor %edx,%edx
    mov $59,%eax
    syscall
    cmp $-8,%rax
    jne fail
    mov pointer(%rip),%rsi
    mov $1,%edi
    mov $1,%eax
    mov $length,%edx
    syscall
    xor %edi,%edi
    jmp exit
child:
    mov $7,%edi
    jmp exit
fail:
    mov %ebx,%edi
exit:
    mov $60,%eax
    syscall
    ud2
.section .rodata
message: .ascii "ELF64 PASS\n"
.set length,.-message
invalid: .asciz "/bin/badelf"
.data
pointer: .quad message
.bss
result: .skip 8
