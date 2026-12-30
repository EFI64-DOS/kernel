// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include "bootinfo.h"
void SmpInit(const BootInfo *);
// Returns the mask of workers executing user code at recall.
unsigned SmpStop(void);
enum { SMP_LIMIT=32 };
int CpuFeaturesInit(unsigned cpu);
unsigned SmpCount(void);
unsigned SmpConfigured(void);
unsigned SmpApicId(unsigned cpu);
void SmpRun(unsigned cpu,uint64_t root,uint64_t fs,uint64_t gs,uint64_t *frame,void *fx,uint64_t *fault);
int SmpInterrupt(unsigned vector,uint64_t *frame,const void *fx,unsigned *sampled);
unsigned SmpMask(void);
const char *SmpInfo(void);
