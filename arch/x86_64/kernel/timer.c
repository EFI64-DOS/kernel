// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <asm/timer.h>
#include <cpuid.h>
#include "font.h"

static uint64_t cpuFrequency(void) {
    unsigned a, b, c, d;
    __cpuid(0, a, b, c, d);
    if (a >= 0x15) {
        __cpuid_count(0x15, 0, a, b, c, d);
        if (a && b && c) return (uint64_t)c * b / a;
    }
    // Some virtual machines publish the TSC frequency in kHz.
    __cpuid(1, a, b, c, d);
    if (c & (1u << 31)) {
        __cpuid(0x40000000, a, b, c, d);
        if (a >= 0x40000010 && a < 0x40000100) {
            __cpuid(0x40000010, a, b, c, d);
            return (uint64_t)a * 1000;
        }
    }
    return 0;
}

uint64_t ArchTimerFrequency(void) {
    uint64_t frequency = cpuFrequency();
    if (frequency < 1000000 || frequency > 10000000000ULL) frequency = PitCalibrateTsc();
    if (frequency < 1000000 || frequency > 10000000000ULL) {
        // Preserve the kernel's old estimate on machines without a usable timer.
        frequency = 1000000000ULL;
        kprintf("Warning: TSC calibration unavailable, using 1 GHz estimate.\n");
    }
    return frequency;
}

// Read the RTC as UTC without changing the firmware clock. ClockInit runs
// before IRQ workers start. Reject unstable snapshots and invalid BCD.
static unsigned cmos(unsigned char index) {
    unsigned char value;
    __asm__ volatile("outb %0,$0x70" :: "a"(index));
    __asm__ volatile("inb $0x71,%0" : "=a"(value));
    return value;
}
static unsigned rtcField(unsigned raw,unsigned binary) {
    if (binary) return raw;
    if ((raw&15)>9 || (raw>>4)>9) return 255;
    return (raw>>4)*10+(raw&15);
}
uint64_t ArchRtcSeconds(void) {
    static const unsigned char days[]={31,28,31,30,31,30,31,31,30,31,30,31};
    for (unsigned i=0;i<10000;i++) {
        if (cmos(10)&128) continue;
        unsigned mode=cmos(11),binary=mode&4;
        unsigned s=cmos(0),min=rtcField(cmos(2),binary),hour=cmos(4);
        unsigned d=rtcField(cmos(7),binary),m=rtcField(cmos(8),binary);
        unsigned y=rtcField(cmos(9),binary);
        if ((cmos(10)&128) || s!=cmos(0)) continue;
        s=rtcField(s,binary);
        unsigned h=rtcField(hour&127,binary);
        if (!(mode&2)) {
            if (!h || h>12) return 0;
            h=h%12+(hour&128 ? 12 : 0);
        }
        if (s>=60 || min>=60 || h>=24 || y>99 || !m || m>12 ||
            !d || d>days[m-1]+(m==2 && !(y%4))) return 0;
        // Years 2000 through 2099, including leap day in 2000.
        unsigned n=10957+365*y+(y+3)/4+d-1;
        for (unsigned j=1;j<m;j++) n+=days[j-1]+(j==2 && !(y%4));
        return ((uint64_t)n*24+h)*3600+min*60+s;
    }
    return 0;
}
