// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// A description owns one endpoint. A listener owns its unaccepted ends.
// Disconnect both directions before releasing either end.
#include "clock.h"
enum { LOCAL_CAP=8192, PTY_COUNT=64 };

typedef struct Message {
    struct Message *next;
    unsigned length,nameLen;
    unsigned char name[108],data[];
} Message;
typedef struct Local {
    int type;
    unsigned destLen,refs;
    unsigned char dest[108];
    Message *messages,*tail;
    struct Local *peer,*next,*bound,*first,*last;
    unsigned owner,head,used,ready,closed,listen,backlog,count;
    unsigned nameLen;
    unsigned char name[108],bytes[LOCAL_CAP];
    int pty,master,locked,group,eof;
    TerminalMode mode;
    unsigned short size[4];
} Local;
static Local *bindings,*masters[PTY_COUNT];

static Local *endpoint(void) {
    Local *s=HeapTryAlloc(sizeof *s);
    if (s) { memset(s,0,sizeof *s); s->owner=UserUid(); s->refs=1; s->type=1; }
    return s;
}
static void disconnectLocal(Local *s) {
    if (--s->refs) return;
    while (s->messages) {
        Message *m=s->messages;
        s->messages=m->next;
        free(m);
    }
    if (s->master) {
        masters[s->pty-1]=NULL;
        if (s->peer && s->peer->group>0) UserPtySignal(s->peer->group,SIGHUP);
    }
    if (s->peer) {
        s->peer->peer=NULL;
        s->peer->closed|=3;
        s->peer->ready=s->peer->used;
    }
    Local **link=&bindings;
    while (*link && *link!=s) link=&(*link)->bound;
    if (*link) *link=s->bound;
    while (s->first) {
        Local *item=s->first;
        s->first=item->next;
        disconnectLocal(item);
    }
    free(s);
}
static int attachLocal(UserFd *table,Local *s,int flags) {
    int fd=vacant(table,0);
    if (fd<0) return -EMFILE;
    if (install(table+fd,-1,flags,NULL,NULL)) return -ENOMEM;
    table[fd].file->local=s;
    return fd;
}
static void pushByte(Local *s,unsigned char ch) {
    s->bytes[(s->head+s->used++)%LOCAL_CAP]=ch;
    s->ready=s->used;
}
static Local *findBound(const unsigned char *name,unsigned n) {
    for (Local *it=bindings;it;it=it->bound)
        if (it->nameLen==n && !memcmp(name,it->name,n)) return it;
    return NULL;
}
// Preserve message boundaries even on short reads. Named peers are looked
// up again after yielding so a close cannot leave a dangling destination.
static int messageIO(Local *s,NetRequest *r,int nonblock) {
    int write=r->operation==OS_SEND || r->operation==OS_SENDTO;
    if (write && r->length>65535) return -EMSGSIZE;
    for (;;) {
        if (write) {
            if (s->closed&2) return -EPIPE;
            Local *t=s->peer;
            if (r->operation==OS_SENDTO) t=findBound(r->name,r->nameLen);
            else if (s->destLen) t=findBound(s->dest,s->destLen);
            if (!t || t->type!=s->type || (t->closed&1)) return -ECONNREFUSED;
            if (t->count<32 && t->used+r->length<=131072) {
                Message *m=HeapTryAlloc(sizeof *m+r->length);
                if (!m) return -ENOMEM;
                m->next=NULL;
                memcpy(m->name,s->name,m->nameLen=s->nameLen);
                m->length=r->length;
                if (m->length) memcpy(m->data,(void *)r->buffer,m->length);
                if (t->tail) t->tail->next=m;
                else t->messages=m;
                t->tail=m; t->count++; t->used+=m->length;
                return m->length;
            }
        } else if (s->messages) {
            Message *m=s->messages;
            unsigned n=m->length<r->length?m->length:r->length;
            if (n) memcpy((void *)r->buffer,m->data,n);
            r->family=1;
            memcpy(r->name,m->name,r->nameLen=m->nameLen);
            if (r->operation!=OS_PEEK) {
                s->messages=m->next;
                if (!s->messages) s->tail=NULL;
                s->count--; s->used-=m->length;
                free(m);
            }
            return n;
        } else if (s->closed&1) return 0;
        if (nonblock) return -EAGAIN;
        if (UserInterrupted()) return -EINTR;
        ThreadYield();
    }
}
static int localIO(Local *s,unsigned char *buf,unsigned len,int writing,int nonblock,int peek) {
    if (s->type!=1) {
        NetRequest req={.operation=writing?OS_SEND:OS_RECV,.buffer=(uintptr_t)buf,.length=len};
        return messageIO(s,&req,nonblock);
    }
    if (!len) return 0;
    unsigned done=0,start=ClockUptimeMs(),seen=0;
    for (;;) {
        if (!writing) {
            int raw=s->pty && !s->master && !(s->mode.local&2);
            unsigned min=raw?s->mode.cc[6]:1;
            if (min>len) min=len;
            unsigned timeout=raw?s->mode.cc[5]*100u:0;
            if (min && s->ready!=seen) {
                seen=s->ready;
                start=ClockUptimeMs();
            }
            int expired=timeout && (!min || seen) && (unsigned)(ClockUptimeMs()-start)>=timeout;
            if (s->ready && (s->ready>=min || expired || nonblock || s->closed)) {
                unsigned n=0;
                while (n<len && n<s->ready) {
                    unsigned char ch=s->bytes[(s->head+n)%LOCAL_CAP];
                    buf[n++]=ch;
                    if (s->pty && !s->master && (s->mode.local&2) && ch=='\n') break;
                }
                if (!peek) {
                    s->head=(s->head+n)%LOCAL_CAP;
                    s->used-=n;
                    s->ready-=n;
                }
                return n;
            }
            if (s->eof) { s->eof=0; return 0; }
            if (s->closed&1) return s->master?-EIO:0;
            if (expired || (!min && !timeout)) return 0;
        } else {
            Local *t=s->peer;
            if (!t || (s->closed&2)) return done?(int)done:-EPIPE;
            while (done<len && t->used<LOCAL_CAP-1) {
                unsigned char ch=buf[done++];
                if (s->master) {
                    TerminalMode *m=&t->mode;
                    if (ch=='\r' && (m->in&256)) ch='\n';
                    if ((m->local&1) && ch && (ch==m->cc[0] || ch==m->cc[1] || ch==m->cc[10])) {
                        if (t->group>0) UserPtySignal(t->group,ch==m->cc[0]?SIGINT:ch==m->cc[1]?SIGQUIT:SIGTSTP);
                        t->ready=t->used=0;
                        continue;
                    }
                    if (m->local&2) {
                        if (ch && (ch==m->cc[2] || ch==m->cc[3])) {
                            while (t->used>t->ready) {
                                t->used--;
                                if ((m->local&8) && s->used<LOCAL_CAP-3) {
                                    pushByte(s,8); pushByte(s,' '); pushByte(s,8);
                                }
                                if (ch==m->cc[2]) break;
                            }
                            continue;
                        }
                        if (ch && ch==m->cc[4]) {
                            if (!t->used) t->eof=1;
                            t->ready=t->used;
                            continue;
                        }
                    }
                    if ((m->local&8) && s->used<LOCAL_CAP-2) {
                        if (ch=='\n' && (m->out&5)==5) pushByte(s,'\r');
                        pushByte(s,ch);
                    }
                    unsigned ready=t->ready;
                    pushByte(t,ch);
                    if ((m->local&2) && ch!='\n' && (!ch || ch!=m->cc[11]) && t->used<LOCAL_CAP-1)
                        t->ready=ready;
                } else {
                    if (s->pty && ch=='\n' && (s->mode.out&5)==5) pushByte(t,'\r');
                    pushByte(t,ch);
                }
            }
            if (done) return done;
        }
        if (!s->peer && !s->master) return -ENOTCONN;
        if (nonblock) return -EAGAIN;
        if (UserInterrupted()) return -EINTR;
        ThreadYield();
    }
}
static short localPoll(Local *s,int in,int out) {
    if (s->type!=1 && !s->listen)
        return ((s->messages || (s->closed&1))?in:0) |
            (!(s->closed&2) && (!s->peer || s->peer->count<32)?out:0) |
            (s->closed==3?POLLHUP:0);
    return ((s->first || s->ready || s->eof || (s->closed&1))?in:0) |
        (s->peer && !(s->closed&2) && s->peer->used<LOCAL_CAP-1?out:0) |
        (s->closed==3?POLLHUP:0);
}
unsigned PtyList(char *out,unsigned capacity) {
    unsigned n=0;
    for (unsigned i=0;i<PTY_COUNT && n<capacity;i++)
        if (masters[i]) snprintf(out+256*n++,256,"%u",i);
    return n;
}
int PtyLookup(const char *path,struct stat *st) {
    unsigned id=0;
    if (!*path) return 0;
    while (*path) {
        if (*path<'0' || *path>'9' || (id=id*10+*path++-'0')>=PTY_COUNT) return 0;
    }
    if (!masters[id]) return 0;
    if (st) {
        DevStat(DEV_PTS,st);
        st->st_mode=S_IFCHR|0600;
        st->st_uid=masters[id]->owner;
        st->st_rdev=0x8800+id;
        st->st_ino=st->st_rdev;
    }
    return id+1;
}
static int openPty(UserFd *table,const char *path,int flags) {
    if (!strcmp(path,"/dev/tty") && table[0].file && table[0].file->local &&
        table[0].file->local->pty && !table[0].file->local->master) {
        int fd=vacant(table,0);
        if (fd<0) return -1;
        table[fd]=table[0]; table[fd].file->refs++;
        table[fd].flags=(flags&_FNOINHERIT)?FD_CLOEXEC:0;
        return fd;
    }
    int master=!strcmp(path,"/dev/ptmx");
    unsigned id=0;
    if (master) {
        while (id<PTY_COUNT && masters[id]) ++id;
        if (id==PTY_COUNT) return fail(ENOSPC);
    } else {
        if (strncmp(path,"/dev/pts/",9)) return -2;
        int number=PtyLookup(path+9,NULL);
        if (!number) return fail(ENOENT);
        id=number-1;
        Local *m=masters[id];
        if (m->locked || (UserUid() && m->owner!=UserUid())) return fail(EACCES);
        if (m->peer) {
            int fd=attachLocal(table,m->peer,flags);
            if (fd<0) return fail(-fd);
            m->peer->refs++;
            return fd;
        }
    }
    Local *s=endpoint();
    if (!s) return fail(ENOMEM);
    int fd=attachLocal(table,s,flags);
    if (fd<0) { free(s); return fail(-fd); }
    s->pty=id+1;
    if (master) {
        masters[id]=s;
        s->master=s->locked=1;
        s->size[0]=24; s->size[1]=80;
    } else {
        s->peer=masters[id]; s->peer->peer=s; s->peer->closed=0;
        s->mode=(TerminalMode)DEFAULT_TERMIOS;
    }
    return fd;
}
int FdPty(UserFd *table,uintptr_t fd,unsigned op,void *arg,int pgid) {
    if (fd>=OS_FD_LIMIT || !table[fd].file) return -ENOTTY;
    Local *s=table[fd].file->local;
    if (!s || !s->pty) return -ENOTTY;
    Local *m=s->master?s:s->peer,*t=s->master?s->peer:s;
    if (s->master && op==0x80045430) { *(int *)arg=s->pty-1; return 0; }
    if (s->master && op==0x80045439) { *(int *)arg=s->locked; return 0; }
    if (s->master && op==0x40045431) { s->locked=!!*(int *)arg; return 0; }
    if (!m) return -EIO;
    if (op==0x5413) { memcpy(arg,m->size,8); return 0; }
    if (op==0x5414) {
        if (memcmp(m->size,arg,8) && t && t->group>0) UserPtySignal(t->group,SIGWINCH);
        memcpy(m->size,arg,8); return 0;
    }
    if (!t) return -EIO;
    switch (op) {
    case 0x5401: memcpy(arg,&t->mode,sizeof t->mode); break;
    case 0x5404: t->ready=t->used=0; /* fall through */
    case 0x5402: case 0x5403:
        memcpy(&t->mode,arg,sizeof t->mode);
        if (!(t->mode.local&2)) t->ready=t->used;
        break;
    case 0x540e: t->group=pgid; break;
    case 0x540f: *(int *)arg=t->group; break;
    case 0x5410: if (*(int *)arg<=0) return -EINVAL; t->group=*(int *)arg; break;
    case 0x541b: *(int *)arg=s->ready; break;
    default: return -ENOTTY;
    }
    return 0;
}

static int newLocal(UserFd *table,int flags,int type) {
    Local *s=endpoint();
    if (!s) return -ENOMEM;
    s->type=type;
    int fd=attachLocal(table,s,O_RDWR|flags);
    if (fd<0) free(s);
    return fd;
}
int FdLocalPair(UserFd *table,int *pair,int flags,int type) {
    int a=newLocal(table,flags,type);
    if (a<0) return a;
    int b=newLocal(table,flags,type);
    if (b<0) { drop(table+a); return b; }
    Local *left=table[a].file->local,*right=table[b].file->local;
    left->peer=right; right->peer=left;
    pair[0]=a; pair[1]=b;
    return 0;
}
static int localSocket(UserFd *table,Description *d,NetRequest *r,int flags) {
    Local *s=d->local;
    if (s->pty) return -ENOTSOCK;
    switch (r->operation) {
    case SOCKET_BIND: case SOCKET_CONNECT: {
        if (r->family!=1 || !r->nameLen) return -EINVAL;
        Local *other=findBound(r->name,r->nameLen);
        if (r->operation==SOCKET_BIND) {
            if (s->nameLen) return -EINVAL;
            if (other) return -EADDRINUSE;
            memcpy(s->name,r->name,s->nameLen=r->nameLen);
            s->bound=bindings; bindings=s;
            return 0;
        }
        if (s->type==2) {
            if (!other || other->type!=2) return -ECONNREFUSED;
            memcpy(s->dest,r->name,s->destLen=r->nameLen);
            return 0;
        }
        if (s->peer || s->listen || !other || other->type!=s->type || !other->listen) return -ECONNREFUSED;
        if (other->count>=other->backlog) return -EAGAIN;
        Local *child=endpoint();
        if (!child) return -ENOMEM;
        child->type=s->type; child->peer=s; s->peer=child;
        memcpy(child->name,other->name,child->nameLen=other->nameLen);
        if (other->last) other->last->next=child;
        else other->first=child;
        other->last=child; other->count++;
        return 0;
    }
    case SOCKET_LISTEN:
        if (s->type==2 || !s->nameLen || s->peer) return -EINVAL;
        s->listen=1; s->backlog=r->value<=0?1:r->value>128?128:r->value;
        return 0;
    case OS_ACCEPT: {
        if (!s->listen) return -EINVAL;
        while (!s->first) {
            if (d->flags&O_NONBLOCK) return -EAGAIN;
            if (UserInterrupted()) return -EINTR;
            ThreadYield();
        }
        Local *child=s->first;
        int fd=attachLocal(table,child,O_RDWR|flags);
        if (fd<0) return fd;
        s->first=child->next; child->next=NULL;
        if (!s->first) s->last=NULL;
        s->count--;
        return fd;
    }
    case OS_SENDTO: case OS_SEND: case OS_RECV: case OS_PEEK: {
        if (s->type!=1) return messageIO(s,r,(flags|d->flags)&O_NONBLOCK);
        if (r->operation==OS_SENDTO) return -EINVAL;
        int rc=localIO(s,(void *)r->buffer,r->length,r->operation==OS_SEND,
                       (flags|d->flags)&O_NONBLOCK,r->operation==OS_PEEK);
        r->family=1;
        return rc;
    }
    case OS_SHUTDOWN:
        if (!s->peer) return -ENOTCONN;
        s->closed|=r->value;
        s->peer->closed|=((r->value&1)<<1)|((r->value&2)>>1);
        return 0;
    case OS_LOCAL: case OS_PEER:
        if (r->operation==OS_PEER && s->destLen) {
            r->family=1;
            memcpy(r->name,s->dest,r->nameLen=s->destLen);
            return 0;
        }
        if (r->operation==OS_PEER && !(s=s->peer)) return -ENOTCONN;
        r->family=1;
        memcpy(r->name,s->name,r->nameLen=s->nameLen);
        return 0;
    case OS_SOCKERR: return 0;
    default: return -ENOTSUP;
    }
}
