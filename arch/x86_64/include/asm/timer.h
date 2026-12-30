// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "isa_timer.h"

uint64_t ArchRtcSeconds(void);
uint64_t ArchTimerFrequency(void);
static inline uint64_t ArchTimerRead(void) { return ReadTsc(); }
