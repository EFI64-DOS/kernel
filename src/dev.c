// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "dev.h"
#include "fs.h"
#include "tty.h"
#include <cpuid.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static const char *const names[]={"null","zero","random","urandom","tty"};

int DevLookup(const char *path) {
    char full[256];
    if (!FsResolvePath(path,full)) return DEV_NONE;
    if (!strcasecmp(full,"C:/mnt")) return MNT_DIR;
    if (!strcasecmp(full,"C:/dev")) return DEV_DIR;
    if (strncasecmp(full,"C:/dev/",7)) return DEV_NONE;
    const char *s=full+7;
    for (int i=0;i<4;i++)
        if (!strcasecmp(s,names[i])) return DEV_NULL+i;
    if (!strcasecmp(s,"tty")) return TtyCurrent()+1;
    if (!strncasecmp(s,"tty",3) && s[3]>='1' && s[3]<='9') {
        unsigned num=s[3]-'0';
        if (!s[4]) return num;
        if (s[4]>='0' && s[4]<='9' && !s[5]) {
            num=num*10+s[4]-'0';
            if (num<=TTY_COUNT || num==TtyCurrent()+1) return num;
        }
    }
    return DEV_MISSING;
}

int DevList(int node,char *out,unsigned capacity) {
    unsigned n=0;
    if (node==MNT_DIR) {
        for (unsigned i=3;i<FsDriveCount() && i<26 && n<capacity;i++)
            if (FsPresent(i)) snprintf(out+256*n++,256,"%c",'A'+i);
    } else if (node==DEV_DIR) {
        for (unsigned i=0;i<sizeof names/sizeof *names && n<capacity;i++)
            strcpy(out+256*n++,names[i]);
        for (unsigned i=1;i<=TTY_COUNT && n<capacity;i++)
            snprintf(out+256*n++,256,"tty%u",i);
    } else {
        errno=node==DEV_MISSING ? ENOENT : ENOTDIR;
        return -1;
    }
    return n;
}

int DevStat(int node,struct stat *st) {
    if (!node || node==DEV_MISSING) { errno=ENOENT; return -1; }
    memset(st,0,sizeof *st);
    if (node==DEV_DIR || node==MNT_DIR) st->st_mode=S_IFDIR|0555;
    else {
        st->st_mode=S_IFCHR|0666;
        st->st_rdev=node;
    }
    return 0;
}

// Both nodes use hardware output. Never replace unavailable entropy with
// a timer or a deterministic PRNG. Bound the work per read for large buffers.
int DevRandom(void *buf,size_t len) {
    unsigned a,b,c,d;
    if (!__get_cpuid(1,&a,&b,&c,&d) || !(c & (1u<<30))) {
        errno=ENODEV;
        return -1;
    }
    if (len>4096) len=4096;
    size_t done=0;
    while (done<len) {
        uint64_t word;
        unsigned char ok;
        for (int i=0;i<10;i++) {
            __asm__ volatile("rdrand %0; setc %1" : "=&r"(word),"=qm"(ok) :: "cc");
            if (ok) break;
        }
        if (!ok) {
            if (done) return done;
            errno=EIO;
            return -1;
        }
        size_t n=len-done<sizeof word ? len-done : sizeof word;
        memcpy((char *)buf+done,&word,n);
        done+=n;
    }
    return done;
}
