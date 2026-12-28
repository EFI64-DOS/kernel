// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>

void ClockInit(void);
void ClockSetRealtime(uint64_t unix_ns);
int ClockHasTimeSample(void);
unsigned ClockUptimeMs(void);
