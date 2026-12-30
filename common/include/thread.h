#ifndef THREAD_H
#define THREAD_H

#include <stdint.h>
#include <stddef.h>

typedef void (*ThreadEntryFn)(void *arg);
#define MAX_THREADS 64
int ThreadCreateTerminal(ThreadEntryFn entry, unsigned tty);
int  ThreadCurrentId(void);

void ThreadInit(void);
int  ThreadCreate(ThreadEntryFn entry, void *arg, size_t stackSize);
void ThreadYield(void);
void ThreadUserTick(uint64_t *,void *);
void ThreadParallel(void);
unsigned ThreadSamplePeers(unsigned mask);
unsigned ThreadCount(void);

// Single CPU, interrupts disabled. Each wake runs one bounded callback on
// its own stack. The callback must never block, allocate or yield.
int ThreadCreateInterruptWorker(void (*callback)(void));
void ThreadWakeInterruptWorker(int slot);

#endif // THREAD_H
