// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "user_fd.h"
#include "mapping.h"
#include "user.h"
#include "dev.h"
#include "kdriver.h"
#include "tty.h"
#include "heap.h"
#include "keyboard.h"
#include "thread.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { PIPE_CAPACITY = 4096 };
typedef struct {
    unsigned head, used;
    int readers, writers;
    unsigned char data[PIPE_CAPACITY];
} Pipe;

// One description per open or pipe endpoint. Duplicates share flags,
// offset and endpoint lifetime. Only close-on-exec belongs to the slot.
#include "inet.h"
typedef struct Description {
    int refs, handle, flags;
    const OsFileApi *backend;
    Pipe *pipe;
    UnixStream *socket;
    size_t offset;
    Endpoint *inet;
} Description;

static int fail(int code) {
    errno = code;
    return -1;
}

static int vacant(UserFd *table, int first) {
    for (int i = first; i < OS_FD_LIMIT; ++i)
        if (!table[i].file)
            return i;
    return fail(EMFILE);
}

static int install(UserFd *slot, int handle, int flags, const OsFileApi *backend, Pipe *pipe) {
    Description *d = HeapTryAlloc(sizeof *d);
    if (!d)
        return fail(ENOMEM);
    *d = (Description){1, handle, flags & (O_ACCMODE | O_APPEND | O_NONBLOCK), backend, pipe, NULL, 0, NULL};
    *slot = (UserFd){d, (flags & _FNOINHERIT) ? FD_CLOEXEC : 0};
    return 0;
}

static int drop(UserFd *slot) {
    Description *d = slot->file;
    *slot = (UserFd){0};
    if (--d->refs)
        return 0;
    int rc = 0;
    Pipe *q = d->pipe;
    if (q) {
        if ((d->flags & O_ACCMODE) == O_RDONLY)
            q->readers--;
        else
            q->writers--;
        if (!q->readers && !q->writers)
            free(q);
    } else if (d->handle<=-1-DEV_DRIVER) {
        int error=DriverClose(-1-d->handle);
        if (error) rc=fail(error);
    } else if (d->handle >= 3)
        rc = d->backend->Close(d->handle);
    if (d->inet) netClose(d->inet);
    if (d->socket) free(d->socket);
    free(d);
    return rc;
}

extern const OsFileApi NativeFiles;
extern int NativeFileControl(int,unsigned,uint64_t);
extern int NativeSameFile(int,int);

// POSIX byte ranges belong to the process, unlike flock on a description.
// [first,end) is half open. UINT64_MAX represents a lock through future EOF.
typedef struct {
    UserFd *owner;
    int handle,pid,write;
    uint64_t first,end;
} Record;
enum { MAX_LOCKS=256 };
static Record locks[MAX_LOCKS];
static unsigned lockCount;

void FdMoveLocks(UserFd *from,UserFd *to) {
    for (unsigned i=0;i<lockCount;i++)
        if (locks[i].owner==from) locks[i].owner=to;
}

static int closeSlot(UserFd *table,unsigned i) {
    Description *d=table[i].file;
    if (d->backend==&NativeFiles) {
        for (unsigned j=0;j<lockCount;) {
            if (locks[j].owner==table && NativeSameFile(d->handle,locks[j].handle))
                locks[j]=locks[--lockCount];
            else j++;
        }
    }
    return drop(table+i);
}

int FdRecordLock(UserFd *table,unsigned fd,unsigned op,OsRecordLock *r,int pid) {
    Description *d=table[fd].file;
    if (!d || d->backend!=&NativeFiles) return EBADF;
    if (!NativeSameFile(d->handle,d->handle)) return ENOTSUP;
    if ((unsigned)r->type>OS_UNLOCK || (r->type==OS_UNLOCK && op==OS_QUERY_LOCK)) return EINVAL;
    if (op!=OS_QUERY_LOCK && ((r->type==OS_WRITE_LOCK && (d->flags&O_ACCMODE)==O_RDONLY) ||
        (r->type==OS_READ_LOCK && (d->flags&O_ACCMODE)==O_WRONLY))) return EBADF;
    int64_t base=0,start,end;
    if (r->whence==SEEK_CUR) base=d->backend->Seek(d->handle,0,SEEK_CUR);
    else if (r->whence==SEEK_END) {
        struct stat st;
        if (d->backend->Fstat(d->handle,&st)<0) return errno;
        base=st.st_size;
    } else if (r->whence!=SEEK_SET) return EINVAL;
    if (base<0 || __builtin_add_overflow(base,r->start,&start) ||
        __builtin_add_overflow(start,r->length,&end)) return EOVERFLOW;
    if (start<0 || end<0) return EINVAL;
    Record want={table,d->handle,pid,r->type==OS_WRITE_LOCK,
                 start<end?start:end,!r->length?UINT64_MAX:(uint64_t)(start>end?start:end)};
    for (;;) {
        Record *conflict=NULL;
        if (r->type!=OS_UNLOCK) for (unsigned i=0;i<lockCount;i++) {
            Record *q=locks+i;
            if (q->owner!=table && (want.write || q->write) && q->first<want.end &&
                q->end>want.first && NativeSameFile(q->handle,want.handle) &&
                (!conflict || q->first<conflict->first)) conflict=q;
        }
        if (op==OS_QUERY_LOCK) {
            if (!conflict) r->type=OS_UNLOCK;
            else *r=(OsRecordLock){conflict->first,
                conflict->end==UINT64_MAX?0:conflict->end-conflict->first,
                conflict->write?OS_WRITE_LOCK:OS_READ_LOCK,SEEK_SET,conflict->pid,0};
            return 0;
        }
        if (!conflict) break;
        if (op!=OS_WAIT_LOCK) return EAGAIN;
        if (UserInterrupted()) return EINTR;
        ThreadYield();
        if (table[fd].file!=d) return EBADF;
    }
    // Build the replacement atomically. A split can add two ranges.
    Record next[MAX_LOCKS+2];
    unsigned n=0;
    for (unsigned i=0;i<lockCount;i++) {
        Record q=locks[i];
        if (q.owner!=table || !NativeSameFile(q.handle,want.handle) ||
            q.end<=want.first || q.first>=want.end) next[n++]=q;
        else {
            if (q.first<want.first) { next[n]=q; next[n++].end=want.first; }
            if (q.end>want.end) { next[n]=q; next[n++].first=want.end; }
        }
    }
    if (r->type!=OS_UNLOCK) {
        for (unsigned i=0;i<n;) {
            Record q=next[i];
            if (q.owner==table && q.write==want.write && (q.end==want.first || q.first==want.end)
                && NativeSameFile(q.handle,want.handle)) {
                if (q.end==want.first) want.first=q.first;
                else want.end=q.end;
                next[i]=next[--n];
            } else i++;
        }
        next[n++]=want;
    }
    if (n>MAX_LOCKS) return ENOLCK;
    memcpy(locks,next,n*sizeof(Record));
    lockCount=n;
    return 0;
}

// Negative handles below -1 encode device nodes. -1 belongs to pipes.
static int device(int h) {
    if (h>=0 && h<=2) return TtyCurrent()+1;
    return h<-1 ? -1-h : DEV_NONE;
}

int FdDevice(UserFd *table,uintptr_t fd,int *mode) {
    if (fd>=OS_FD_LIMIT || !table[fd].file) return -1;
    Description *d=table[fd].file;
    if (mode) *mode=d->flags&O_ACCMODE;
    return device(d->handle);
}

int FdIsConsole(UserFd *table,int fd) {
    if (fd<0 || fd>=OS_FD_LIMIT || !table[fd].file) return 0;
    return device(table[fd].file->handle)==(int)TtyCurrent()+1;
}

int FdInit(UserFd *table) {
    for (int i = 0; i < 3; ++i)
        if (install(table + i, i, i ? O_WRONLY : O_RDONLY, NULL, NULL))
            return -1;
    return 0;
}

// A window starts a separate terminal session. Inheriting the GUI's
// descriptions would share O_NONBLOCK with every other window.
int FdNewConsole(UserFd *table) {
    UserFd fresh[3]={0};
    int failed=FdInit(fresh);
    for (int i=0;i<3;i++) {
        if (failed) {
            if (fresh[i].file) drop(fresh+i);
        } else {
            if (table[i].file) closeSlot(table,i);
            table[i]=fresh[i];
        }
    }
    return failed;
}

void FdCopy(UserFd *to, const UserFd *from) {
    for (int i = 0; i < OS_FD_LIMIT; ++i) {
        to[i] = from[i];
        if (to[i].file)
            to[i].file->refs++;
    }
}

void FdCloseAll(UserFd *table, int execOnly) {
    for (int i = 0; i < OS_FD_LIMIT; ++i)
        if (table[i].file && (!execOnly || (table[i].flags & FD_CLOEXEC)))
            closeSlot(table,i);
}

int FdUnixPair(UserFd *table,const void *request,size_t length,UnixSink sink) {
    int fd=vacant(table,0);
    if (fd<0) return -1;
    UnixStream *socket=UnixPair(request,length,sink);
    if (!socket) return -1;
    if (install(table+fd,-1,O_RDWR|_FNOINHERIT,NULL,NULL)) {
        free(socket);
        return -1;
    }
    table[fd].file->socket=socket;
    return fd;
}

static int makePipe(UserFd *table, void *out) {
    int pair[2];
    pair[0] = vacant(table, 0);
    if (pair[0] < 0 || (pair[1] = vacant(table, pair[0] + 1)) < 0)
        return -1;
    Pipe *q = HeapTryAlloc(sizeof *q);
    if (!q)
        return fail(ENOMEM);
    *q = (Pipe){.readers = 1};
    if (install(table + pair[0], -1, O_RDONLY, NULL, q)) {
        free(q);
        return -1;
    }
    if (install(table + pair[1], -1, O_WRONLY, NULL, q)) {
        drop(table + pair[0]);
        return -1;
    }
    q->writers = 1;
    memcpy(out, pair, sizeof pair);
    return 0;
}

// Single CPU, cooperative scheduling. Never yield while modifying the ring.
// Writes up to PIPE_CAPACITY are atomic, including across the wrap point.
static int pipeIO(Description *d, unsigned char *buf, unsigned len, int writing) {
    Pipe *q = d->pipe;
    unsigned done = 0;
    while (done < len) {
        if (writing && !q->readers)
            return done ? (int)done : fail(EPIPE);
        if (!writing && !q->used && !q->writers)
            return 0;
        unsigned room = writing ? PIPE_CAPACITY - q->used : q->used;
        if (!room || (writing && len <= PIPE_CAPACITY && room < len)) {
            if (d->flags & O_NONBLOCK)
                return done ? (int)done : fail(EAGAIN);
            if (!done && UserInterrupted()) return fail(EINTR);
            ThreadYield();
            continue;
        }
        unsigned pos = writing ? (q->head + q->used) % PIPE_CAPACITY : q->head;
        unsigned n = room < len - done ? room : len - done;
        unsigned first = n < PIPE_CAPACITY - pos ? n : PIPE_CAPACITY - pos;
        if (writing) {
            memcpy(q->data + pos, buf + done, first);
            memcpy(q->data, buf + done + first, n - first);
            q->used += n;
            done += n;
        } else {
            memcpy(buf, q->data + pos, first);
            memcpy(buf + first, q->data, n - first);
            q->head = (pos + n) % PIPE_CAPACITY;
            q->used -= n;
            return n;
        }
    }
    return done;
}

intptr_t FdCall(const OsApi *api, UserFd *table, uintptr_t op, uintptr_t a, uintptr_t b, uintptr_t c) {
    if (op == SYS_PIPE)
        return makePipe(table, (void *)a);
    if (op == SYS_OPEN) {
        if ((b & O_ACCMODE) == O_ACCMODE)
            return fail(EINVAL);
        int fd = vacant(table, 0);
        if (fd < 0)
            return -1;
        int node=api->Spawn ? DevLookup((const char *)a) : DEV_NONE;
        if (node) {
            if (UserUid() && node<=TTY_COUNT && node!=TtyCurrent()+1) return fail(EACCES);
            if (node==DEV_MISSING) return fail(ENOENT);
            if ((node==DEV_FB || node==DEV_CARD) && !api->Screen.pixels) return fail(ENODEV);
            if (node==DEV_DIR || node==MNT_DIR || node==DRI_DIR) return fail(EISDIR);
            if ((b & (O_CREAT|O_EXCL))==(O_CREAT|O_EXCL)) return fail(EEXIST);
            if (node>=DEV_DRIVER) {
                int err=DriverOpen(node,b);
                if (err) return fail(err);
            }
            if (install(table+fd,-1-node,b,NULL,NULL)) {
                if (node>=DEV_DRIVER) DriverClose(node);
                return fail(ENOMEM);
            }
            return fd;
        }
        int h = api->Files->Open((char *)a, b, (int)c);
        if (h < 0)
            return -1;
        if (install(table + fd, h, b, api->Files, NULL)) {
            api->Files->Close(h);
            return fail(ENOMEM);
        }
        return fd;
    }
    if (a >= OS_FD_LIMIT || !table[a].file)
        return fail(EBADF);
    Description *d = table[a].file;
    int h = d->handle;
    int node=device(h);
    size_t bytes=(size_t)api->Screen.stride*api->Screen.height*4;
    switch (op) {
    case SYS_CLOSE:
        return closeSlot(table,a);
    case SYS_DUP:
    case SYS_DUP2: {
        if (op == SYS_DUP2 && b >= OS_FD_LIMIT)
            return fail(EBADF);
        int dst = op == SYS_DUP ? vacant(table, 0) : (int)b;
        if (dst < 0 || dst == (int)a)
            return dst;
        if (table[dst].file)
            closeSlot(table,dst);
        d->refs++;
        table[dst] = (UserFd){d, 0};
        return dst;
    }
    case SYS_FLOCK: case SYS_FTRUNCATE: case SYS_FCHMOD: case SYS_FMTIME: {
        if (h<3 || d->backend!=&NativeFiles) return fail(EBADF);
        for (;;) {
            int err=NativeFileControl(h,op,b);
            if (!err) return 0;
            if (op!=SYS_FLOCK || err!=EAGAIN || (b&4)) return fail(err);
            if (UserInterrupted()) return fail(EINTR);
            ThreadYield();
            if (table[a].file!=d) return fail(EBADF);
        }
    }
    case SYS_FCNTL:
        switch (b) {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            if (c >= OS_FD_LIMIT) return fail(EINVAL);
            int dst = vacant(table, (int)c);
            if (dst < 0) return -1;
            d->refs++;
            table[dst] = (UserFd){d, b == F_DUPFD_CLOEXEC ? FD_CLOEXEC : 0};
            return dst;
        }
        case F_GETFD:
            return table[a].flags;
        case F_SETFD:
            table[a].flags = c & FD_CLOEXEC;
            return 0;
        case F_GETFL:
            return d->flags;
        case F_SETFL:
            d->flags = (d->flags & O_ACCMODE) | (c & (O_NONBLOCK | O_APPEND));
            return 0;
        default:
            return fail(EINVAL);
        }
    case SYS_FSTAT:
        if (h >= 3)
            return d->backend->Fstat(h, (void *)b);
        if (node) return DevStat(node,(struct stat *)b);
        memset((void *)b, 0, sizeof(struct stat));
        ((struct stat *)b)->st_mode = (d->socket || d->inet) ? S_IFSOCK : d->pipe ? S_IFIFO : S_IFCHR;
        return 0;
    case SYS_SEEK:
        if (node>=DEV_DRIVER) {
            if (c!=SEEK_SET && c!=SEEK_CUR) return fail(ESPIPE);
            int64_t base=c==SEEK_CUR ? d->offset : 0;
            int64_t delta=(int64_t)b;
            if (delta < -base || delta>INT64_MAX-base) return fail(EINVAL);
            return d->offset=base+delta;
        }
        if (node==DEV_FB) {
            if (c!=SEEK_SET && c!=SEEK_CUR && c!=SEEK_END) return fail(EINVAL);
            size_t base=c==SEEK_SET ? 0 : c==SEEK_CUR ? d->offset : bytes;
            int64_t delta=(off_t)b;
            if (delta < -(int64_t)base || delta > (int64_t)bytes-(int64_t)base) return fail(EINVAL);
            return d->offset=base+delta;
        }
        return h < 3 ? fail(ESPIPE) : d->backend->Seek(h, (off_t)b, c);
    case SYS_SYNC:
        if (node==DEV_FB) return 0;
        if (MapFileSync(d)) return fail(EIO);
        return h < 3 ? fail(EINVAL) : d->backend->Sync(h);
    case SYS_READLINE:
    case SYS_WRITE:
    case SYS_READ: {
        int writing = op == SYS_WRITE;
        if ((d->flags & O_ACCMODE) == (writing ? O_RDONLY : O_WRONLY))
            return fail(EBADF);
        if (!c)
            return 0;
        if (d->inet) {
            OsInet req={.operation=writing?OS_SEND:OS_RECV,.buffer=b,.length=c>65535?65535:c};
            int rc=netIO(d->inet,&req);
            return rc<0 ? fail(-rc) : rc;
        }
        if (d->socket)
            return writing ? UnixWrite(d->socket,(void *)b,c) : UnixRead(d->socket,(void *)b,c);
        if (d->pipe)
            return pipeIO(d, (void *)b, c, writing);
        if (node>=DEV_DRIVER) {
            if (c>INT64_MAX-d->offset) return fail(EOVERFLOW);
            intptr_t rc=DriverIO(node,writing,(void *)b,c,d->offset);
            if (rc<0) return fail(rc>=-4095 ? -rc : EIO);
            if ((size_t)rc>c) return fail(EIO);
            d->offset+=rc;
            return rc;
        }
        if (node==DEV_CARD) return fail(EINVAL);
        if (node==DEV_FB) {
            if (!api->Screen.pixels) return fail(ENODEV);
            if (d->offset>=bytes) return writing ? fail(ENOSPC) : 0;
            if (c>bytes-d->offset) c=bytes-d->offset;
            unsigned char *pixels=(unsigned char *)api->Screen.pixels+d->offset;
            if (writing) memmove(pixels,(void *)b,c);
            else memmove((void *)b,pixels,c);
            d->offset+=c;
            return c;
        }
        if (node>=DEV_NULL) {
            if (writing) return c;
            if (node==DEV_NULL) return 0;
            if (node==DEV_ZERO) { memset((void *)b,0,c); return c; }
            return DevRandom((void *)b,c);
        }
        if (writing && node) {
            unsigned previous=TtyCurrent();
            if (node!=(int)previous+1) {
                if (!ConsoleAllocate(node-1)) return fail(ENOMEM);
                TtyBind(node-1);
            }
            // Console output does not yield. Restore the caller's backing
            // buffer before returning, without changing keyboard focus.
            char text[128];
            for (size_t pos = 0; pos < c;) {
                size_t n = 0;
                while (pos < c && n < sizeof text - 1) {
                    char ch = ((char *)b)[pos++];
                    if (!ch)
                        break;
                    text[n++] = ch;
                }
                text[n] = 0;
                if (n)
                    api->Print(text);
            }
            TtyBind(previous);
            return c;
        }
        if (writing) {
            if (h >= 3 && (d->flags & O_APPEND) && d->backend->Seek(h, 0, SEEK_END) < 0)
                return -1;
            off_t at=d->backend->Seek(h,0,SEEK_CUR);
            int n=d->backend->Write(h,(void *)b,c);
            if (n>0) MapWritten(d,at,(void *)b,n);
            return n;
        }
        if (node) {
            // Do not consume another session's input or steal its focus.
            if (node!=(int)TtyCurrent()+1) return fail(EIO);
            CHAR8 ch;
            if (op!=SYS_READLINE && UserConsoleRead()) return fail(EINTR);
            if (d->flags & O_NONBLOCK) {
                if (!KbdTryGetChar(&ch))
                    return fail(EAGAIN);
            } else if (op == SYS_READLINE) {
                size_t len = ConsoleReadLine((char *)b,c);
                if (len == SIZE_MAX-1) return fail(EINTR);
                if (len == SIZE_MAX) return 0;
                ((char *)b)[len] = '\n';
                return len+1;
            } else {
                for (;;) {
                    if (UserConsoleRead()) return fail(EINTR);
                    if (KbdTryGetChar(&ch)) break;
                    ThreadYield();
                }
                if (ch == 4 && !UserRaw()) return 0;
            }
            *(char *)b = ch == '\r' ? '\n' : ch;
            return 1;
        }
        if (MapFileSync(d)) return fail(EIO);
        return d->backend->Read(h, (void *)b, c);
    }
    default:
        return fail(ENOSYS);
    }
}

#include <poll.h>
short FdPoll(UserFd *table,int fd,short events) {
    if (fd<0) return 0;
    if (fd>=OS_FD_LIMIT || !table[fd].file) return POLLNVAL;
    Description *d=table[fd].file;
    int in=events&(POLLIN|POLLRDNORM),out=events&(POLLOUT|POLLWRNORM);
    if (d->inet) return netPoll(d->inet,in,out);
    if (d->socket) return UnixPoll(d->socket,in,out);
    Pipe *q=d->pipe;
    if (q) {
        if ((d->flags&O_ACCMODE)==O_RDONLY)
            return (q->used?in:0) | (q->writers?0:POLLHUP);
        return (q->used<PIPE_CAPACITY?out:0) | (q->readers?0:POLLERR);
    }
    int node=device(d->handle);
    if (node>=DEV_DRIVER) {
        if ((d->flags&O_ACCMODE)==O_RDONLY) events&=~out;
        if ((d->flags&O_ACCMODE)==O_WRONLY) events&=~in;
        return DriverPoll(node,events)&(events|POLLERR|POLLHUP);
    }
    if (node==DEV_CARD) return 0;
    if (node && node<DEV_NULL) {
        if ((d->flags&O_ACCMODE)==O_RDONLY) out=0;
        if ((d->flags&O_ACCMODE)==O_WRONLY || node!=TtyCurrent()+1 || !KbdReadable()) in=0;
    }
    return in|out;
}

int FdBacking(UserFd *table,int fd,UserFd *out) {
    if ((unsigned)fd>=OS_FD_LIMIT || !table[fd].file) return EBADF;
    Description *d=table[fd].file;
    if (d->handle<3) return ENODEV;
    if ((d->flags&O_ACCMODE)==O_WRONLY) return EACCES;
    d->refs++;
    *out=(UserFd){d,(d->flags&O_ACCMODE)==O_RDWR};
    return 0;
}
void FdRelease(UserFd *fd) { if (fd->file) drop(fd); }
void FdRetain(UserFd *fd) { fd->file->refs++; }

// The backend has no pread/pwrite. Preserve the shared open offset.
int FdPage(UserFd *fd,void *page,off_t offset,int write) {
    Description *d=fd->file;
    const OsFileApi *f=d->backend;
    int h=d->handle;
    struct stat st;
    if (f->Fstat(h,&st)<0) return EIO;
    if (offset>=st.st_size) return 0;
    size_t count=st.st_size-offset;
    if (count>4096) count=4096;
    off_t old=f->Seek(h,0,SEEK_CUR);
    if (old<0 || f->Seek(h,offset,SEEK_SET)<0) return EIO;
    int n=write?f->Write(h,page,count):f->Read(h,page,count);
    if (f->Seek(h,old,SEEK_SET)<0 || n!=(int)count) return EIO;
    return write && f->Sync(h)<0 ? EIO:0;
}

int FdInet(UserFd *table,unsigned fd,OsInet *req) {
    Description *d=table[fd].file;
    Endpoint *s=d?d->inet:NULL;
    if (req->operation>OS_UDP) return s?netIO(s,req):-EBADF;
    int dst=vacant(table,0);
    if (dst<0) return -EMFILE;
    Endpoint *created;
    int rc=netOpen(s,req,&created);
    if (rc<0) return rc;
    if (install(table+dst,-1,O_RDWR|O_NONBLOCK|_FNOINHERIT,NULL,NULL)) {
        netClose(created);
        return -ENOMEM;
    }
    table[dst].file->inet=created;
    return dst;
}
