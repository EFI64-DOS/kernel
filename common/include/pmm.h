// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>

// Native user frames. Every managed leaf owns one reference.
uintptr_t PmmFrame(const void *source);
unsigned PmmRefs(uintptr_t frame);
void PmmRetain(uintptr_t frame);
void PmmRelease(uintptr_t frame);
