#include "thread.h"
#include <stdlib.h>
#include <string.h>

#define MAX_THREADS 64

typedef enum {
    THREAD_UNUSED = 0,
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_PARKED
} ThreadState;

typedef struct {
    ThreadState state;
    uint64_t   *rsp;
    uint8_t    *stackBase;
    uint64_t   *interruptedRsp;
    void      (*callback)(void);
} KThread;

static KThread gThreads[MAX_THREADS];
static int     gCurrentThread = 0;

extern void SwitchContext(uint64_t **oldRsp, uint64_t *newRsp);

int ThreadCurrentId(void) {
    return gCurrentThread;
}

static void ThreadTrampoline(void) {
    // Entry function pointer was placed in R12, arg in R13 during stack setup
    ThreadEntryFn fn;
    void *arg;
    __asm__ __volatile__(
        "movq %%r12, %0\n\t"
        "movq %%r13, %1\n\t"
        : "=r"(fn), "=r"(arg)
    );
    fn(arg);
    // If thread returns, mark unused and yield forever
    gThreads[gCurrentThread].state = THREAD_UNUSED;
    while (1) {
        ThreadYield();
    }
}

void ThreadInit(void) {
    memset(gThreads, 0, sizeof(gThreads));
    // Thread 0 is the currently executing kernel main/shell thread
    gThreads[0].state = THREAD_RUNNING;
    gCurrentThread = 0;
}

static int CreateThread(ThreadEntryFn entry, void *arg, size_t stackSize, void (*callback)(void)) {
    if (!entry) return -1;
    if (stackSize < 262144) stackSize = 262144;

    int slot = -1;
    for (int i = 1; i < MAX_THREADS; i++) {
        if (gThreads[i].state == THREAD_UNUSED) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;

    uint8_t *stack = (uint8_t *)malloc(stackSize);
    if (!stack) return -1;

    if (callback) arg = &gThreads[slot];

    // Reserve the return slot and 32 bytes of MS x64 shadow space.
    uint64_t *sp = (uint64_t *)((((uintptr_t)(stack + stackSize)) & ~(uintptr_t)15) - 40);

    // Build initial stack frame matching SwitchContext's pop order:
    *(--sp) = (uint64_t)(uintptr_t)ThreadTrampoline; // Return address for `ret`
    *(--sp) = 0;                                     // rbx
    *(--sp) = 0;                                     // rbp
    *(--sp) = 0;                                     // rdi
    *(--sp) = 0;                                     // rsi
    *(--sp) = (uint64_t)(uintptr_t)entry;            // r12 -> ThreadTrampoline reads fn
    *(--sp) = (uint64_t)(uintptr_t)arg;              // r13 -> ThreadTrampoline reads arg
    *(--sp) = 0;                                     // r14
    *(--sp) = 0;                                     // r15

    gThreads[slot].stackBase = stack;
    gThreads[slot].rsp       = sp;
    gThreads[slot].callback  = callback;
    gThreads[slot].state     = callback ? THREAD_PARKED : THREAD_READY;
    return slot;
}

int ThreadCreate(ThreadEntryFn entry, void *arg, size_t stackSize) {
    return CreateThread(entry, arg, stackSize, NULL);
}

// An IRQ can arrive even halfway through ThreadYield. Leave the cooperative
// scheduler's current slot and saved stacks untouched.
static void InterruptWorker(void *arg) {
    KThread *worker = arg;
    for (;;) {
        worker->callback();
        SwitchContext(&worker->rsp, worker->interruptedRsp);
    }
}

int ThreadCreateInterruptWorker(void (*callback)(void)) {
    if (!callback) return -1;
    return CreateThread(InterruptWorker, NULL, 262144, callback);
}

void ThreadWakeInterruptWorker(int slot) {
    KThread *worker = &gThreads[slot];
    SwitchContext(&worker->interruptedRsp, worker->rsp);
}

void ThreadYield(void) {
    int prev = gCurrentThread;
    int next = -1;

    for (int offset = 1; offset <= MAX_THREADS; offset++) {
        int idx = (prev + offset) % MAX_THREADS;
        if (gThreads[idx].state == THREAD_READY || gThreads[idx].state == THREAD_RUNNING) {
            next = idx;
            break;
        }
    }

    if (next < 0 || next == prev) return;

    if (gThreads[prev].state == THREAD_RUNNING) {
        gThreads[prev].state = THREAD_READY;
    }
    gThreads[next].state = THREAD_RUNNING;
    gCurrentThread = next;

    SwitchContext(&gThreads[prev].rsp, gThreads[next].rsp);
}
