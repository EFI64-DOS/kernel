// SPDX-License-Identifier: GPL-2.0-only
#include "account.h"
#include "user.h"
#include "fs.h"
#include "dev.h"
#include "mbedtls/sha256.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

#define DATABASE "C:/etc/passwd"
enum { LIMIT=16384 };

static void hex(char *out,const unsigned char *data,unsigned length) {
    const char *digits="0123456789abcdef";
    while (length--) {
        *out++=digits[*data>>4];
        *out++=digits[*data++&15];
    }
    *out=0;
}

static int digest(char out[65],const char *salt,const char *password) {
    unsigned char data[256],result[32];
    size_t n=strlen(salt),m=strlen(password);
    if (!n || n+m>sizeof data) return EINVAL;
    memcpy(data,salt,n);
    memcpy(data+n,password,m);
    int rc=mbedtls_sha256(data,n+m,result,0);
    memset(data,0,sizeof data);
    if (rc) return EIO;
    hex(out,result,sizeof result);
    return 0;
}

static int number(const char *text,unsigned *out) {
    if (!*text) return 0;
    unsigned n=0;
    while (*text) {
        if (*text<'0' || *text>'9') return 0;
        n=n*10+*text++-'0';
        if (n>=UINT16_MAX) return 0;
    }
    *out=n;
    return 1;
}

// Never publish a partially written password database or expose hashes to
// non-root callers. Disk I/O here is synchronous on the single CPU.
int AccountRequest(unsigned op,OsAccount *a) {
    if (op>ACCOUNT_CREATE || !a->name[0] || !memchr(a->name,0,sizeof a->name) ||
        !memchr(a->password,0,sizeof a->password) || !memchr(a->replacement,0,sizeof a->replacement))
        return EINVAL;
    for (char *p=a->name;*p;p++)
        if (*p<=' ' || *p==':' || *p=='/' || *p=='\\') return EINVAL;
    if (op==ACCOUNT_CREATE && UserUid()) return EPERM;
    FsDirEntry e;
    if (!FsIsEfs(2)) return EROFS;
    if (!FsFindPath((CHAR8 *)"C:/etc",&e)) {
        if (op!=ACCOUNT_CREATE || !FsCreateMode((CHAR8 *)"C:/etc",TRUE,&e,0755)) return ENOENT;
    }
    if (!e.IsDirectory || e.uid || (e.permissions&0022)) return EPERM;
    char data[LIMIT+1];
    unsigned len=0;
    if (FsFindPath((CHAR8 *)DATABASE,&e)) {
        if (e.uid || e.permissions!=0600 || e.IsDirectory || e.FileSize>LIMIT) return EPERM;
        len=e.FileSize;
        if (FsReadFile(&e,(UINT8 *)data,len)!=len || memchr(data,0,len)) return EIO;
    } else if (op!=ACCOUNT_CREATE || a->uid || strcmp(a->name,"root")) return ENOENT;
    data[len]=0;
    unsigned start=len,end=len;
    int found=0;
    for (unsigned pos=0;pos<len;) {
        unsigned first=pos;
        while (pos<len && data[pos]!='\n') ++pos;
        unsigned width=pos-first;
        if (pos<len) ++pos;
        if (width && data[first+width-1]=='\r') --width;
        if (!width) continue;
        char row[512],*f[7];
        if (width>=sizeof row) return EINVAL;
        memcpy(row,data+first,width);
        row[width]=0;
        f[0]=row;
        for (int i=1;i<7;i++) {
            char *colon=strchr(f[i-1],':');
            if (!colon) return EINVAL;
            *colon=0;
            f[i]=colon+1;
        }
        unsigned uid,gid;
        if (!number(f[3],&uid) || !number(f[4],&gid)) return EINVAL;
        if (op==ACCOUNT_CREATE && uid==a->uid) return EEXIST;
        if (strcmp(f[0],a->name)) continue;
        if (op==ACCOUNT_CREATE || found++) return EEXIST;
        if (strlen(f[2])!=64 || strlen(f[5])>=sizeof a->home || strlen(f[6])>=sizeof a->shell ||
            *f[5]!='/' || *f[6]!='/') return EINVAL;
        if (op==ACCOUNT_LOGIN || UserUid()) {
            char check[65];
            if (!*a->password || digest(check,f[1],a->password)) return EACCES;
            unsigned diff=0;
            for (unsigned i=0;i<64;i++) diff|=check[i]^f[2][i];
            if (diff) return EACCES;
        }
        if (op==ACCOUNT_CHANGE && UserUid() && uid!=UserUid()) return EPERM;
        a->uid=uid;
        a->gid=gid;
        strcpy(a->home,f[5]);
        strcpy(a->shell,f[6]);
        start=first;
        end=pos;
    }
    if (op==ACCOUNT_CREATE) {
        if (a->uid>=UINT16_MAX || a->gid>=UINT16_MAX) return EINVAL;
        strcpy(a->home,"/");
        strcpy(a->shell,"/bin/sh.exe");
    } else if (!found) return EACCES;
    if (op<=ACCOUNT_SU) return 0;
    if (!*a->replacement) return EINVAL;
    unsigned char random[16];
    if (DevRandom(random,sizeof random)!=sizeof random) return ENODEV;
    char salt[33],hash[65],row[512];
    hex(salt,random,sizeof random);
    if (digest(hash,salt,a->replacement)) return EIO;
    int n=snprintf(row,sizeof row,"%s%s:%s:%s:%u:%u:%s:%s\n",
        start && data[start-1]!='\n' ? "\n" : "",a->name,salt,hash,a->uid,a->gid,a->home,a->shell);
    if (n<0 || n>=sizeof row || len-(end-start)+n>LIMIT) return ENOSPC;
    memmove(data+start+n,data+end,len-end);
    memcpy(data+start,row,n);
    return FsPublishAccounts(data,len-(end-start)+n);
}
