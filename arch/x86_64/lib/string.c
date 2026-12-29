// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <stdint.h>
#include <string.h>

// ==========================================
// Override Newlib's SysV-ABI x86_64 assembly memcpy/memset/memmove/memcmp
// with native Microsoft x64 ABI C implementations!
// ==========================================
void *memcpy(void *dst, const void *src, size_t n) {
    void *result = dst;
    size_t words = n / 8;
    __asm__ volatile("cld; rep movsq" : "+D"(dst), "+S"(src), "+c"(words) :: "memory");
    n &= 7;
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) :: "memory");
    return result;
}

void *memset(void *dst, int c, size_t n) {
    void *result = dst;
    size_t words = n / 8;
    uint64_t value = (uint8_t)c * 0x0101010101010101ULL;
    __asm__ volatile("cld; rep stosq" : "+D"(dst), "+c"(words) : "a"(value) : "memory");
    n &= 7;
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(value) : "memory");
    return result;
}
