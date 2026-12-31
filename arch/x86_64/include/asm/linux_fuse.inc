// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// The legacy Linux mount API passes a comma-separated option string.
static intptr_t linuxFuseMount(UserProcess *p,const ArchSyscallFrame *r) {
    if (!stringOk(p,r->rdx,128) || !stringOk(p,r->rsi,256)) return -14;
    const char *type=(void *)r->rdx;
    if (strcmp(type,"fuse") && strncmp(type,"fuse.",5)) return -19;
    if (!r->r8 || !stringOk(p,r->r8,512)) return -14;
    // MS_RDONLY, NOSUID, NODEV, NOEXEC, SYNCHRONOUS, NOATIME, NODIRATIME, RELATIME
    if (r->r10 & ~(uintptr_t)(31|1024|2048|2097152)) return -22;
    char options[512];
    strcpy(options,(void *)r->r8);
    unsigned fd=OS_FD_LIMIT,limit=0,seen=0;
    char *save=NULL;
    for (char *opt=strtok_r(options,",",&save);opt;opt=strtok_r(NULL,",",&save)) {
        char *v=strchr(opt,'=');
        if (!v) return -22;
        *v++=0;
        if (*v<'0' || *v>'9') return -22;
        char *end;
        unsigned long long n=strtoull(v,&end,!strcmp(opt,"rootmode")?8:10);
        if (*end || n>UINT32_MAX) return -22;
        unsigned bit;
        if (!strcmp(opt,"fd")) { bit=1; fd=n; }
        else if (!strcmp(opt,"rootmode")) { bit=2; if (!S_ISDIR(n)) return -22; }
        else if (!strcmp(opt,"user_id")) { bit=4; if (n!=UserUid()) return -1; }
        else if (!strcmp(opt,"group_id")) { bit=8; if (n!=UserGid()) return -1; }
        else if (!strcmp(opt,"max_read")) { bit=16; limit=n; }
        else return -22;
        if (seen&bit) return -22;
        seen|=bit;
    }
    if ((seen&15)!=15) return -22;
    return FuseBind(p->files,fd,(void *)r->rsi,r->r10&1,limit)<0?linux_error(errno):0;
}
