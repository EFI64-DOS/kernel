// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Included by user_fd.c. Native syscalls run serialized until ThreadYield.
// No user address crosses into the daemon. Each mount owns a bounded mailbox.
#include "clock.h"
#include "vmm.h"
#include "fuse_kernel.h"

enum { FUSE_CHUNK=4096, XATTR_LIMIT=65536, MAX_MOUNTS=16 };
enum { MAIL_IDLE, MAIL_READY, MAIL_SENT, MAIL_DONE };
typedef struct FuseMount {
    struct FuseMount *next;
    char path[256];
    unsigned refs, state, dead, ro, limit, busy;
    unsigned owner, channels, linuxWire;
    uint64_t sequence;
    union {
        struct fuse_in_header in;
        struct fuse_out_header out;
        unsigned char bytes[XATTR_LIMIT+384];
    } mail;
} FuseMount;
static FuseMount *mounts;
static unsigned allocatedMounts;

static void fusePut(FuseMount *m) {
    if (!--m->refs) { allocatedMounts--; free(m); }
}
static void detach(FuseMount *m) {
    if (m->dead) return;
    FuseMount **p=&mounts;
    while (*p && *p!=m) p=&(*p)->next;
    if (*p) *p=m->next;
    m->dead=1;
}
static FuseMount *findMount(const char *path) {
    for (FuseMount *m=mounts;m;m=m->next) {
        size_t n=strlen(m->path);
        if (!strncasecmp(path,m->path,n) && (!path[n] || path[n]=='/')) return m;
    }
    return NULL;
}
int FusePath(const char *path) {
    char full[256];
    return mounts && FsResolvePath(path,full) && findMount(full);
}

static void queueFuse(FuseMount *m,unsigned op,uint64_t ino,const void *arg,unsigned len,
                      const void *data,unsigned bytes) {
    struct fuse_in_header *h=&m->mail.in;
    *h=(struct fuse_in_header){.len=sizeof *h+len+bytes,.opcode=op,.unique=++m->sequence,
        .nodeid=ino,.uid=UserUid(),.gid=UserGid(),.pid=UserPid()};
    if (len) memcpy(h+1,arg,len);
    if (bytes) memcpy(m->mail.bytes+sizeof *h+len,data,bytes);
    m->state=MAIL_READY;
}

int FuseServer(UserFd *table,unsigned fd) {
    return fd<OS_FD_LIMIT && table[fd].file && table[fd].file->server;
}

int FuseClone(UserFd *table,unsigned dst,unsigned src) {
    if (!FuseServer(table,dst) || !FuseServer(table,src)) return -EBADF;
    Description *d=table[dst].file;
    FuseMount *m=table[src].file->mount;
    if (d->mount || !m || m->dead) return -EINVAL;
    if (m->owner!=UserUid()) return -EPERM;
    d->mount=m;
    m->refs++;
    m->channels++;
    return 0;
}

static int attachFuse(Description *server,const char *path,unsigned ro,unsigned limit,int linuxWire) {
    char full[256];
    if (!FsResolvePath(path,full)) return fail(ENOENT);
    if (findMount(full) || server->mount) return fail(EBUSY);
    // tmpfs enforces sticky parent permissions. Never overlay system paths.
    if (strncasecmp(full,"C:/tmp/",7) || !full[7] || strchr(full+7,'/')) return fail(EINVAL);
    FsDirEntry dir,child;
    if (!FsFindPath((CHAR8 *)full,&dir)) return fail(ENOENT);
    if (!dir.IsDirectory) return fail(ENOTDIR);
    if (UserUid() && (dir.uid!=UserUid() || FsAccess(full,3,0))) return fail(EACCES);
    if (FsListDir(&dir,&child,1)) return fail(ENOTEMPTY);
    if (allocatedMounts>=MAX_MOUNTS) return fail(ENOSPC);
    FuseMount *m=HeapTryAlloc(sizeof *m);
    if (!m) return fail(ENOMEM);
    allocatedMounts++;
    memset(m,0,sizeof *m);
    m->owner=UserUid();
    m->linuxWire=linuxWire;
    m->refs=m->channels=1;
    m->limit=limit && limit<FUSE_CHUNK ? limit : FUSE_CHUNK;
    m->ro=ro;
    strcpy(m->path,full);
    m->next=mounts;
    mounts=m;
    server->mount=m;
    struct fuse_init_in init={.major=7,.minor=31,.flags=FUSE_BIG_WRITES};
    queueFuse(m,FUSE_INIT,0,&init,16,NULL,0);
    return 0;
}

int FuseBind(UserFd *table,int fd,const char *path,unsigned ro,unsigned limit) {
    if (!FuseServer(table,fd)) return fail(EBADF);
    return attachFuse(table[fd].file,path,ro,limit,1);
}

int FuseControl(UserFd *table,const char *path,int unmount,unsigned ro,unsigned limit) {
    if (unmount) {
        char full[256];
        if (!FsResolvePath(path,full)) return fail(ENOENT);
        FuseMount *m=findMount(full);
        if (!m || strcasecmp(full,m->path)) return fail(EINVAL);
        if (UserUid() && m->owner!=UserUid()) return fail(EPERM);
        detach(m);
        return 0;
    }
    int fd=vacant(table,3);
    if (fd<0 || install(table+fd,-1,O_RDWR|_FNOINHERIT,NULL,NULL)) return -1;
    Description *d=table[fd].file;
    d->server=1;
    if (attachFuse(d,path,ro,limit,0)<0) {
        drop(table+fd);
        return -1;
    }
    return fd;
}

static int serverIO(Description *d,void *buf,size_t n,int writing) {
    FuseMount *m=d->mount;
    if (!writing) {
        while (!m->dead && m->state!=MAIL_READY) {
            if (d->flags&O_NONBLOCK) return fail(EAGAIN);
            if (UserInterrupted()) return fail(EINTR);
            ThreadYield();
        }
        if (m->dead) return fail(ENODEV);
        unsigned size=m->mail.in.len;
        if (n<size) return fail(EINVAL);
        memcpy(buf,m->mail.bytes,size);
        m->state=m->mail.in.opcode==FUSE_FORGET ? MAIL_IDLE : MAIL_SENT;
        return size;
    }
    if (m->dead) return fail(ENODEV);
    if (n<sizeof(struct fuse_out_header) || n>sizeof m->mail) return fail(EINVAL);
    struct fuse_out_header h;
    memcpy(&h,buf,sizeof h);
    if (m->state!=MAIL_SENT || h.unique!=m->sequence) return fail(ENOENT);
    if (h.len!=n || h.error>0 || h.error < -4095) return fail(EINVAL);
    if (m->mail.in.opcode==FUSE_INIT) {
        struct fuse_init_out init;
        if (h.error || n<sizeof h+sizeof init) { detach(m); return fail(EPROTO); }
        memcpy(&init,(char *)buf+sizeof h,sizeof init);
        if (init.major!=7 || init.minor<23) { detach(m); return fail(EPROTO); }
        if (init.max_write && init.max_write<m->limit) m->limit=init.max_write;
        m->state=MAIL_IDLE;
    } else {
        memcpy(m->mail.bytes,buf,n);
        if (m->linuxWire) {
            switch (-h.error) {
            case 38: h.error=-ENOSYS; break;
            case 95: h.error=-ENOTSUP; break;
            case 36: h.error=-ENAMETOOLONG; break;
            case 39: h.error=-ENOTEMPTY; break;
            case 40: h.error=-ELOOP; break;
            case 75: h.error=-EOVERFLOW; break;
            case 110: h.error=-ETIMEDOUT; break;
            }
        }
        m->mail.out=h;
        m->state=MAIL_DONE;
    }
    return n;
}

// Keep the mailbox reserved through reply validation and copyout.
static int exchange(FuseMount *m,unsigned op,uint64_t ino,const void *arg,unsigned len,
                    const void *data,unsigned bytes,void *out,unsigned min,unsigned max) {
    if (len+bytes+sizeof(struct fuse_in_header)>sizeof m->mail) return -EINVAL;
    unsigned start=ClockUptimeMs();
    while (!m->dead && (m->busy || m->state!=MAIL_IDLE)) {
        if (ClockUptimeMs()-start>=10000) return -ETIMEDOUT;
        ThreadYield();
    }
    if (m->dead) return -ENODEV;
    queueFuse(m,op,ino,arg,len,data,bytes);
    if (op==FUSE_FORGET) return 0;
    m->busy=1;
    start=ClockUptimeMs();
    while (!m->dead && m->state!=MAIL_DONE) {
        if (ClockUptimeMs()-start>=10000) { detach(m); break; }
        ThreadYield();
    }
    if (m->dead) return -ENODEV;
    struct fuse_out_header *h=&m->mail.out;
    int rc=h->error;
    if (!rc) {
        unsigned size=h->len-sizeof *h;
        if (size<min || size>max) rc=-EIO;
        else {
            if (size) memcpy(out,h+1,size);
            rc=size;
        }
    }
    m->state=MAIL_IDLE;
    m->busy=0;
    return rc;
}
#define RPC(m,op,id,in,out) exchange(m,op,id,&(in),sizeof(in),NULL,0,&(out),sizeof(out),sizeof(out))
static void forget(FuseMount *m,uint64_t id) {
    struct fuse_forget_in arg={1};
    if (id>1) exchange(m,FUSE_FORGET,id,&arg,sizeof arg,NULL,0,NULL,0,0);
}
static int attributes(FuseMount *m,uint64_t id,struct stat *st) {
    struct fuse_getattr_in in={0};
    struct fuse_attr_out out;
    int r=RPC(m,FUSE_GETATTR,id,in,out);
    if (r<0) return r;
    memset(st,0,sizeof *st);
    st->st_mode=out.attr.mode;
    st->st_ino=id;
    st->st_uid=out.attr.uid;
    st->st_gid=out.attr.gid;
    st->st_size=out.attr.size;
    st->st_nlink=out.attr.nlink;
    st->st_atime=out.attr.atime;
    st->st_mtime=out.attr.mtime;
    st->st_ctime=out.attr.ctime;
    st->st_blksize=4096;
    st->st_blocks=out.attr.blocks;
    return 0;
}
static int resolveFuse(const char *path,Description *d) {
    char full[256];
    if (!FsResolvePath(path,full)) return -ENOENT;
    FuseMount *m=findMount(full);
    if (!m) return -ENODEV;
    if (UserUid()!=m->owner) return -EACCES;
    m->refs++;
    d->mount=m;
    d->ino=1;
    char *s=full+strlen(m->path);
    while (*s) {
        char *name=++s;
        while (*s && *s!='/') ++s;
        char sep=*s;
        *s=0;
        struct fuse_entry_out e;
        int r=exchange(m,FUSE_LOOKUP,d->ino,name,strlen(name)+1,NULL,0,&e,sizeof e,sizeof e);
        forget(m,d->ino);
        d->ino=0;
        if (r<0 || e.nodeid<=1) return r<0?r:-ENOENT;
        d->ino=e.nodeid;
        *s=sep;
    }
    return 0;
}
static int closeFuse(Description *d) {
    FuseMount *m=d->mount;
    if (!m) return 0;
    int status=0;
    if (d->server) { if (!--m->channels) detach(m); }
    else {
        if (d->opened) {
            if (!d->dir && (d->flags&O_ACCMODE)!=O_RDONLY) {
                struct fuse_flush_in flush={.fh=d->fh};
                status=exchange(m,FUSE_FLUSH,d->ino,&flush,sizeof flush,NULL,0,NULL,0,0);
                if (status==-ENOSYS) status=0;
            }
            struct fuse_release_in rel={.fh=d->fh,.flags=d->flags&O_ACCMODE};
            exchange(m,d->dir?FUSE_RELEASEDIR:FUSE_RELEASE,d->ino,&rel,sizeof rel,NULL,0,NULL,0,0);
        }
        forget(m,d->ino);
    }
    fusePut(m);
    return status;
}
int FuseStat(const char *path,struct stat *st) {
    Description d={0};
    int r=resolveFuse(path,&d);
    if (!r) r=attributes(d.mount,d.ino,st);
    closeFuse(&d);
    return r<0 ? fail(-r) : 0;
}
static int resizeFuse(Description *d,uint64_t size) {
    if (d->mount->ro) return -EROFS;
    if ((d->flags&O_ACCMODE)==O_RDONLY) return -EBADF;
    struct fuse_setattr_in in={.valid=FATTR_SIZE|FATTR_FH,.fh=d->fh,.size=size};
    struct fuse_attr_out out;
    int r=RPC(d->mount,FUSE_SETATTR,d->ino,in,out);
    return r<0?r:0;
}

// Resolve the parent independently so the new name needs no existing inode.
// Clients use the native fcntl constants even when the server is Linux.
static unsigned wireFlags(FuseMount *m,unsigned f) {
    if (!m->linuxWire) return f;
    return (f&O_ACCMODE) | (f&O_APPEND?1024:0) | (f&O_EXCL?128:0) |
           (f&O_CREAT?64:0) | (f&O_NONBLOCK?2048:0);
}
static int changeFuse(const char *path,unsigned op,unsigned mode,Description *created) {
    char full[256];
    if (!FsResolvePath(path,full)) return -ENOENT;
    char *name=strrchr(full,'/');
    if (!name || !name[1]) return -EINVAL;
    *name++=0;
    if (!findMount(full)) return -EBUSY;
    Description parent={0};
    int r=resolveFuse(full,&parent);
    FuseMount *m=parent.mount;
    if (!r && m->ro) r=-EROFS;
    if (!r) {
        unsigned n=strlen(name)+1;
        if (op==FUSE_CREATE) {
            struct fuse_create_in in={.mode=S_IFREG|(mode&0777),.flags=wireFlags(m,created->flags&(O_ACCMODE|O_APPEND|O_EXCL|O_CREAT))};
            struct { struct fuse_entry_out entry; struct fuse_open_out file; } reply;
            r=exchange(m,op,parent.ino,&in,sizeof in,name,n,&reply,sizeof reply,sizeof reply);
            if (r>=0 && reply.entry.nodeid<=1) r=-EIO;
            if (r>=0) {
                m->refs++;
                created->mount=m;
                created->ino=reply.entry.nodeid;
                created->fh=reply.file.fh;
                created->opened=1;
            }
        } else if (op==FUSE_MKDIR) {
            struct fuse_mkdir_in in={.mode=S_IFDIR|(mode&0777)};
            struct fuse_entry_out e;
            r=exchange(m,op,parent.ino,&in,sizeof in,name,n,&e,sizeof e,sizeof e);
            if (r>=0) forget(m,e.nodeid);
        } else r=exchange(m,op,parent.ino,name,n,NULL,0,NULL,0,0);
    }
    closeFuse(&parent);
    return r<0?r:0;
}
int FuseChange(const char *path,unsigned op,unsigned mode) {
    int r=changeFuse(path,op==SYS_MKDIR?FUSE_MKDIR:op==SYS_RMDIR?FUSE_RMDIR:FUSE_UNLINK,mode,NULL);
    return r<0?fail(-r):0;
}
static int openFuse(Description *d,const char *path,int flags,int dir,unsigned mode) {
    int r=resolveFuse(path,d);
    if (r==-ENOENT && (flags&O_CREAT) && d->mount) {
        closeFuse(d);
        d->mount=NULL;
        return changeFuse(path,FUSE_CREATE,mode,d);
    }
    if (r<0) return r;
    d->dir=dir;
    if (!dir && d->mount->ro && ((flags&O_ACCMODE)!=O_RDONLY || flags&O_TRUNC)) return -EROFS;
    if ((flags&(O_CREAT|O_EXCL))==(O_CREAT|O_EXCL)) return -EEXIST;
    struct fuse_open_in in={.flags=wireFlags(d->mount,flags&(O_ACCMODE|O_APPEND|O_NONBLOCK))};
    struct fuse_open_out out;
    r=RPC(d->mount,dir?FUSE_OPENDIR:FUSE_OPEN,d->ino,in,out);
    if (r<0 && r!=-ENOSYS) return r;
    d->opened=r>=0;
    d->fh=d->opened?out.fh:0;
    return flags&O_TRUNC?resizeFuse(d,0):0;
}
static int fileIO(Description *d,void *buf,size_t n,int writing) {
    FuseMount *m=d->mount;
    if (d->server) return serverIO(d,buf,n,writing);
    unsigned size=n>m->limit?m->limit:n;
    int r;
    if (writing) {
        if (m->ro) return fail(EROFS);
        if (d->flags&O_APPEND) {
            struct stat st;
            r=attributes(m,d->ino,&st);
            if (r<0) return fail(-r);
            d->offset=st.st_size;
        }
        struct fuse_write_in in={.fh=d->fh,.offset=d->offset,.size=size};
        struct fuse_write_out out;
        r=exchange(m,FUSE_WRITE,d->ino,&in,sizeof in,buf,size,&out,sizeof out,sizeof out);
        if (r>=0) r=out.size<=size?(int)out.size:-EIO;
    } else {
        struct fuse_read_in in={.fh=d->fh,.offset=d->offset,.size=size};
        r=exchange(m,FUSE_READ,d->ino,&in,sizeof in,NULL,0,buf,0,size);
    }
    if (r<0) return fail(-r);
    d->offset+=r;
    return r;
}
int FuseList(const char *path,char *out,unsigned capacity) {
    Description d={0};
    int r=openFuse(&d,path,O_RDONLY,1,0);
    unsigned count=0;
    char *buf=r<0?NULL:HeapTryAlloc(FUSE_CHUNK);
    if (!buf && r>=0) r=-ENOMEM;
    uint64_t off=0;
    unsigned entries=0;
    while (r>=0 && count<capacity) {
        struct fuse_read_in in={.fh=d.fh,.offset=off,.size=FUSE_CHUNK};
        r=exchange(d.mount,FUSE_READDIR,d.ino,&in,sizeof in,NULL,0,buf,0,FUSE_CHUNK);
        if (r<=0) break;
        unsigned pos=0;
        while (pos<(unsigned)r && count<capacity) {
            struct fuse_dirent *e=(void *)(buf+pos);
            if (++entries>capacity+2 || r-pos<FUSE_NAME_OFFSET || !e->namelen || e->namelen>255 ||
                FUSE_DIRENT_SIZE(e)>r-pos || e->off==off || memchr(e->name,0,e->namelen) ||
                memchr(e->name,'/',e->namelen)) { r=-EIO; break; }
            off=e->off;
            pos+=FUSE_DIRENT_SIZE(e);
            if ((e->namelen==1 && e->name[0]=='.') ||
                (e->namelen==2 && !memcmp(e->name,"..",2))) continue;
            memcpy(out+count*256,e->name,e->namelen);
            out[count++*256+e->namelen]=0;
        }
    }
    free(buf);
    closeFuse(&d);
    return r<0?fail(-r):(int)count;
}
#undef RPC

// Linux libfuse sends the header and payload in separate iovecs. Validate
// the entire vector before consuming one message, and recheck after waiting.
int FuseVector(UserFd *table,unsigned fd,uint64_t root,uintptr_t addr,size_t count,int writing) {
    struct Vec { uintptr_t address,length; };
    if (!count) return 0;
    Description *d=table[fd].file;
    if (!d->mount) return -EPERM;
    if (!VmmUserRange(root,addr,count*sizeof(struct Vec),0)) return -EFAULT;
    struct Vec *v=HeapTryAlloc(count*sizeof *v);
    if (!v) return -ENOMEM;
    memcpy(v,(void *)addr,count*sizeof *v);
    size_t total=0,cap=sizeof d->mount->mail;
    int rc=-EINVAL;
    for (size_t i=0;i<count;i++) {
        if (v[i].length>INT32_MAX-total) goto done;
        if (v[i].length && !VmmUserRange(root,v[i].address,v[i].length,!writing)) {
            rc=-EFAULT;
            goto done;
        }
        total+=v[i].length;
    }
    if (total>cap && writing) goto done;
    if (total>cap) total=cap;
    unsigned char *buf=HeapTryAlloc(total);
    if (!buf) { rc=-ENOMEM; goto done; }
    if (writing) {
        size_t pos=0;
        for (size_t i=0;i<count;i++) {
            if (v[i].length) memcpy(buf+pos,(void *)v[i].address,v[i].length);
            pos+=v[i].length;
        }
    }
    UserFd pin=table[fd];
    FdRetain(&pin);
    rc=serverIO(d,buf,total,writing);
    if (rc<0) rc=-errno;
    FdRelease(&pin);
    if (!writing && rc>0) {
        size_t pos=0;
        for (size_t i=0;i<count && pos<(size_t)rc;i++) {
            size_t n=v[i].length;
            if (n>rc-pos) n=rc-pos;
            if (!n) continue;
            if (!VmmUserRange(root,v[i].address,n,1)) { rc=-EFAULT; break; }
            memcpy((void *)v[i].address,buf+pos,n);
            pos+=n;
        }
    }
    free(buf);
done:
    free(v);
    return rc;
}

// Protocol 7.31 uses the original eight-byte SETXATTR prefix. Names and
// values are separate fields, so binary values may contain embedded NULs.
static int attrRequest(Description *d,const OsXattr *x,const char *name,unsigned char *data) {
    FuseMount *m=d->mount;
    if (m->owner!=UserUid()) return -EACCES;
    if (m->dead) return -ENODEV;
    unsigned len=name ? strlen(name)+1 : 0;
    if (m->ro && (x->op==OS_XSET || x->op==OS_XREMOVE)) return -EROFS;
    if (name && strncmp(name,"user.",5) && UserUid()) return -EPERM;
    if (x->op==OS_XSET) {
        struct fuse_setxattr_in arg={.size=x->size,.flags=x->flags};
        memcpy(data,name,len);
        return exchange(m,FUSE_SETXATTR,d->ino,&arg,FUSE_COMPAT_SETXATTR_IN_SIZE,
                        data,len+x->size,NULL,0,0);
    }
    if (x->op==OS_XREMOVE)
        return exchange(m,FUSE_REMOVEXATTR,d->ino,name,len,NULL,0,NULL,0,0);
    struct fuse_getxattr_in in={.size=x->size};
    unsigned op=x->op==OS_XGET?FUSE_GETXATTR:FUSE_LISTXATTR;
    if (!x->size) {
        struct fuse_getxattr_out out;
        int r=exchange(m,op,d->ino,&in,sizeof in,name,len,&out,sizeof out,sizeof out);
        if (r<0) return r;
        return out.size>XATTR_LIMIT?-E2BIG:(int)out.size;
    }
    int n=exchange(m,op,d->ino,&in,sizeof in,name,len,data,0,x->size);
    if (op==FUSE_LISTXATTR && n>0) {
        for (int i=0;i<n;) {
            size_t part=strnlen((char *)data+i,n-i);
            if (!part || part>255 || part==n-i) return -EIO;
            i+=part+1;
        }
    }
    return n;
}

int FuseXattr(UserFd *table,const OsXattr *x,uint64_t root) {
    if (x->op>OS_XREMOVE || x->flags>2 || (x->op!=OS_XSET && x->flags)) return -EINVAL;
    if (x->size>XATTR_LIMIT) return -E2BIG;
    char name[256];
    unsigned len=0;
    if (x->op!=OS_XLIST) {
        strcpy(name,(void *)x->name);
        if (!*name) return -EINVAL;
        len=strlen(name)+1;
    }
    int put=x->op==OS_XSET;
    if (x->size && !VmmUserRange(root,x->value,x->size,!put)) return -EFAULT;
    unsigned char *data=HeapTryAlloc(x->size+256);
    if (!data) return -ENOMEM;
    if (put && x->size) memcpy(data+len,(void *)x->value,x->size);

    Description tmp={0},*d=&tmp;
    UserFd pin={0};
    int r=0;
    const char *path=(void *)x->path;
    if (x->by_fd) {
        path=NULL;
        if ((unsigned)x->fd>=OS_FD_LIMIT || !table[x->fd].file) r=-EBADF;
        else {
            pin=table[x->fd];
            FdRetain(&pin);
            Description *file=pin.file;
            if (file->names) path=file->names+file->count*256;
            else if (file->mount && !file->server) d=file;
            else r=-ENOTSUP;
        }
    }
    if (!r && path) r=FusePath(path)?resolveFuse(path,d):-ENOTSUP;
    if (!r) r=attrRequest(d,x,len?name:NULL,data);
    closeFuse(&tmp);
    FdRelease(&pin);
    if (r>0 && x->size) {
        if (!VmmUserRange(root,x->value,r,1)) r=-EFAULT;
        else memcpy((void *)x->value,data,r);
    }
    free(data);
    return r==-ENOSYS?-ENOTSUP:r;
}
