// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "dev.h"
#include "fs.h"
#include "tty.h"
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
