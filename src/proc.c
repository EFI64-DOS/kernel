// SPDX-License-Identifier: GPL-2.0-only
#include "proc.h"
#include "fs.h"
#include "heap.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static const char *const globalFiles[]={"uptime","loadavg","stat","meminfo","self",NULL};
static const char *const processFiles[]={"comm","cmdline","status","stat",NULL};
static volatile uint64_t userTicks, systemTicks, idleTicks;
static volatile unsigned load[3];

// Sample at PIT frequency. A CPU waiting in a polling syscall with no
// runnable users is idle from the native scheduler's point of view.
void ProcTick(int user) {
    static unsigned elapsed;
    static const unsigned decay[]={1083,218,73}; // Q16: 1-exp(-1/(60,300,900))
    unsigned ready=UserRunnable();
    if (user) {
        UserSample();
        userTicks++;
    } else if (ready) systemTicks++;
    else idleTicks++;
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
    for (unsigned i=0;i<PROC_SLOTS;i++)
        if (UserSnapshot(i,info) && info->pid==pid) return *part ? part+1 : part;
    return NULL;
}

int ProcList(const char *full,char *out,unsigned capacity) {
    ProcInfo p;
    const char *leaf=lookup(full,&p);
    if (!leaf) return error(ENOENT);
    if (*leaf) return error(ENOTDIR);
    const char *const *files=p.pid ? processFiles : globalFiles;
    unsigned n=0;
    while (*files && n<capacity) strcpy(out+256*n++,*files++);
    if (!p.pid)
        for (unsigned i=0;i<PROC_SLOTS && n<capacity;i++)
            if (UserSnapshot(i,&p)) snprintf(out+256*n++,256,"%d",p.pid);
    return n;
}

#define DECIMAL(x) ((x)/100),((x)%100)
int ProcRead(const char *full,char buf[PROC_BUFSIZE]) {
    ProcInfo p;
    const char *leaf=lookup(full,&p);
    if (!leaf) return error(ENOENT);
    if (!*leaf) return error(EISDIR);
    if (!p.pid) {
        if (!strcmp(leaf,"meminfo")) {
            size_t total,available;
            HeapUsage(&total,&available);
            return snprintf(buf,PROC_BUFSIZE,"MemTotal: %u kB\nMemFree: %u kB\n",
                (unsigned)(total/1024),(unsigned)(available/1024));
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
        return snprintf(buf,PROC_BUFSIZE,"cpu  %llu 0 %llu %llu\nprocs_running %u\n",
            (unsigned long long)userTicks,(unsigned long long)systemTicks,
            (unsigned long long)idleTicks,UserRunnable());
    }
    if (!strcasecmp(leaf,"comm"))
        return snprintf(buf,PROC_BUFSIZE,"%s\n",p.command.name);
    if (!strcasecmp(leaf,"cmdline")) {
        memcpy(buf,p.command.args,p.command.length);
        return p.command.length;
    }
    if (!strcasecmp(leaf,"status"))
        return snprintf(buf,PROC_BUFSIZE,
            "Name:\t%s\nState:\t%c\nPid:\t%d\nPPid:\t%d\nPgid:\t%d\nTTY:\ttty%d\n"
            "VmSize:\t%u kB\nUserTicks:\t%llu\n",
            p.command.name,p.state,p.pid,p.parent,p.group,p.tty,(unsigned)(p.bytes/1024),
            (unsigned long long)p.ticks);
    // Linux field numbering through rss. Native pages are eagerly allocated.
    if (!strcasecmp(leaf,"stat"))
        return snprintf(buf,PROC_BUFSIZE,
            "%d (%s) %c %d %d %d %d %d 0 0 0 0 0 %llu 0 0 0 0 0 1 0 %llu %llu %u\n",
            p.pid,p.command.name,p.state,p.parent,p.group,p.session,1024+p.tty,p.foreground,
            (unsigned long long)p.ticks,(unsigned long long)p.start,
            (unsigned long long)p.bytes,(unsigned)(p.bytes/4096));
    return error(ENOENT);
}
