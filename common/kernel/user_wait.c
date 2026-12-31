// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "user_wait.h"
#include "user.h"
#include "mapping.h"
#include "thread.h"
#include "pmm.h"
#include <linux/futex.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/select.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <string.h>

#define SECOND 1000000000ull
static uint64_t stamp(uint64_t sec,uint64_t ns) {
    return sec>(UINT64_MAX-ns)/SECOND ? UINT64_MAX:sec*SECOND+ns;
}
static uint64_t now(int clock) {
    struct timespec ts;
    clock_gettime(clock,&ts);
    return stamp(ts.tv_sec,ts.tv_nsec);
}
static uint64_t after(uint64_t duration) {
    uint64_t start=now(CLOCK_MONOTONIC);
    return duration>UINT64_MAX-start ? UINT64_MAX:start+duration;
}

// No driver consumes data during a readiness scan. Copy arrays before
// yielding and revalidate copyout in case a sibling changed the mappings.
static int scan(UserFd *files,struct pollfd *list,int n,uint64_t deadline) {
    for (;;) {
        int ready=0;
        for (int i=0;i<n;i++) {
            list[i].revents=FdPoll(files,list[i].fd,list[i].events);
            ready+=!!list[i].revents;
        }
        if (ready || now(CLOCK_MONOTONIC)>=deadline) return ready;
        if (UserInterrupted()) return -EINTR;
        ThreadYield();
    }
}
int UserPoll(uint64_t root,UserFd *files,uintptr_t array,size_t n,int timeout) {
    struct pollfd local[OS_FD_LIMIT];
    if (n>OS_FD_LIMIT) return -EINVAL;
    size_t bytes=n*sizeof *local;
    if (n) {
        if (!VmmUserRange(root,array,bytes,1)) return -EFAULT;
        memcpy(local,(void *)array,bytes);
    }
    int rc=scan(files,local,n,timeout<0?UINT64_MAX:after(timeout*1000000ull));
    if (n && rc>=0) {
        if (!VmmUserRange(root,array,bytes,1)) return -EFAULT;
        memcpy((void *)array,local,bytes);
    }
    return rc;
}

int UserSelectTimed(uint64_t root,UserFd *files,int n,const OsSelect *args,int ns) {
    if (n<0 || n>FD_SETSIZE) return -EINVAL;
    fd_set *ptr[]={(void *)args->read,(void *)args->write,(void *)args->except};
    fd_set set[3]={0};
    int mask[]={POLLIN,POLLOUT,POLLPRI};
    struct timeval *tv=(void *)args->timeout;
    uint64_t deadline=UINT64_MAX;
    if (tv) {
        if (!VmmUserRange(root,(uintptr_t)tv,sizeof *tv,1)) return -EFAULT;
        struct timeval t=*tv;
        if (t.tv_sec<0 || t.tv_usec<0 || t.tv_usec>=(ns?1000000000:1000000)) return -EINVAL;
        deadline=after(stamp(t.tv_sec,t.tv_usec*(ns?1:1000)));
    }
    size_t bytes=((n+63)/64)*8;
    for (int i=0;i<3;i++) if (ptr[i] && bytes) {
        if (!VmmUserRange(root,(uintptr_t)ptr[i],bytes,1)) return -EFAULT;
        memcpy(&set[i],ptr[i],bytes);
    }
    struct pollfd list[OS_FD_LIMIT];
    int count=0;
    for (int j=0;j<n;j++) {
        int events=0;
        for (int i=0;i<3;i++) if (FD_ISSET(j,&set[i])) events|=mask[i];
        if (!events) continue;
        if (j>=OS_FD_LIMIT || !files[j].file) return -EBADF;
        list[count++]=(struct pollfd){j,events,0};
    }
    memset(set,0,sizeof set);
    int result=0;
    for (;;) {
        int rc=scan(files,list,count,deadline);
        if (rc<=0) { result=rc; break; }
        for (int j=0;j<count;j++) {
            int fd=list[j].fd,events=list[j].revents;
            if (events&POLLNVAL) return -EBADF;
            const int match[]={POLLIN|POLLHUP|POLLERR,POLLOUT|POLLERR,POLLPRI};
            for (int i=0;i<3;i++) if ((list[j].events&mask[i]) && (events&match[i])) {
                FD_SET(fd,&set[i]); result++;
            }
        }
        if (result || now(CLOCK_MONOTONIC)>=deadline) break;
        if (UserInterrupted()) return -EINTR;
        ThreadYield();
    }
    if (tv) {
        if (!VmmUserRange(root,(uintptr_t)tv,sizeof *tv,1)) return -EFAULT;
        uint64_t t=now(CLOCK_MONOTONIC),left=t>=deadline?0:deadline-t;
        *tv=(struct timeval){left/SECOND,(left%SECOND)/(ns?1:1000)};
    }
    if (result>=0) for (int i=0;i<3;i++) if (ptr[i] && bytes) {
        if (!VmmUserRange(root,(uintptr_t)ptr[i],bytes,1)) return -EFAULT;
        memcpy(ptr[i],&set[i],bytes);
    }
    return result;
}

int UserSelect(uint64_t root,UserFd *files,int n,const OsSelect *args) {
    return UserSelectTimed(root,files,n,args,0);
}

// The scheduler cannot preempt kernel code. Compare and enqueue, wake,
// and requeue each finish before another user thread can execute.
static FutexWaiter waiters[MAX_THREADS];
static FutexWaiter key(uint64_t root,uintptr_t a,int op,unsigned bits) {
    uintptr_t pa=(op&FUTEX_PRIVATE_FLAG)?0:VmmFutexKey(root,a);
    return (FutexWaiter){pa?0:root,pa?pa:a,bits};
}
// A shared key must keep its frame alive even if another thread unmaps it.
static void setWaiter(FutexWaiter *w,FutexWaiter next) {
    if (next.bits && !next.space) PmmRetain(next.key&~4095ull);
    if (w->bits && !w->space) PmmRelease(w->key&~4095ull);
    *w=next;
}
static int wake(FutexWaiter k,unsigned count,FutexWaiter dest,unsigned move) {
    int total=0;
    for (int i=0;i<MAX_THREADS;i++) {
        FutexWaiter *w=waiters+i;
        if (w->space!=k.space || w->key!=k.key || !(w->bits&k.bits)) continue;
        if (count) { --count; setWaiter(w,(FutexWaiter){0}); }
        else if (move) { --move; dest.bits=w->bits; setWaiter(w,dest); }
        else break;
        ++total;
    }
    return total;
}
void UserWakeTid(uint64_t root,uintptr_t a) {
    setWaiter(waiters+ThreadCurrentId(),(FutexWaiter){0});
    if (!a || !VmmUserRange(root,a,4,1)) return;
    *(volatile int *)a=0;
    wake(key(root,a,0,~0u),1,(FutexWaiter){0},0);
}
// Atomic relative to the other tasks on this uniprocessor. Both user
// addresses and the packed operation are checked before modifying either.
static int wakeOp(uint64_t root,const OsFutex *r,FutexWaiter k) {
    if (r->val<0 || r->timeout>INT_MAX || (r->addr2&3)) return -EINVAL;
    if (!VmmUserRange(root,r->addr2,4,1)) return -EFAULT;
    unsigned code=r->val3,op=code>>28,cmp=(code>>24)&15;
    int arg=(int)(code<<8)>>20,compare=(int)(code<<20)>>20;
    if ((op&7)>FUTEX_OP_XOR || cmp>FUTEX_OP_CMP_GE) return -ENOSYS;
    if ((op&FUTEX_OP_OPARG_SHIFT) && (unsigned)arg>31) return -EINVAL;
    unsigned value=(op&FUTEX_OP_OPARG_SHIFT)?1u<<arg:(unsigned)arg;
    volatile unsigned *p=(void *)r->addr2;
    int old=*p;
    switch (op&7) {
    case FUTEX_OP_SET: *p=value; break;
    case FUTEX_OP_ADD: *p=old+value; break;
    case FUTEX_OP_OR: *p=old|value; break;
    case FUTEX_OP_ANDN: *p=old&~value; break;
    case FUTEX_OP_XOR: *p=old^value; break;
    }
    int match[]={old==compare,old!=compare,old<compare,old<=compare,old>compare,old>=compare};
    FutexWaiter empty={0};
    int result=wake(k,r->val,empty,0);
    if (match[cmp]) result+=wake(key(root,r->addr2,r->op,~0u),r->timeout,empty,0);
    return result;
}
int UserFutex(uint64_t root,const OsFutex *r) {
    int op=r->op&~(FUTEX_PRIVATE_FLAG|FUTEX_CLOCK_REALTIME);
    int real=r->op&FUTEX_CLOCK_REALTIME;
    if (real && op!=FUTEX_WAIT_BITSET) return -ENOSYS;
    if (r->addr&3) return -EINVAL;
    if (!VmmUserRange(root,r->addr,4,0)) return -EFAULT;
    unsigned bits=(op==FUTEX_WAIT_BITSET || op==FUTEX_WAKE_BITSET)?(unsigned)r->val3:~0u;
    if (!bits) return -EINVAL;
    FutexWaiter k=key(root,r->addr,r->op,bits),dest={0};
    volatile int *word=(void *)r->addr;
    if (op==FUTEX_WAKE || op==FUTEX_WAKE_BITSET)
        return r->val<0 ? -EINVAL:wake(k,r->val,dest,0);
    if (op==FUTEX_WAKE_OP) return wakeOp(root,r,k);
    if (op==FUTEX_REQUEUE || op==FUTEX_CMP_REQUEUE) {
        if (r->val<0 || r->timeout>INT_MAX || (r->addr2&3)) return -EINVAL;
        if (!VmmUserRange(root,r->addr2,4,0)) return -EFAULT;
        if (op==FUTEX_CMP_REQUEUE && *word!=r->val3) return -EAGAIN;
        dest=key(root,r->addr2,r->op,bits);
        return wake(k,r->val,dest,r->timeout);
    }
    if (op!=FUTEX_WAIT && op!=FUTEX_WAIT_BITSET) return -ENOSYS;
    uint64_t deadline=UINT64_MAX;
    if (r->timeout) {
        if (!VmmUserRange(root,r->timeout,sizeof(struct timespec),0)) return -EFAULT;
        struct timespec ts=*(struct timespec *)r->timeout;
        if (ts.tv_sec<0 || (unsigned long)ts.tv_nsec>=SECOND) return -EINVAL;
        deadline=stamp(ts.tv_sec,ts.tv_nsec);
        if (op==FUTEX_WAIT) deadline=after(deadline);
    }
    if (*word!=r->val) return -EAGAIN;
    FutexWaiter *w=waiters+ThreadCurrentId();
    setWaiter(w,k);
    while (w->bits) {
        if (now(real?CLOCK_REALTIME:CLOCK_MONOTONIC)>=deadline) { setWaiter(w,(FutexWaiter){0}); return -ETIMEDOUT; }
        if (UserInterrupted()) { setWaiter(w,(FutexWaiter){0}); return -EINTR; }
        if (w->bits) ThreadYield();
    }
    return 0;
}
