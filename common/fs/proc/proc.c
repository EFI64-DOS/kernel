// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <asm/cpu.h>
#include "proc.h"
#include <asm/smp.h>
#include "mapping.h"
#include "clock.h"
#include "disk_controller.h"
#include "fs.h"
#include "font.h"
#include "heap.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static const char *const globalFiles[]={"cpuinfo","uptime","loadavg","stat","vmstat","meminfo","kmsg","self",NULL};
static const char *const processFiles[]={"comm","cmdline","status","stat","statm","maps","task",NULL};
static volatile uint64_t userTicks, systemTicks, idleTicks;
static volatile unsigned load[3];
static uint64_t networkPolls;
void ProcCounters(uint64_t *user,uint64_t *system,uint64_t *idle,uint64_t *polls) {
    *user=userTicks; *system=systemTicks; *idle=idleTicks; *polls=networkPolls;
}
void ProcNetworkPoll(void) { ++networkPolls; }

// Sample at PIT frequency. A CPU waiting in a polling syscall with no
// runnable users is idle from the native scheduler's point of view.
static uint64_t peerUser[SMP_LIMIT], peerIdle[SMP_LIMIT], bspUser, bspIdle;
void ProcTick(int user,unsigned peerMask) {
    unsigned busyPeers=0;
    for (unsigned mask=SmpMask() & ~1u; mask; mask &= mask-1) {
        unsigned i=__builtin_ctz(mask);
        if (peerMask & (1u<<i)) { ++busyPeers; ++peerUser[i]; }
        else ++peerIdle[i];
    }
    static unsigned elapsed;
    static const unsigned decay[]={1083,218,73}; // Q16: 1-exp(-1/(60,300,900))
    unsigned ready=UserRunnable();
    userTicks+=busyPeers;
    idleTicks+=SmpCount()-1-busyPeers;
    if (user) {
        UserSample();
        userTicks++; bspUser++;
    } else if (ready) systemTicks++;
    else { idleTicks++; bspIdle++; }
    if (++elapsed<PROC_HZ) return;
    elapsed=0;
    for (unsigned i=0;i<3;i++)
        load[i]+=(((int64_t)ready*65536-load[i])*decay[i])/65536;
}

int ProcPath(const char *path,char full[256]) {
    char tmp[256];
    if (!full) full=tmp;
    return path && FsResolvePath(path,full) && !strncasecmp(full,"C:/proc",7)
        && (!full[7] || full[7]=='/');
}

static int error(int code) { errno=code; return -1; }

// Return a leaf name, or the empty string for a directory.
static const char *lookup(const char *full,ProcInfo *info) {
    const char *part=full+7;
    info->pid=0;
    if (!*part) return part;
    part++;
    for (unsigned i=0;globalFiles[i];i++)
        if (strcmp(globalFiles[i],"self") && !strcasecmp(part,globalFiles[i]))
            return globalFiles[i];
    long pid;
    if (!strncasecmp(part,"self",4)) {
        pid=UserPid();
        part+=4;
    } else {
        if (*part<'1' || *part>'9') return NULL;
        char *end;
        pid=strtol(part,&end,10);
        part=end;
    }
    if (pid<=0 || pid>INT32_MAX || (*part && *part!='/')) return NULL;
    for (unsigned i=0;i<PROC_SLOTS;i++) {
        if (!UserSnapshot(i,info) || info->pid!=pid) continue;
        if (strncasecmp(part,"/task/",6)) return *part ? part+1 : part;
        int group=info->tgid;
        char *end;
        long tid=strtol(part+6,&end,10);
        if (tid<=0 || tid>INT32_MAX || (*end && *end!='/')) return NULL;
        for (unsigned j=0;j<PROC_SLOTS;j++)
            if (UserSnapshot(j,info) && info->tgid==group && info->pid==tid)
                return *end ? end+1 : end;
        return NULL;
    }
    return NULL;
}

int ProcOwner(const char *full,unsigned *uid,unsigned *gid) {
    ProcInfo p;
    if (!lookup(full,&p)) return 0;
    *uid=p.pid?p.euid:0;
    *gid=p.pid?p.egid:0;
    return 1;
}

int ProcList(const char *full,char *out,unsigned capacity) {
    ProcInfo p;
    const char *leaf=lookup(full,&p);
    if (!leaf) return error(ENOENT);
    if (p.pid && !strcasecmp(leaf,"task")) {
        int group=p.tgid;
        unsigned n=0;
        for (unsigned j=0;j<PROC_SLOTS && n<capacity;j++)
            if (UserSnapshot(j,&p) && p.tgid==group)
                snprintf(out+256*n++,256,"%d",p.pid);
        return n;
    }
    if (*leaf) return error(ENOTDIR);
    const char *const *files=p.pid ? processFiles : globalFiles;
    unsigned n=0;
    while (*files && n<capacity) strcpy(out+256*n++,*files++);
    if (!p.pid)
        for (unsigned i=0;i<PROC_SLOTS && n<capacity;i++)
            if (UserSnapshot(i,&p) && p.tgid==p.pid) snprintf(out+256*n++,256,"%d",p.pid);
    return n;
}

#define DECIMAL(x) ((x)/100),((x)%100)
int ProcRead(const char *full,char buf[PROC_BUFSIZE],const char **source) {
    if (source) *source=buf;
    ProcInfo p;
    const char *leaf=lookup(full,&p);
    if (!leaf) return error(ENOENT);
    if (!*leaf) return error(EISDIR);
    if (!p.pid) {
        if (!strcmp(leaf,"cpuinfo")) {
            const char *info=SmpInfo();
            if (source) *source=info;
            return strlen(info);
        }
        if (!strcmp(leaf,"kmsg")) return KlogSnapshot(NULL);
        if (!strcmp(leaf,"meminfo")) {
            size_t total,available;
            HeapUsage(&total,&available);
            UINT64 hits,misses;
            DiskCacheStats(&hits,&misses);
            return snprintf(buf,PROC_BUFSIZE,"MemTotal: %u kB\nMemFree: %u kB\nMemAvailable: %u kB\nBuffers: %u kB\nCached: 0 kB\nSwapTotal: 0 kB\nSwapFree: 0 kB\nCacheHits: %llu\nCacheMisses: %llu\nLibShared: %llu kB\n",
                (unsigned)(total/1024),(unsigned)(available/1024),(unsigned)(available/1024),DiskBufferKiB(),(unsigned long long)hits,
                (unsigned long long)misses,(unsigned long long)(LinkSharedBytes()/1024));
        }
        if (!strcmp(leaf,"vmstat")) {
            size_t total,available;
            HeapUsage(&total,&available);
            return snprintf(buf,PROC_BUFSIZE,"nr_free_pages %llu\npswpin 0\npswpout 0\n",
                            (unsigned long long)(available/4096));
        }
        if (!strcmp(leaf,"uptime")) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC,&now);
            unsigned idle=(unsigned)(idleTicks*100/PROC_HZ);
            return snprintf(buf,PROC_BUFSIZE,"%llu.%02u %u.%02u\n",
                (unsigned long long)now.tv_sec,(unsigned)(now.tv_nsec/10000000),DECIMAL(idle));
        }
        if (!strcmp(leaf,"loadavg")) {
            unsigned a=load[0]*100/65536,b=load[1]*100/65536,c=load[2]*100/65536;
            unsigned count=0,latest=0;
            for (unsigned i=0;i<PROC_SLOTS;i++)
                if (UserSnapshot(i,&p)) {
                    count++;
                    if ((unsigned)p.pid>latest) latest=p.pid;
                }
            return snprintf(buf,PROC_BUFSIZE,"%u.%02u %u.%02u %u.%02u %u/%u %u\n",
                DECIMAL(a),DECIMAL(b),DECIMAL(c),UserRunnable(),count,latest);
        }
        struct timespec real,up;
        clock_gettime(CLOCK_REALTIME,&real);
        clock_gettime(CLOCK_MONOTONIC,&up);
        int n=snprintf(buf,PROC_BUFSIZE,"cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n",
            (unsigned long long)userTicks,(unsigned long long)systemTicks,(unsigned long long)idleTicks);
        for (unsigned mask=SmpMask();mask;mask&=mask-1) {
            unsigned i=__builtin_ctz(mask);
            n+=snprintf(buf+n,PROC_BUFSIZE-n,"cpu%u %llu 0 %llu %llu 0 0 0 0 0 0\n",i,
                (unsigned long long)(i?peerUser[i]:bspUser),(unsigned long long)(i?0:systemTicks),
                (unsigned long long)(i?peerIdle[i]:bspIdle));
        }
        return n+snprintf(buf+n,PROC_BUFSIZE-n,"btime %llu\nprocs_running %u\nnet_polls %llu\n",
            (unsigned long long)(real.tv_sec-up.tv_sec),UserRunnable(),(unsigned long long)networkPolls);
    }
    if (!strcasecmp(leaf,"task")) return error(EISDIR);
    if (!strcasecmp(leaf,"maps")) {
        int n=UserMaps(p.pid,buf);
        return n<0 ? error(-n) : n;
    }
    if (!strcasecmp(leaf,"comm"))
        return snprintf(buf,PROC_BUFSIZE,"%s\n",p.command.name);
    if (!strcasecmp(leaf,"cmdline")) {
        memcpy(buf,p.command.args,p.command.length);
        return p.command.length;
    }
    if (!strcasecmp(leaf,"statm"))
        return snprintf(buf,PROC_BUFSIZE,"%u %u\n",(unsigned)(p.bytes/4096),(unsigned)(p.bytes/4096));
    if (!strcasecmp(leaf,"status"))
        return snprintf(buf,PROC_BUFSIZE,
            "Name:\t%s\nState:\t%c\nTgid:\t%d\nThreads:\t%d\nPid:\t%d\nPPid:\t%d\nPgid:\t%d\nTTY:\ttty%d\n"
            "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nVmRSS:\t%u kB\nVmSize:\t%u kB\nUserTicks:\t%llu\n",
            p.command.name,p.state,p.tgid,p.threads,p.pid,p.parent,p.group,p.tty,p.uid,p.euid,p.euid,p.euid,
            p.gid,p.egid,p.egid,p.egid,(unsigned)(p.bytes/1024),(unsigned)(p.bytes/1024),
            (unsigned long long)p.ticks);
    // Linux field numbering through rss. Shared frames count in each mapping.
    if (!strcasecmp(leaf,"stat"))
        return snprintf(buf,PROC_BUFSIZE,
            "%d (%s) %c %d %d %d %d %d 0 0 0 0 0 %llu 0 0 0 20 0 %d 0 %llu %llu %u\n",
            p.pid,p.command.name,p.state,p.parent,p.group,p.session,1024+p.tty,p.foreground,
            (unsigned long long)p.ticks,p.threads,(unsigned long long)p.start,
            (unsigned long long)p.bytes,(unsigned)(p.bytes/4096));
    return error(ENOENT);
}

// Single CPU. No allocation or scheduling while updating the ring.
#ifndef EDOS_LOG_KIB
#define EDOS_LOG_KIB 64
#endif
static char ring[EDOS_LOG_KIB * 1024];
static unsigned head, used;
static uint64_t written;
static int startLine=1;
static void append(char c) {
    written++;
    ring[head++]=c;
    head%=sizeof ring;
    if (used<sizeof ring) ++used;
    startLine=c=='\n';
}

static int bootConsole;

void KlogBootConsole(int enabled) {
    bootConsole=enabled;
}

int KlogWrite(const char *text) {
    char stamp[32];
    unsigned ms=ClockUptimeMs();
    snprintf(stamp,sizeof stamp,"[%u.%03u] ",ms/1000,ms%1000);
    uintptr_t flags = ArchIrqSave();
    unsigned first=head;
    int display=bootConsole;
    while (*text) {
        if (startLine) for (char *s=stamp;*s;s++) append(*s);
        append(*text++);
    }
    unsigned end=head;
    ArchIrqRestore(flags);

    // Mirror just the newly appended bytes, including the ring's timestamps.
    // Keep framebuffer scrolling out of the ring critical section.
    if (display) {
        if (end<first) {
            ConsoleWrite(ring+first,sizeof ring-first);
            first=0;
        }
        if (end>first) ConsoleWrite(ring+first,end-first);
    }
    return display;
}

int KlogSince(uint64_t *cursor,char *out,unsigned capacity) {
    uintptr_t flags=ArchIrqSave();
    uint64_t pos=*cursor;
    if (pos>written || written-pos>used) pos=written-used;
    unsigned n=written-pos;
    unsigned first=(head+sizeof ring-n)%sizeof ring;
    if (n>capacity) n=capacity;
    unsigned a=sizeof ring-first;
    if (a>n) a=n;
    memcpy(out,ring+first,a);
    memcpy(out+a,ring,n-a);
    *cursor=pos+n;
    ArchIrqRestore(flags);
    return n;
}

int KlogSnapshot(char *out) {
    uintptr_t flags = ArchIrqSave();
    unsigned len=used, first=(head+sizeof ring-len)%sizeof ring;
    if (out) {
        unsigned n=sizeof ring-first;
        if (n>len) n=len;
        memcpy(out,ring+first,n);
        memcpy(out+n,ring,len-n);
    }
    ArchIrqRestore(flags);
    return len;
}

void KlogClear(void) {
    uintptr_t flags = ArchIrqSave();
    used=head=0;
    startLine=1;
    ArchIrqRestore(flags);
}
