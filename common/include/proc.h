// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>

#define PROC_SLOTS 64
#define PROC_HZ 250
#define PROC_BUFSIZE 4096
typedef struct {
    char name[64], args[512];
    unsigned length;
} ProcCommand;

typedef struct {
    int pid, tgid, threads, parent, group, tty, foreground, session;
    unsigned uid,gid,euid,egid;
    char state;
    uint64_t ticks, start, bytes;
    ProcCommand command;
} ProcInfo;

int UserSnapshot(unsigned index, ProcInfo *out);
int UserPid(void);
unsigned UserRunnable(void);
void UserSample(void);
void ProcTick(int user,unsigned peerMask);
int ProcWorkerId(void);
void ProcCounters(uint64_t *,uint64_t *,uint64_t *,uint64_t *);
void ProcNetworkPoll(void);
int ProcPath(const char *path, char full[256]);
int UserMaps(int pid,char *out);
int ProcOwner(const char *full, unsigned *uid, unsigned *gid);
int ProcList(const char *full, char *out, unsigned capacity);
// Optional source points to buf or a larger, immutable kernel snapshot.
int ProcRead(const char *full, char buf[PROC_BUFSIZE], const char **source);

void KlogBootConsole(int enabled);
// Returns nonzero if this message was also displayed on the boot console.
int KlogWrite(const char *text);
int KlogSince(uint64_t *cursor,char *out,unsigned capacity);
int KlogSnapshot(char *out);
void KlogClear(void);
