// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <sys/utsname.h>

// Included after native_call so both personalities share the same access
// checks, blocking paths, descriptor lifetimes and process accounting.
static intptr_t linux_error(int e) {
    if (e>0 && e<=34) return -e;
    switch (e) {
    case ENOSYS: return -38;
    case ENODATA: return -61;
    case EOPNOTSUPP: return -95;
    case EPROTO: return -71;
    case ENAMETOOLONG: return -36;
    case ENOTEMPTY: return -39;
    case ELOOP: return -40;
    case EOVERFLOW: return -75;
    case ENOTSUP: return -95;
    case ETIMEDOUT: return -110;
    case EDEADLK: return -35;
    case ENOLCK: return -37;
    case ENOTSOCK: return -88;
    case EADDRINUSE: return -98;
    case EADDRNOTAVAIL: return -99;
    case ENETUNREACH: return -101;
    case ECONNRESET: return -104;
    case ENOBUFS: return -105;
    case ENOTCONN: return -107;
    case ECONNREFUSED: return -111;
    case EINPROGRESS: return -115;
    case EMSGSIZE: return -90;
    default: return -5;
    }
}

static intptr_t linux_call(UserProcess *p,unsigned op,uintptr_t a,uintptr_t b,uintptr_t c) {
    if (op==SYS_READ && a<OS_FD_LIMIT && c>1 && (!p->hasMode || (p->consoleMode.local&2)) && FdIsConsole(p->files,a)) {
        op=SYS_READLINE;
        if (c>4096) c=4096;
    }
    intptr_t rc=native_call(p,op,a,b,c);
    return rc<0?linux_error(p->error):rc;
}

static intptr_t linux_open(UserProcess *p,uintptr_t path,unsigned flags,unsigned mode,const char *resolved) {
    if (resolved) path=(uintptr_t)resolved;
    // Linux O_LARGEFILE and O_NOCTTY are implicit for these files.
    // O_PATH directory handles are used as bases for relative openat().
    if ((flags & 0x210000) == 0x210000) flags &= (0x10000|0x20000|0x80000);
    const unsigned supported=3|64|128|256|512|1024|2048|0x8000|0x10000|0x20000|0x80000;
    if ((flags&3)==3 || (flags&~supported)) return -22;
    unsigned f=(flags&3) | ((flags&64)?O_CREAT:0) | ((flags&128)?O_EXCL:0) |
        ((flags&512)?O_TRUNC:0) | ((flags&1024)?O_APPEND:0) |
        ((flags&2048)?O_NONBLOCK:0) | ((flags&0x80000)?0x40000:0) |
        ((flags&0x20000)?0x100000:0) | ((flags&0x10000)?0x200000:0);
    if ((flags&0x10000) && !(flags&3)) {
        if (!resolved && !stringOk(p,path,256)) return -14;
        char *names=HeapTryAlloc(1025*256);
        if (!names) return -12;
        int count=listNames((void *)path,names,1024);
        int fd=count<0?-1:FdDirectory(p->files,names,count,f,(void *)path);
        if (fd>=0) return fd;
        free(names);
        return linux_error(errno);
    }
    TranslatedArg arg={.resolved=resolved};
    int rc=checked_call(p,SYS_OPEN,path,f,mode&0777,&arg);
    return rc<0?linux_error(p->error):rc;
}

static intptr_t linux_vector(UserProcess *p,unsigned op,int fd,uintptr_t addr,size_t count) {
    struct Iovec { uintptr_t base,len; };
    if (count>1024) return -22;
#ifdef EDOS_FUSE
    if (FuseServer(p->files,fd)) {
        int rc=FuseVector(p->files,fd,p->root,addr,count,op==SYS_WRITE);
        return rc<0?linux_error(-rc):rc;
    }
#endif
    intptr_t total=0;
    for (size_t i=0;i<count;i++,addr+=sizeof(struct Iovec)) {
        struct Iovec vec;
        if (!VmmUserRange(p->root,addr,sizeof vec,0)) return total?total:-14;
        memcpy(&vec,(void *)addr,sizeof vec);
        if (!vec.len) continue;
        intptr_t n=linux_call(p,op,fd,vec.base,vec.len);
        if (n<0) return total?total:n;
        total+=n;
        if ((size_t)n<vec.len) break;
    }
    return total;
}

static uintptr_t linux_brk(UserProcess *p,uintptr_t addr) {
    AddressSpace *mm=p->mm;
    uintptr_t old=HEAP+mm->linuxBreak;
    if (addr<HEAP || addr>USER_HEAP_END) return old;
    size_t size=PAGE_ROUND(addr-HEAP);
    if (size>mm->heapSize && !native_call(p,SYS_ALLOC,size,HEAP,0)) return old;
    if (size<mm->heapSize && memoryBusy(p,HEAP+size,mm->heapSize-size)) return old;
    while (mm->heapSize>size) {
        mm->heapSize-=4096;
        VmmUnmapPage(p->root,HEAP+mm->heapSize);
    }
    mm->linuxBreak=addr-HEAP;
    return addr;
}

typedef struct {
    uint64_t dev,ino,nlink;
    uint32_t mode,uid,gid,pad;
    uint64_t rdev;
    int64_t size,blksize,blocks,atimeSec,atimeNs,mtimeSec,mtimeNs,ctimeSec,ctimeNs,unused[3];
} LinuxStat;
_Static_assert(sizeof(LinuxStat)==144,"Linux x86_64 stat");

static intptr_t linux_stat(UserProcess *p,unsigned op,uintptr_t pathOrFd,uintptr_t out,int nofollow,const char *resolved) {
    TranslatedArg arg={.resolved=resolved};
    if (checked_call(p,op,pathOrFd,0,nofollow,&arg)<0) return linux_error(p->error);
    const struct stat *st=&arg.st;
    LinuxStat result={
        .dev=st->st_dev,.ino=st->st_ino,.nlink=st->st_nlink,
        .mode=st->st_mode,.uid=st->st_uid,.gid=st->st_gid,.rdev=(uint16_t)st->st_rdev,
        .size=st->st_size,.blksize=st->st_blksize,.blocks=st->st_blocks,
        .atimeSec=st->st_atime,.mtimeSec=st->st_mtime,.ctimeSec=st->st_ctime
    };
    if (S_ISCHR(st->st_mode) && result.rdev && result.rdev<=TTY_COUNT) result.rdev+=0x400;
    if (!VmmUserRange(p->root,out,sizeof result,1)) return -14;
    memcpy((void *)out,&result,sizeof result);
    return 0;
}

static intptr_t linux_clock(UserProcess *p,unsigned op,int id,uintptr_t out) {
    TranslatedArg arg={0};
    if (id<0 || id>3) return -22;
    int clockId=id==0?CLOCK_REALTIME:id==1?CLOCK_MONOTONIC:id;
    if (checked_call(p,op,clockId,0,0,&arg)<0) return linux_error(p->error);
    if (!out && op==SYS_RES) return 0;
    int64_t result[2]={arg.time.tv_sec,arg.time.tv_nsec};
    if (!VmmUserRange(p->root,out,sizeof result,1)) return -14;
    memcpy((void *)out,result,sizeof result);
    return 0;
}

#include <asm/linux_signal.inc>
#include <asm/linux_socket.inc>

#ifdef EDOS_FUSE
#include <asm/linux_fuse.inc>
#endif
static intptr_t linux_syscall(UserProcess *p,uintptr_t nr,const ArchSyscallFrame *r) {
    // Only signature-compatible calls belong here. Zero is a hole, including
    // all unimplemented Linux calls whose numbers alias privileged EDOS calls.
    static const uint16_t direct[]={
        [0]=SYS_READ+1,[1]=SYS_WRITE+1,[3]=SYS_CLOSE+1,[7]=SYS_POLL+1,
        [8]=SYS_SEEK+1,[10]=SYS_MPROTECT+1,[11]=SYS_MUNMAP+1,
        [22]=SYS_PIPE+1,[26]=SYS_MSYNC+1,[32]=SYS_DUP+1,[33]=SYS_DUP2+1,
        [39]=SYS_GETPID+1,[57]=SYS_FORK+1,[59]=SYS_EXECVE+1,
        [60]=SYS_EXIT+1,[73]=SYS_FLOCK+1,[74]=SYS_SYNC+1,[75]=SYS_SYNC+1,[77]=SYS_FTRUNCATE+1,[80]=SYS_CHDIR+1,
        [82]=SYS_RENAME+1,[83]=SYS_MKDIR+1,[84]=SYS_RMDIR+1,[86]=SYS_LINK+1,[87]=SYS_UNLINK+1,
        [89]=SYS_READLINK+1,[90]=SYS_CHMOD+1,[91]=SYS_FCHMOD+1,
        [105]=SYS_SETUID+1,[106]=SYS_SETGID+1,
        [102]=SYS_GETUID+1,[104]=SYS_GETGID+1,[107]=SYS_GETEUID+1,
        [108]=SYS_GETEGID+1,[109]=SYS_SETPGID+1,[121]=SYS_GETPGID+1,[110]=SYS_GETPPID+1,[186]=SYS_GETTID+1,
        [218]=SYS_SET_TID_ADDRESS+1,
        [231]=SYS_EXIT_GROUP+1
    };
    uintptr_t a=r->rdi,b=r->rsi,c=r->rdx;
    if (nr<sizeof direct/sizeof *direct && direct[nr])
        return linux_call(p,direct[nr]-1,a,b,c);
    switch (nr) {
#ifdef EDOS_FUSE
    case 188: case 189: case 190: // setxattr, lsetxattr, fsetxattr
    case 191: case 192: case 193: // get
    case 194: case 195: case 196: // list
    case 197: case 198: case 199: { // remove
        unsigned op=(nr-188)/3;
        TranslatedArg arg={.xattr={
            .op=op,.by_fd=(nr-188)%3==2,.path=a,.fd=(int)a,.name=b,
            .value=op==OS_XLIST?b:c,
            .size=op==OS_XREMOVE?0:op==OS_XLIST?c:r->r10,
            .flags=op==OS_XSET?(unsigned)r->r8:0
        }};
        intptr_t rc=checked_call(p,SYS_XATTR,0,0,0,&arg);
        return rc<0?linux_error(p->error):rc;
    }
    case 165: return linuxFuseMount(p,r);
    case 166:
        if (b&~11ull) return -22;
        return linux_call(p,SYS_FUSE_UNMOUNT,a,0,0);
#endif
    case 293: { // pipe2, used by libuv for nonblocking wakeups
        if (b & ~0x80800ull) return -22;
        intptr_t rc=linux_call(p,SYS_PIPE,a,0,0);
        if (rc<0) return rc;
        int *pair=(int *)a;
        for (unsigned i=0;i<2;i++) {
            if (b&0x80000) linux_call(p,SYS_FCNTL,pair[i],F_SETFD,FD_CLOEXEC);
            if (b&0x800) linux_call(p,SYS_FCNTL,pair[i],F_SETFL,O_NONBLOCK);
        }
        return 0;
    }
    case 2: return linux_open(p,a,b,c,NULL);
    case 4: case 6: return linux_stat(p,SYS_STAT,a,b,nr==6,NULL);
    case 5: return linux_stat(p,SYS_FSTAT,a,b,0,NULL);
    case 9: {
        TranslatedArg arg={.map={.addr=a,.length=b,.prot=c,.flags=r->r10&~0x1800u,.fd=r->r8,.offset=r->r9}};
        intptr_t result=checked_call(p,SYS_MMAP,0,0,0,&arg);
        return result<0?linux_error(p->error):result;
    }
    case 12: return linux_brk(p,a);
    case 111: return p->slot->pgid;
    case 127: case 128: case 129: case 130: case 131: case 297:
    case 13: case 14: case 15: case 62: case 200: case 234:
        return linuxSignalCall(p,nr,r);
    case 56: case 202: {
        TranslatedArg arg;
        if (nr==56) {
            if ((a&255) && (a&255)!=17) return -22;
            arg.clone=(OsClone){.flags=(a&~255ull)|((a&255)?SIGCHLD:0),
                .stack=b,.ptid=c,.ctid=r->r10,.tls=r->r8};
        } else {
            arg.futex=(OsFutex){.addr=a,.op=b,.val=c,.timeout=r->r10,.addr2=r->r8,.val3=r->r9};
        }
        intptr_t rc=checked_call(p,nr==56?SYS_CLONE:SYS_FUTEX,0,0,0,&arg);
        return rc<0?linux_error(p->error):rc;
    }
    case 23: case 270: { // select / pselect6
        OsSelect sets={.read=b,.write=c,.except=r->r10,.timeout=r->r8};
        uint64_t old=p->linuxMask;
        if (nr==270 && r->r9) {
            uintptr_t mask[2];
            if (!VmmUserRange(p->root,r->r9,sizeof mask,0)) return -14;
            memcpy(mask,(void *)r->r9,sizeof mask);
            if (mask[0]) {
                if (mask[1]!=8) return -22;
                if (!VmmUserRange(p->root,mask[0],8,0)) return -14;
                linuxMask(p,*(uint64_t *)mask[0]);
            }
        }
        int rc=UserSelectTimed(p->root,p->files,(int)a,&sets,nr==270);
        if (p->linuxMask!=old) linuxMask(p,old);
        return rc<0?linux_error(-rc):rc;
    }
    case 16: {
        if (a>=OS_FD_LIMIT || !p->files[a].file) return -9;
        if (b==0x5421) { /* FIONBIO */
            if (!VmmUserRange(p->root,c,sizeof(int),0)) return -14;
            intptr_t flags=linux_call(p,SYS_FCNTL,a,F_GETFL,0);
            if (flags<0) return flags;
            return linux_call(p,SYS_FCNTL,a,F_SETFL,
                *(int *)c ? flags|O_NONBLOCK : flags&~O_NONBLOCK);
        }
#ifdef EDOS_FUSE
        if (b==0x8004e500u && FuseServer(p->files,a)) {
            if (!VmmUserRange(p->root,c,4,0)) return -14;
            int rc=FuseClone(p->files,a,*(unsigned *)c);
            return rc<0?linux_error(-rc):rc;
        }
#endif
        if (b!=0x5413 || !FdIsConsole(p->files,a)) return linux_call(p,SYS_IOCTL,a,(unsigned)b,c);
        unsigned dims=ConsoleDimensions();
        uint16_t width=dims>>16,height=dims;
        if (TtyCurrent()>=TTY_COUNT || width<8 || height<16) {
            width=WT_COLS*8;
            height=WT_ROWS*16;
        }
        uint16_t win[4]={height/16,width/8,width,height};
        if (!VmmUserRange(p->root,c,sizeof win,1)) return -14;
        memcpy((void *)c,win,sizeof win);
        return 0;
    }
    case 17: {
        if (c>INT32_MAX || (int64_t)r->r10<0) return -22;
        if (c && !VmmUserRange(p->root,b,c,1)) return -14;
        int rc=FdPread(p->files,a,(void *)b,c,r->r10);
        return rc<0?linux_error(-rc):rc;
    }
    case 217: {
        if (c>INT32_MAX) return -22;
        if (!VmmUserRange(p->root,b,c,1)) return -14;
        int n=FdGetdents64(p->files,a,(void *)b,c);
        return n<0?linux_error(-n):n;
    }
    case 19: case 20: return linux_vector(p,nr==19?SYS_READ:SYS_WRITE,a,b,c);
    case 24: ThreadYield(); return 0;
    case 25: { // mremap, including musl's main-thread stack probe
        if ((a&4095) || !b || !c || b>USER_END-USER_BASE || c>USER_END-USER_BASE) return -22;
        if (!VmmUserRange(p->root,a,b,0)) return -14;
        if (r->r10) return -38;
        if (PAGE_ROUND(b)==PAGE_ROUND(c)) return a;
        if (c>b) return -12; // no in-place extension of existing mappings
        intptr_t rc=linux_call(p,SYS_MUNMAP,a+PAGE_ROUND(c),PAGE_ROUND(b)-PAGE_ROUND(c),0);
        return rc<0?rc:(intptr_t)a;
    }
    case 97: case 302: {
        if (nr==302) {
            if (a && a!=(unsigned)p->slot->tgid) return -3;
            if (c) return -1;
            a=b; b=r->r10;
        }
        uint64_t limit=a==3?p->stack:a==7?OS_FD_LIMIT:0;
        if (!limit) return -22;
        uint64_t pair[2]={limit,limit};
        if (!VmmUserRange(p->root,b,sizeof pair,1)) return -14;
        memcpy((void *)b,pair,sizeof pair);
        return 0;
    }
    case 35: {
        int64_t ts[2];
        if (!VmmUserRange(p->root,a,sizeof ts,0)) return -14;
        memcpy(ts,(void *)a,sizeof ts);
        if (ts[1]<0 || ts[1]>=1000000000) return -22;
        TranslatedArg arg={.sleep.request={ts[0],ts[1]}};
        if (checked_call(p,SYS_SLEEP,0,0,0,&arg)==0) return 0;
        if (p->error==EINTR && b) {
            ts[0]=arg.sleep.remaining.tv_sec;
            ts[1]=arg.sleep.remaining.tv_nsec;
            if (!VmmUserRange(p->root,b,sizeof ts,1)) return -14;
            memcpy((void *)b,ts,sizeof ts);
        }
        return linux_error(p->error);
    }
    case 54: case 55: return linuxSockopt(p,nr==55,r);
    case 41: case 42: case 43: case 44: case 45: case 48:
    case 49: case 50: case 51: case 52: case 53: case 288:
        return linuxSocket(p,nr,r);
    case 61: return r->r10?-38:linux_call(p,SYS_WAITPID,a,b,c);
    case 63: {
        struct { struct utsname info; char domain[65]; } uts={0};
        uname(&uts.info);
        strcpy(uts.info.sysname,"Linux");
        /* glibc checks the emulated Linux kernel ABI floor at startup. */
        strcpy(uts.info.release,"3.2.0-efi64dos");
        if (!VmmUserRange(p->root,a,sizeof uts,1)) return -14;
        memcpy((void *)a,&uts,sizeof uts);
        return 0;
    }
    case 72: {
        if (b==0 || b==1 || b==2 || b==1030)
            return linux_call(p,SYS_FCNTL,a,b==1030?F_DUPFD_CLOEXEC:b,c);
        if (b==3) {
            intptr_t flags=linux_call(p,SYS_FCNTL,a,F_GETFL,0);
            if (flags<0) return flags;
            return (flags&3)|((flags&O_APPEND)?1024:0)|((flags&O_NONBLOCK)?2048:0);
        }
        if (b==4) return linux_call(p,SYS_FCNTL,a,F_SETFL,
            ((c&1024)?O_APPEND:0)|((c&2048)?O_NONBLOCK:0));
        return -22;
    }
    case 21: {
        if (!stringOk(p,a,256)) return -14;
        if (b&~7ull) return -22;
#ifdef EDOS_FUSE
        if (DevLookup((void *)a)==DEV_FUSE) return (b&1)?-13:0;
        if (FusePath((void *)a)) {
            struct stat st;
            if (FuseStat((void *)a,&st)<0) return linux_error(errno);
            if ((b&1) && !S_ISDIR(st.st_mode)) return -13;
            return 0;
        }
#endif
        int err=FsAccess((void *)a,b,0);
        return err?linux_error(err):0;
    }
    case 92: case 93: case 94: {
        int uid=(int)b,gid=(int)c;
        if (uid < -1 || uid>=65535 || gid < -1 || gid>=65535) return -22;
        if (nr!=93) return linux_call(p,SYS_CHOWN,a,(uint16_t)uid,(uint16_t)gid);
        int rc=FdCall(&p->api,p->files,SYS_CHOWN,a,((uint64_t)(unsigned)uid<<32)|(unsigned)gid,0);
        return rc<0?linux_error(errno):0;
    }
    case 79: {
        char path[256];
        if (!getcwd(path,sizeof path)) return linux_error(errno);
        size_t n=strlen(path)+1;
        if (n>b) return -34;
        if (!VmmUserRange(p->root,a,n,1)) return -14;
        memcpy((void *)a,path,n);
        return n;
    }
    case 158:
        if (a<0x1001 || a>0x1004) return -22;
        return linux_call(p,SYS_ARCH_PRCTL,a,b,0);
    case 228: case 229: return linux_clock(p,nr==228?SYS_TIME:SYS_RES,a,b);
    case 257: case 262: case 263: {
        if (!stringOk(p,b,256)) return -14;
        if (nr==262 && (r->r10&~0x1100ull)) return -22;
        if (!*(char *)b)
            return nr==262 && (r->r10&0x1000)?linux_stat(p,SYS_FSTAT,a,c,0,NULL):-2;
        char path[256];
        const char *resolved=NULL;
        if ((int)a!=-100 && *(char *)b!='/') {
            int rc=FdRelative(p->files,a,(void *)b,path);
            if (rc<0) return rc;
            resolved=path;
        }
        if (nr==257) return linux_open(p,b,c,r->r10,resolved);
        if (nr==262) return linux_stat(p,SYS_STAT,b,c,!!(r->r10&0x100),resolved);
        if (c&~0x200ull) return -22;
        TranslatedArg arg={.resolved=resolved};
        int rc=checked_call(p,c?SYS_RMDIR:SYS_UNLINK,b,0,0,&arg);
        return rc<0?linux_error(p->error):rc;
    }
    case 318:
        if (c&~3ull) return -22;
        if (b>4096) b=4096;
        if (!b) return 0;
        if (!VmmUserRange(p->root,a,b,1)) return -14;
        int n=DevRandom((void *)a,b);
        return n<0?linux_error(errno):n;
    default: return -38;
    }
}
