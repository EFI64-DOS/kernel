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
