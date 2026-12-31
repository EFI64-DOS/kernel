// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <asm/cpu.h>
#include <asm/timer.h>
#include <errno.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "os_api.h"
#include "clock.h"
#include "ntp.h"
#include "fs.h"
#include "desktop_preferences.h"
#include "user.h"
#include "font.h"
#include "thread.h"

#define NS_PER_SEC 1000000000ULL
#define DOS_EPOCH 1767225600LL  // synthetic 2026-01-01 UTC, as used by FAT

static uint64_t frequency, origin, lastTicks;
static uint64_t realtimeBaseNs = DOS_EPOCH * NS_PER_SEC;
static int hasTimeSample;
static uint64_t rtc;

void ClockInit(void) {
    // Initialize once before the shell starts its interrupt worker.
    frequency = ArchTimerFrequency();
    rtc=ArchRtcSeconds();
    if (rtc) realtimeBaseNs=rtc*NS_PER_SEC;
    origin = ArchTimerRead();
}

static uint64_t elapsedTicks(void) {
    uint64_t now = ArchTimerRead();
    uint64_t ticks = now > origin ? now - origin : 0;
    // A backwards counter adjustment must never make an interval negative.
    uint64_t previous = __atomic_load_n(&lastTicks, __ATOMIC_RELAXED);
    while (ticks > previous) {
        if (__atomic_compare_exchange_n(&lastTicks, &previous, ticks, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return ticks;
    }
    return previous;
}

uint64_t ClockReference(void) {
    return rtc ? rtc+elapsedTicks()/frequency : 0;
}

void ClockPreferences(void) {
    FsDirEntry file;
    char text[PREF_LIMIT];
    if (!FsFindPath((const CHAR8 *)"C:" PREF_PATH,&file) || file.IsDirectory ||
        file.FileSize>sizeof text || FsReadFile(&file,text,file.FileSize)!=file.FileSize) return;
    char host[PREF_HOST_SIZE];
    prefServer(host,text,file.FileSize);
    NtpConfigure(host,prefZone(text,file.FileSize));
    NtpAutomatic(prefNumber(text,file.FileSize,"ntp_disabled")!=1);
    if (!rtc) return;
    int64_t seconds=(int64_t)rtc+prefNumber(text,file.FileSize,"clock_offset");
    if (seconds>=946684800 && seconds<4102444800LL)
        realtimeBaseNs=(uint64_t)seconds*NS_PER_SEC;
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
        ArchRelax();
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
