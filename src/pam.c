// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Service files can add restrictions to the mandatory account checks.
// Parse only built-in modules. Never load user-supplied code into the kernel.
#include "account.h"
#include "fs.h"
#include "user.h"
#include "tty.h"
#include <errno.h>
#include <string.h>
#include <stdlib.h>

static int secure(const FsDirEntry *file) {
    return !file->uid && !(file->permissions&0022);
}

static int number(const char *s,unsigned limit,unsigned *result) {
    if (!*s || strspn(s,"0123456789")!=strlen(s)) return EINVAL;
    unsigned long n=strtoul(s,NULL,10);
    if (n>limit) return EINVAL;
    *result=n;
    return 0;
}

static int rule(const char *line,unsigned op,const OsAccount *a) {
    static const char length[]="password required pam_minlen min=";
    static const char group[]="auth required pam_wheel gid=";
    unsigned n;
    if (op<=ACCOUNT_SU && !strcmp(line,"auth required pam_securetty"))
        return !a->uid && TtyCurrent()>=TTY_COUNT ? EACCES:0;
    if (op==ACCOUNT_SU && !strncmp(line,group,sizeof group-1)) {
        if (number(line+sizeof group-1,65534,&n)) return EINVAL;
        return !a->uid && UserUid() && UserGid()!=n ? EPERM:0;
    }
    if (op>ACCOUNT_SU && !strncmp(line,length,sizeof length-1)) {
        if (number(line+sizeof length-1,sizeof a->replacement-1,&n)) return EINVAL;
        return strlen(a->replacement)<n ? EINVAL:0;
    }
    return EINVAL;
}

int PamPolicy(unsigned op,const OsAccount *a) {
    if (op!=ACCOUNT_LOGIN && op!=ACCOUNT_SU && op!=ACCOUNT_CHANGE &&
        op!=ACCOUNT_CREATE && op!=ACCOUNT_CHANGE_EXPIRED) return 0;
    const char *path=op==ACCOUNT_LOGIN?"C:/etc/pam.d/login":
                     op==ACCOUNT_SU?"C:/etc/pam.d/su":"C:/etc/pam.d/passwd";
    FsDirEntry e;
    if (!FsFindPath((CHAR8 *)"C:/etc/pam.d",&e)) return 0;
    if (!e.IsDirectory || !secure(&e)) return EPERM;
    if (!FsFindPath((CHAR8 *)path,&e)) return 0;
    char text[2049];
    if (e.IsDirectory || !secure(&e) || e.FileSize>=sizeof text) return EPERM;
    if (FsReadFile(&e,(UINT8 *)text,e.FileSize)!=e.FileSize || memchr(text,0,e.FileSize)) return EIO;
    text[e.FileSize]=0;
    char *next;
    for (char *s=text;s;s=next) {
        next=strchr(s,'\n');
        if (next) *next++=0;
        s+=strspn(s," \t");
        s[strcspn(s,"#")]=0;
        size_t n=strlen(s);
        while (n && strchr(" \t\r",s[n-1])) s[--n]=0;
        if (!n) continue;
        int err=rule(s,op,a);
        if (err) return err;
    }
    return 0;
}
