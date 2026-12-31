// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// The host signal bitmap indexes native numbers, Linux indexes signo-1.
static const uint8_t nativeSignal[32]={
    0,1,2,3,4,5,6,SIGBUS,8,9,SIGUSR1,11,SIGUSR2,13,14,15,0,SIGCHLD,
    SIGCONT,SIGSTOP,SIGTSTP,SIGTTIN,SIGTTOU,SIGURG,SIGXCPU,SIGXFSZ,
    SIGVTALRM,SIGPROF,SIGWINCH,SIGIO,0,SIGSYS
};
static unsigned linuxNumber(int sig) {
    for (unsigned i=1;i<32;i++) if (nativeSignal[i]==sig) return i;
    return 0;
}
static void linuxMask(UserProcess *p,uint64_t bits) {
    p->linuxMask=bits&~((1ull<<8)|(1ull<<18));
    p->mask=0;
    for (unsigned i=1;i<32;i++)
        if (nativeSignal[i] && (p->linuxMask&(1ull<<(i-1)))) p->mask|=1u<<nativeSignal[i];
}
#include <asm/linux_rt.inc>
static intptr_t linuxSignalCall(UserProcess *p,unsigned nr,const ArchSyscallFrame *r) {
    unsigned n=r->rdi;
    uintptr_t in=r->rsi,out=r->rdx;
    if (nr==128 || nr==130) return rtWait(p,r,nr==130);
    if (nr==127) {
        if (r->rsi!=8) return -22;
        if (!VmmUserRange(p->root,r->rdi,8,1)) return -14;
        uint64_t pending=0;
        for (unsigned i=1;i<32;i++)
            if (p->slot->signals&(1u<<nativeSignal[i])) pending|=1ull<<(i-1);
        for (RtEvent *e=p->rtPrivate;e;e=e->next) pending|=1ull<<(e->info[0]-1);
        for (RtEvent *e=rtLeader(p)->rtShared;e;e=e->next) pending|=1ull<<(e->info[0]-1);
        pending&=p->linuxMask;
        memcpy((void *)r->rdi,&pending,8);
        return 0;
    }
    if (nr==131) {
        struct AltStack { uint64_t addr; int flags,pad; uint64_t size; };
        int active=r->rsp-p->altBase<p->altSize;
        struct AltStack old={p->altBase,!p->altSize?2:active,0,p->altSize},next;
        if (in && !VmmUserRange(p->root,in,sizeof old,1)) return -14;
        if (r->rdi) {
            if (active) return -1;
            if (!VmmUserRange(p->root,r->rdi,sizeof next,0)) return -14;
            memcpy(&next,(void *)r->rdi,sizeof next);
            if (next.flags==2) p->altSize=p->altBase=0;
            else {
                if (next.flags) return -22;
                if (next.size<2048) return -12;
                if (!VmmUserRange(p->root,next.addr,next.size,1)) return -14;
                p->altBase=next.addr; p->altSize=next.size;
            }
        }
        if (in) memcpy((void *)in,&old,sizeof old);
        return 0;
    }
    if (nr==15) {
        if (!p->signalDepth) return -22;
        SignalFrame *saved=&p->signals[--p->signalDepth];
        linuxMask(p,p->savedMask[p->signalDepth]);
        UserRestoreSignal(saved);
    }
    if (nr==62 || nr==200 || nr==234 || nr==129 || nr==297) {
        if (nr==234 || nr==297) {
            ProcessSlot *target=findPid(in);
            if (!target || target->tgid!=(int)n) return -3;
            n=in;
            in=out;
        }
        if (in>64) return -22;
        if (in>=32) {
            uintptr_t data=nr==129?out:nr==297?r->r10:0;
            if ((nr==129 || nr==297) && !data) return -14;
            if (nr==62 && (int)n<=0) {
                int sent=0;
                for (unsigned i=0;i<PROC_SLOTS;i++) {
                    ProcessSlot *q=processes+i;
                    if (!q->pid || q->pid!=q->tgid) continue;
                    if ((int)n==-1?q==p->slot:q->pgid!=(n?-(int64_t)(int)n:p->slot->pgid)) continue;
                    if (!rtSend(p,q->pid,in,1,0)) sent++;
                }
                return sent?0:-3;
            }
            return rtSend(p,n,in,nr==62 || nr==129,data);
        }
        if (in && !nativeSignal[in]) return -22;
        return linux_call(p,SYS_KILL,n,nativeSignal[in],0);
    }
    if (r->r10!=8) return -22;
    size_t len=nr==13?sizeof(LinuxAction):8;
    if ((in && !VmmUserRange(p->root,in,len,0)) ||
        (out && !VmmUserRange(p->root,out,len,1))) return -14;
    if (nr==13) {
        if (!n || n>64 || n==9 || n==19) return -22;
        LinuxAction old=p->actions->action[n];
        if (in) {
            LinuxAction act;
            memcpy(&act,(void *)in,len);
            if (act.handler>1 && (!VmmUserRange(p->root,act.handler,1,0) ||
                !VmmUserRange(p->root,act.restorer,1,0))) return -14;
            p->actions->action[n]=act;
            if (act.handler==1 && n>=32) {
                for (int i=0;i<PROC_SLOTS;i++) {
                    UserProcess *q=processes[i].program;
                    if (q && q->actions==p->actions) while (rtTake(q,1ull<<(n-1),NULL)) {}
                }
            }
        }
        if (out) memcpy((void *)out,&old,len);
    } else {
        uint64_t old=p->linuxMask,bits;
        if (in) {
            memcpy(&bits,(void *)in,8);
            if (n>2) return -22;
            linuxMask(p,n==0?old|bits:n==1?old&~bits:bits);
        }
        if (out) memcpy((void *)out,&old,8);
    }
    return 0;
}

// Save the authoritative IRET frame in kernel memory. The signal stack
// reserves the SysV red zone, return PC, ucontext and siginfo.
static void linuxDeliver(UserProcess *p,uint64_t *f,const void *fx) {
    int sig=p->pending;
    p->pending=0;
    unsigned n=sig>=32?(unsigned)sig:linuxNumber(sig);
    LinuxAction act=p->actions->action[n];
    if (act.handler==1) return;
    if (!act.handler || p->signalDepth==4) UserLeave(128+sig);
    int onAlt=f[4]-p->altBase<p->altSize;
    uintptr_t top=(act.flags&0x08000000) && p->altSize && !onAlt ?
        p->altBase+p->altSize:f[4]-128;
    uintptr_t sp=((top-1152)&~15ull)-8;
    if (!VmmUserRange(p->root,sp,1160,1)) UserLeave(128+SIGSEGV);
    SignalFrame *save=&p->signals[p->signalDepth];
    p->savedMask[p->signalDepth++]=p->linuxMask;
    ArchSaveSignal(save,f,fx,act.handler);
    uint64_t *stack=(void *)sp;
    memset(stack,0,1160);
    stack[0]=act.restorer;
    uint64_t *ctx=stack+1,*regs=ctx+5;
    static const unsigned order[]={7,6,5,4,3,2,1,0,9,10,8,13,11,14,12,20,17,19};
    for (unsigned i=0;i<sizeof order/sizeof *order;i++) regs[i]=save->frame[order[i]];
    regs[18]=0x0023;
    ctx[2]=p->altBase;
    ctx[3]=!p->altSize?2:onAlt;
    ctx[4]=p->altSize;
    ctx[37]=p->linuxMask;
    int *info=(void *)(ctx+128);
    if (sig>=32) memcpy(info,p->rtInfo,128);
    info[0]=n;
    linuxMask(p,p->linuxMask|act.mask|((act.flags&0x40000000)?0:1ull<<(n-1)));
    if (act.flags&0x80000000) p->actions->action[n]=(LinuxAction){0};
    f[4]=sp;
    f[-7]=n;
    f[-6]=(uintptr_t)info;
    f[-5]=(uintptr_t)ctx;
}

// Convert a completed SYSCALL into the same user frame as a timer IRQ.
static intptr_t linuxReturn(UserProcess *p,ArchSyscallFrame *r,intptr_t result) {
    if (!UserInterrupted()) return result;
    uint64_t frame[22]={r->r15,r->r14,r->r13,r->r12,r->flags,r->r10,r->r9,r->r8,
        r->rbp,r->rdi,r->rsi,r->rdx,r->rip,r->rbx,result,0,0,r->rip,0x23,
        (r->flags&0xcd5)|0x202,r->rsp,0x1b};
    linuxDeliver(p,frame+16,(uint8_t *)r-ARCH_VECTOR_SIZE);
    r->rdi=frame[9]; r->rsi=frame[10]; r->rdx=frame[11];
    r->rip=frame[17]; r->rsp=frame[20]; r->flags=frame[19];
    return result;
}
