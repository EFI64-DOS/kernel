// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>

void ClockInit(void);
void ClockPreferences(void);
uint64_t ClockReference(void);
void ClockSetRealtime(uint64_t unix_ns);
int ClockHasTimeSample(void);
unsigned ClockUptimeMs(void);
