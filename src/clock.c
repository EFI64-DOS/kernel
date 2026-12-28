// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <cpuid.h>
#include <errno.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "os_api.h"
#include "clock.h"
#include "user.h"
#include "font.h"
#include "serial.h"
#include "thread.h"

#define NS_PER_SEC 1000000000ULL
#define PIT_HZ 1193182ULL
#define PIT_COUNT 23864u  // about 20 ms
#define DOS_EPOCH 1767225600LL  // synthetic 2026-01-01 UTC, as used by FAT

static uint64_t frequency, origin, lastTicks;
static uint64_t realtimeBaseNs = DOS_EPOCH * NS_PER_SEC;
static int hasTimeSample;

static uint64_t readTsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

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

static uint64_t measureFrequency(void) {
    // One-shot on PIT channel 2 with the speaker disabled. Leave the
    // input worker's periodic interrupt on channel 0 untouched.
    uint8_t saved = inb(0x61);
    outb(0x61, saved & ~3u);
    outb(0x43, 0xb0);
    outb(0x42, PIT_COUNT & 255);
    outb(0x42, PIT_COUNT >> 8);
    uint64_t hz = 0;
    if (!(inb(0x61) & 0x20)) {
        uint64_t start = readTsc();
        outb(0x61, (saved & ~2u) | 1u);
        // A missing or disabled PIT must not hang early boot.
        for (unsigned i = 0; i < 1000000; ++i) {
            if (inb(0x61) & 0x20) {
                uint64_t ticks = readTsc() - start;
                if (ticks < NS_PER_SEC) hz = ticks * PIT_HZ / PIT_COUNT;
                break;
            }
            __asm__ volatile("pause");
        }
    }
    outb(0x61, saved);
    return hz;
}

void ClockInit(void) {
    // Initialize once before the shell starts its interrupt worker.
    frequency = cpuFrequency();
    if (frequency < 1000000 || frequency > 10000000000ULL) frequency = measureFrequency();
    if (frequency < 1000000 || frequency > 10000000000ULL) {
        // Preserve the kernel's old estimate on machines without a usable timer.
        frequency = NS_PER_SEC;
        kprintf("Warning: TSC calibration unavailable, using 1 GHz estimate.\n");
    }
    origin = readTsc();
}

static uint64_t elapsedTicks(void) {
    uint64_t now = readTsc();
    uint64_t ticks = now > origin ? now - origin : 0;
    // A backwards TSC adjustment must never make an interval negative.
    uint64_t previous = __atomic_load_n(&lastTicks, __ATOMIC_RELAXED);
    while (ticks > previous) {
        if (__atomic_compare_exchange_n(&lastTicks, &previous, ticks, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return ticks;
    }
    return previous;
}

void ClockSetRealtime(uint64_t unix_ns) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t uptime = (uint64_t)now.tv_sec * NS_PER_SEC + now.tv_nsec;
    __atomic_store_n(&realtimeBaseNs, unix_ns - uptime, __ATOMIC_RELEASE);
    __atomic_store_n(&hasTimeSample, 1, __ATOMIC_RELEASE);
}

int ClockHasTimeSample(void) {
    return __atomic_load_n(&hasTimeSample, __ATOMIC_ACQUIRE);
}

static int validClock(clockid_t id) {
    if (id == CLOCK_MONOTONIC || id == CLOCK_REALTIME) return 1;
    errno = EINVAL;
    return 0;
}

int clock_gettime(clockid_t id, struct timespec *tp) {
    if (!validClock(id)) return -1;
    if (!tp) { errno = EFAULT; return -1; }
    uint64_t ticks = elapsedTicks();
    // Only scale the sub-second remainder so uptime cannot overflow the product.
    tp->tv_sec = (time_t)(ticks / frequency);
    tp->tv_nsec = (long)((ticks % frequency) * NS_PER_SEC / frequency);
    if (id == CLOCK_REALTIME) {
        uint64_t base = __atomic_load_n(&realtimeBaseNs, __ATOMIC_ACQUIRE);
        uint64_t ns = base + (uint64_t)tp->tv_sec * NS_PER_SEC + tp->tv_nsec;
        tp->tv_sec = (time_t)(ns / NS_PER_SEC);
        tp->tv_nsec = (long)(ns % NS_PER_SEC);
    }
    return 0;
}

int clock_getres(clockid_t id, struct timespec *tp) {
    if (!validClock(id)) return -1;
    if (tp) {
        tp->tv_sec = 0;
        tp->tv_nsec = (long)((NS_PER_SEC + frequency - 1) / frequency);
    }
    return 0;
}

int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (!tv) { errno = EINVAL; return -1; }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts)) return -1;
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}

int nanosleep(const struct timespec *req, struct timespec *remaining) {
    if (!req) { errno = EFAULT; return -1; }
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    uint64_t fraction = (req->tv_nsec * frequency + NS_PER_SEC - 1) / NS_PER_SEC;
    if ((uint64_t)req->tv_sec > (UINT64_MAX - fraction) / frequency) {
        errno = EOVERFLOW;
        return -1;
    }
    uint64_t duration = (uint64_t)req->tv_sec * frequency + fraction;
    uint64_t start = elapsedTicks();
    while (elapsedTicks() - start < duration) {
        if (UserInterrupted()) {
            uint64_t elapsed = elapsedTicks() - start;
            uint64_t left = elapsed < duration ? duration - elapsed : 0;
            if (remaining) *remaining = (struct timespec){left / frequency,
                (left % frequency) * NS_PER_SEC / frequency};
            errno = EINTR;
            return -1;
        }
        ThreadYield();
        __asm__ volatile("pause");
    }
    return 0;
}

int usleep(useconds_t usec) {
    struct timespec req = { usec / 1000000, (usec % 1000000) * 1000 };
    return nanosleep(&req, NULL);
}

const OsClockApi NativeClock = {
    .GetTime = clock_gettime, .GetRes = clock_getres, .Sleep = nanosleep
};

unsigned ClockUptimeMs(void) {
    if (!origin || !frequency) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (unsigned)(now.tv_sec*1000 + now.tv_nsec/1000000);
}
