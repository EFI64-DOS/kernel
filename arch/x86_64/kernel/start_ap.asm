; SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
; SIPI starts in real mode at CS:0. The BSP supplies the identity CR3,
; temporary GDTR, far jump, stack and 64-bit entry in the same low page.
section .rdata align=16
global ApStart, ApLong, ApEnd
bits 16
ApStart:
    cli
    cld
    mov ax,cs
    mov ds,ax
    lgdt [0x108]
    mov eax,0x620
    mov cr4,eax
    mov eax,[0x100]
    mov cr3,eax
    mov ecx,0xc0000080
    rdmsr
    or eax,[0x104]
    wrmsr
    mov eax,0x80010033
    mov cr0,eax
    jmp dword far [0x110]
bits 64
ApLong:
    mov ax,0x10
    mov ds,ax
    mov es,ax
    mov ss,ax
    mov rsp,[rel ApStart+0x118]
    mov rcx,[rel ApStart+0x128]
    sub rsp,32
    call [rel ApStart+0x120]
    ud2
ApEnd:
