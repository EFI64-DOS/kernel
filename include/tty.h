// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#define TTY_COUNT 12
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
void FsThreadInit(int dest,int source);
