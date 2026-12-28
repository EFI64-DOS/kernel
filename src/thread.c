#include "user.h"
#include "thread.h"
#include "heap.h"
#include <stdlib.h>
#include <string.h>

#include "tty.h"

typedef enum {
    THREAD_UNUSED = 0,
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_PARKED
} ThreadState;

typedef struct {
    ThreadSpace space;
    unsigned tty, sliceTicks;
    ThreadState state;
    uint64_t   *rsp;
    uint8_t    *stackBase;
    uint64_t   *interruptedRsp;
    void      (*callback)(void);
} KThread;

static KThread gThreads[MAX_THREADS];
static int     gCurrentThread = 0;
static void *retiredStack;

// A returning thread cannot free the stack it is still executing on.
static void reapStack(void) {
    void *stack = retiredStack;
    retiredStack = NULL;
    free(stack);
}

extern void SwitchContext(uint64_t **oldRsp, uint64_t *newRsp);

int ThreadCurrentId(void) {
    return gCurrentThread;
}

extern void ThreadStart(void);
static void InterruptWorker(void *arg);

void ThreadTrampoline(ThreadEntryFn fn, void *arg) {
    if (fn != InterruptWorker) __asm__ volatile("sti" ::: "memory");
    reapStack();
    fn(arg);
    FsThreadDrop(gCurrentThread);
    retiredStack = gThreads[gCurrentThread].stackBase;
    // If thread returns, mark unused and yield forever
    gThreads[gCurrentThread].state = THREAD_UNUSED;
    while (1) {
        ThreadYield();
    }
}

void ThreadInit(void) {
    memset(gThreads, 0, sizeof(gThreads));
    // Thread 0 is the currently executing kernel main/shell thread
    uintptr_t sp;
    __asm__ volatile("mov %%rsp,%0":"=r"(sp));
    gThreads[0].space = (ThreadSpace){VmmKernelRoot(), sp & ~15ull, NULL};
    UserActivate(gThreads[0].space);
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

    uint8_t *stack = (uint8_t *)HeapTryAlloc(stackSize);
    if (!stack) return -1;

    if (callback) arg = &gThreads[slot];

    // ThreadStart calls C with a 16-byte aligned stack and shadow space.
    uint64_t *sp = (uint64_t *)((((uintptr_t)(stack + stackSize)) & ~(uintptr_t)15) - 32);

    // Build initial stack frame matching SwitchContext's pop order:
    *(--sp) = (uint64_t)(uintptr_t)ThreadStart; // Return address for `ret`
    *(--sp) = 0;                                     // rbx
    *(--sp) = 0;                                     // rbp
    *(--sp) = 0;                                     // rdi
    *(--sp) = 0;                                     // rsi
    *(--sp) = (uint64_t)(uintptr_t)entry;            // r12 -> ThreadStart passes fn
    *(--sp) = (uint64_t)(uintptr_t)arg;              // r13 -> ThreadStart passes arg
    *(--sp) = 0;                                     // r14
    *(--sp) = 0;                                     // r15

    // Initial FXSAVE area plus the 8-byte alignment slot in SwitchContext.
    sp -= 65;
    __asm__ volatile("fxsave64 (%0)"::"r"(sp):"memory");

    gThreads[slot].space = (ThreadSpace){VmmKernelRoot(), (uintptr_t)(stack+stackSize)&~15ull, NULL};
    gThreads[slot].tty = TtyCurrent();
    FsThreadInit(slot,gCurrentThread);
    gThreads[slot].stackBase = stack;
    gThreads[slot].rsp       = sp;
    gThreads[slot].callback  = callback;
    gThreads[slot].state     = callback ? THREAD_PARKED : THREAD_READY;
    return slot;
}

int ThreadCreateTerminal(ThreadEntryFn entry, unsigned tty) {
    int slot = CreateThread(entry,(void *)(uintptr_t)tty,512*1024,NULL);
    if (slot >= 0) {
        gThreads[slot].tty = tty;
        FsThreadDrop(slot);
        FsThreadInit(slot,-1);
    }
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
    // IRQs are masked here. The parked worker has a kernel-only address
    // space. Restore the interrupted binding before returning through IRET.
    UserActivate(worker->space);
    SwitchContext(&worker->interruptedRsp, worker->rsp);
    UserActivate(gThreads[gCurrentThread].space);
}

ThreadSpace ThreadBind(ThreadSpace space) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli":"=r"(flags)::"memory");
    ThreadSpace old = gThreads[gCurrentThread].space;
    gThreads[gCurrentThread].space = space;
    UserActivate(space);
    if (flags & 512) __asm__ volatile("sti":::"memory");
    return old;
}

void ThreadAttachTty(unsigned tty) {
    gThreads[gCurrentThread].tty=tty;
    TtyBind(tty);
}

unsigned ThreadCount(void) {
    unsigned n=0;
    for (int i=0;i<MAX_THREADS;i++) n+=gThreads[i].state!=THREAD_UNUSED;
    return n;
}

// The PIT runs at 250 Hz. Only calls from a saved CPL3 IRQ frame count.
void ThreadUserTick(void) {
    KThread *thread = &gThreads[gCurrentThread];
    if (++thread->sliceTicks >= UserQuantum()) ThreadYield();
}

void ThreadYield(void) {
    gThreads[gCurrentThread].sliceTicks = 0;
    if (gThreads[gCurrentThread].state != THREAD_UNUSED) TtyService();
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
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli":"=r"(flags)::"memory");
    gCurrentThread = next;
    TtyBind(gThreads[next].tty);
    UserActivate(gThreads[next].space);
    // Publish the new binding and stack atomically to the keyboard worker.
    SwitchContext(&gThreads[prev].rsp, gThreads[next].rsp);
    if (flags & 512) __asm__ volatile("sti":::"memory");
    reapStack();
}
