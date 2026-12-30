// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "dev.h"
#include <cpuid.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>

// Both nodes use hardware output. Never replace unavailable entropy with
// a timer or a deterministic PRNG. Bound the work per read for large buffers.
extern int VirtioRandom(void *,size_t);
int DevRandom(void *buf,size_t len) {
    unsigned a,b,c,d;
    if (!__get_cpuid(1,&a,&b,&c,&d) || !(c & (1u<<30))) {
        return VirtioRandom(buf,len);
    }
    if (len>4096) len=4096;
    size_t done=0;
    while (done<len) {
        uint64_t word;
        unsigned char ok;
        for (int i=0;i<10;i++) {
            __asm__ volatile("rdrand %0; setc %1" : "=&r"(word),"=qm"(ok) :: "cc");
            if (ok) break;
        }
        if (!ok) {
            if (done) return done;
            errno=EIO;
            return -1;
        }
        size_t n=len-done<sizeof word ? len-done : sizeof word;
        memcpy((char *)buf+done,&word,n);
        done+=n;
    }
    return done;
}
