// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#define TTY_COUNT 12
#define TTY_SLOTS (TTY_COUNT+8)
void ThreadAttachTty(unsigned tty);
void WindowInputReset(unsigned tty);
int WindowInput(unsigned tty,const char *bytes,unsigned size);
void WindowScreenReset(unsigned tty);
int WindowScreenRead(unsigned tty,void *screen,unsigned sequence);
unsigned TtyCurrent(void);
unsigned TtyVisible(void);
void TtyEnable(void);
int TtyRequest(unsigned tty);
void TtyService(void);
void TtyTick(void);
void TtyBind(unsigned tty);
int ConsoleAllocate(unsigned tty);
void ConsoleBind(unsigned tty);
void ConsolePresent(unsigned tty);
int ConsoleHasFramebuffer(void);
int ConsoleOwnsBuffer(const volatile void *pixels);
unsigned ConsoleDimensions(void);
int ConsoleDamage(unsigned x,unsigned y,unsigned w,unsigned h);
void FsThreadDrop(int id);
void FsThreadShare(int id);
void FsThreadInit(int dest,int source);
