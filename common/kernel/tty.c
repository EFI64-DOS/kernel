// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "tty.h"
#include "user.h"
#include "thread.h"
#include "fs.h"
#include "keyboard.h"
#include <stdio.h>

static unsigned visible, current;
static volatile unsigned requested;
static int managed;
void TtyManaged(void) { managed=1; }
static int enabled, started[TTY_COUNT];

unsigned TtyVisible(void) { return visible; }
unsigned TtyCurrent(void) { return current; }

void TtyEnable(void) {
    if (enabled || !ConsoleAllocate(0)) return;
    started[0] = 1;
    enabled = 1;
    ConsoleBind(0);
}

// Keyboard IRQ: no allocation, file IO or scheduling here.
int TtyRequest(unsigned tty) {
    if (!enabled || tty >= TTY_COUNT) return 0;
    requested = tty;
    return 1;
}

void TtyBind(unsigned tty) {
    if (!enabled || current == tty) return;
    ConsoleBind(tty);
    current = tty;
}

static void terminal(void *arg) {
    unsigned tty = (unsigned)(uintptr_t)arg;
    printf("EFI64-DOS tty%u\n",tty+1);
    int rc = UserStartShell();
    FsSerialPrintf("tty%u shell exited (%d)\n",tty+1,rc);
    started[tty] = 0;
    if (visible == tty) requested = 0;
}

// Only at a scheduler boundary, with the previous address space still bound.
void TtyService(void) {
    unsigned tty = requested;
    if (!enabled || tty == visible) return;
    if (!started[tty]) {
        if (!ConsoleAllocate(tty) || (!managed && ThreadCreateTerminal(terminal,tty) < 0)) {
            requested = visible;
            FsSerialPrintf("Cannot start tty%u\n",tty+1);
            return;
        }
        started[tty] = 1;
    }
    MouseDiscardPending();
    visible = tty;
    ConsolePresent(tty);
    FsSerialPrintf("Switched to tty%u\n",tty+1);
}

void TtyTick(void) {
    static unsigned ticks;
    if (enabled && ++ticks == 10) {
        ticks = 0;
        if (!UserPresents(visible)) ConsolePresent(visible);
    }
}
