// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Queues are sorted by signal number. Equal-priority sends remain FIFO.
static UserProcess *rtLeader(UserProcess *p) {
    ProcessSlot *s=findPid(p->slot->tgid);
    return s && s->program && s->program->actions?s->program:p;
}
static RtEvent **rtFirst(RtEvent **link,uint64_t mask) {
    while (*link && !(mask&(1ull<<((*link)->info[0]-1)))) link=&(*link)->next;
    return link;
}
static unsigned rtTake(UserProcess *p,uint64_t mask,void *info) {
    UserProcess *leader=rtLeader(p);
    RtEvent **a=rtFirst(&p->rtPrivate,mask),**b=rtFirst(&leader->rtShared,mask);
    if (!*a || (*b && (*b)->info[0]<(*a)->info[0])) a=b;
    RtEvent *item=*a;
    if (!item) return 0;
    *a=item->next;
    unsigned n=item->info[0];
    if (info) memcpy(info,item->info,128);
    free(item);
    return n;
}
static void rtFree(RtEvent *q) {
    while (q) { RtEvent *next=q->next; free(q); q=next; }
}
static int rtSend(UserProcess *p,int tid,unsigned n,int shared,uintptr_t data) {
    ProcessSlot *s=findPid(tid);
    if (!s || s->exited || !s->program || !s->program->actions || s->tty!=p->slot->tty) return -3;
    if ((p->slot->euid && p->slot->euid!=s->uid) || s->pid==1 ||
        (s->leader && s!=p->slot)) return -1;
    UserProcess *dest=s->program;
    if (shared) dest=rtLeader(dest);
    if (dest->actions->action[n].handler==1) return 0;
    RtEvent **link=shared?&dest->rtShared:&dest->rtPrivate;
    unsigned count=0;
    for (RtEvent *it=*link;it;it=it->next) if (++count>=256) return -11;
    RtEvent *item=HeapTryAlloc(sizeof *item);
    if (!item) return -11;
    memset(item,0,sizeof *item);
    if (data) {
        if (!VmmUserRange(p->root,data,128,0)) { free(item); return -14; }
        memcpy(item->info,(void *)data,128);
        if (item->info[2]>=0 || item->info[2]==-6) { free(item); return -1; }
    } else item->info[2]=shared?0:-6;
    item->info[0]=n;
    item->info[4]=p->slot->tgid;
    item->info[5]=p->slot->uid;
    while (*link && (*link)->info[0]<=(int)n) link=&(*link)->next;
    item->next=*link; *link=item;
    return 0;
}
static int rtWait(UserProcess *p,const ArchSyscallFrame *r,int suspend) {
    uint64_t set,old=p->linuxMask;
    if ((suspend?r->rsi:r->r10)!=8) return -22;
    if (!VmmUserRange(p->root,r->rdi,8,0)) return -14;
    memcpy(&set,(void *)r->rdi,8);
    uintptr_t info=suspend?0:r->rsi;
    if (info && !VmmUserRange(p->root,info,128,1)) return -14;
    uint64_t delay=0;
    unsigned start=ClockUptimeMs();
    if (!suspend && r->rdx) {
        int64_t ts[2];
        if (!VmmUserRange(p->root,r->rdx,16,0)) return -14;
        memcpy(ts,(void *)r->rdx,16);
        if (ts[0]<0 || ts[1]<0 || ts[1]>=1000000000) return -22;
        delay=(uint64_t)ts[0]*1000+(ts[1]+999999)/1000000;
    }
    if (suspend) linuxMask(p,set);
    for (;;) {
        if (!suspend) {
            int record[32]={0};
            for (int i=1;i<32;i++) {
                if (!nativeSignal[i] || i==9 || i==19 || !(set&(1ull<<(i-1)))) continue;
                unsigned bit=1u<<nativeSignal[i];
                if (p->slot->signals&bit) {
                    p->slot->signals&=~bit;
                    record[0]=i;
                    break;
                }
            }
            if (!record[0]) rtTake(p,set,record);
            if (record[0]) {
                if (info) {
                    if (!VmmUserRange(p->root,info,128,1)) return -14;
                    memcpy((void *)info,record,128);
                }
                return record[0];
            }
            if (r->rdx && (unsigned)(ClockUptimeMs()-start)>=delay) return -11;
        }
        if (UserInterrupted()) {
            if (suspend) linuxMask(p,old);
            return -4;
        }
        ThreadYield();
    }
}
