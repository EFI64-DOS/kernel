#include <asm/context.h>
#include <asm/cpu.h>
#include <asm/smp.h>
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
    uint64_t   *sp;
    uint64_t *userFrame,fs,gs,faultAddress;
    void *fx;
    uint8_t    *stackBase;
    uint64_t   *interruptedSp;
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

int ThreadCurrentId(void) {
    return gCurrentThread;
}

static void InterruptWorker(void *arg);

void ThreadTrampoline(ThreadEntryFn fn, void *arg) {
    if (fn != InterruptWorker) ArchIrqEnable();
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
    uintptr_t sp = ArchStackPointer();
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

    uint64_t *sp = ArchInitStack(stack + stackSize, entry, arg);
    gThreads[slot].space = (ThreadSpace){VmmKernelRoot(), (uintptr_t)(stack+stackSize)&~15ull, NULL};
    gThreads[slot].tty = TtyCurrent();
    FsThreadInit(slot,gCurrentThread);
    gThreads[slot].stackBase = stack;
    gThreads[slot].sp       = sp;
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
        SwitchContext(&worker->sp, worker->interruptedSp);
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
    SwitchContext(&worker->interruptedSp, worker->sp);
    UserActivate(gThreads[gCurrentThread].space);
}

ThreadSpace ThreadBind(ThreadSpace space) {
    uintptr_t flags = ArchIrqSave();
    ThreadSpace old = gThreads[gCurrentThread].space;
    gThreads[gCurrentThread].space = space;
    UserActivate(space);
    ArchIrqRestore(flags);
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
void ThreadUserTick(uint64_t *frame,void *fx) {
    KThread *thread = &gThreads[gCurrentThread];
    if (++thread->sliceTicks < UserQuantum()) return;
    thread->userFrame=frame;
    thread->fx=fx;
    UserTls(&thread->fs,&thread->gs);
    ThreadYield();
    thread->userFrame=NULL;
    // Faults from the other CPU follow the same COW and signal path as
    // local faults, with CR2 captured before switching back to kernel CR3.
    if(frame[-1]<32) UserFault(frame[-1],frame[0],frame[1],thread->faultAddress);
    if(frame[-1]==241 && (frame[4]<USER_BASE || frame[4]>=USER_END))
        UserFault(13,0,frame[1],0);
}

// The BSP samples before any scheduling or exit can change the owners.
static UserProcess *owners[SMP_LIMIT];
unsigned ThreadSamplePeers(unsigned mask) {
    unsigned busy=0;
    while(mask) {
        unsigned cpu=__builtin_ctz(mask);
        mask&=mask-1;
        UserSamplePeer(owners[cpu]);
        busy++;
    }
    return busy;
}

// Only lend complete preempted user contexts. All CPUs leave their
// borrowed CR3 before the BSP handles a trap or modifies the run queue.
void ThreadParallel(void) {
    unsigned available=SmpMask() & ~1u;
    for(int i=1;available && i<MAX_THREADS;i++) {
        KThread *peer=&gThreads[(gCurrentThread+i)%MAX_THREADS];
        if(peer->state!=THREAD_READY || !peer->userFrame) continue;
        if(peer->userFrame[-1]!=32 && peer->userFrame[-1]!=240) continue;
        unsigned allowed=available & UserParallel(peer->space.process);
        if(!allowed) continue;
        unsigned cpu=__builtin_ctz(allowed);
        available&=~(1u<<cpu);
        owners[cpu]=peer->space.process;
        SmpRun(cpu,peer->space.root,peer->fs,peer->gs,peer->userFrame,peer->fx,&peer->faultAddress);
    }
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
    uintptr_t flags = ArchIrqSave();
    gCurrentThread = next;
    TtyBind(gThreads[next].tty);
    UserActivate(gThreads[next].space);
    // Publish the new binding and stack atomically to the keyboard worker.
    SwitchContext(&gThreads[prev].sp, gThreads[next].sp);
    ArchIrqRestore(flags);
    reapStack();
}
