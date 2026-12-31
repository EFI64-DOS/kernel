#include "elf64.h"
#include <asm/entry.h>
#include <asm/cpu.h>
#include "user.h"
#include "fs.h"
#include "init_control.h"
#include "mapping.h"
#include "user_wait.h"
#include <sys/mman.h>
#include <sched.h>
#include <asm/prctl.h>
#include "account.h"
#include "net.h"
#include "ip_stack.h"
#include "disk_controller.h"
#include "clock.h"
#include "ntp.h"
#include "desktop_preferences.h"
#include <fcntl.h>
#include "installer.h"
#include "download.h"
#include <strings.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include "boot_commands.h"
#include "user_fd.h"
#include "heap.h"
#include "thread.h"
#include <asm/smp.h>
#include "tty.h"
#include <limits.h>
// Match the Newlib wait ABI without including the emu2 wait stub.
enum { OS_WNOHANG=1, OS_WUNTRACED=2 };
#include "edos.h"
#include "keyboard.h"
#include "font.h"
#include "fs.h"
#include <errno.h>
#include <stdlib.h>
#include "proc.h"
#include "dev.h"
#include "kdriver.h"
#include <string.h>
#include <sys/stat.h>
#include <time.h>

int AccountRequest(unsigned op,OsAccount *a);

#define GATES (USER_BASE + 0x10000)
#define PARAMS (USER_BASE + 0x20000)
#define HEAP USER_HEAP_BASE
#define VIDEO (USER_BASE + (2ull<<30))
#define TOP (USER_END - 4096)
#define KSTACK (256 * 1024)
#define ARG_SPACE 65536
#define RW (VM_USER | VM_WRITE | VM_NX)

// PID 1 belongs to the boot init image. A zombie retains only its slot.
typedef struct {
    int pid, parent, exited, status, tgid, groupExit;
    unsigned uid, gid, euid, egid;
    int tty, pgid, leader, session, stopped, reportStop, priority;
    uint32_t signals;
    uint64_t start, ticks, departedTicks;
    unsigned affinity;
    UserProcess *program;
    char owner[32],exitedName[64];
} ProcessSlot;
static ProcessSlot processes[PROC_SLOTS];
static int lastPid = 1;
static int rebootRequested;
static int foregroundGroup[TTY_SLOTS];
typedef struct {
    OsWindowLaunch launch;
    OsWindowFrame frame;
    uint64_t pixels;
    unsigned pitch;
    OsWindowEvent queue[32];
    unsigned head,tail;
} WindowPort;
static WindowPort ports[TTY_SLOTS-TTY_COUNT];
static void releaseFrame(ProcessSlot *s) {
    if (s->tty<TTY_COUNT) return;
    WindowPort *port=ports+(s->tty-TTY_COUNT);
    if (port->frame.owner==s->pid) {
        port->pixels=0;
        port->frame.owner=0;
        port->frame.version++;
        port->head=port->tail=0;
    }
}

typedef struct {
    unsigned refs;
    UserFd table[OS_FD_LIMIT];
} FileGroup;
typedef struct { uint64_t handler,flags,restorer,mask; } LinuxAction;
typedef struct { unsigned refs; LinuxAction action[65]; } LinuxActions;
typedef struct RtEvent { struct RtEvent *next; int info[32]; } RtEvent;
struct UserProcess {

    uintptr_t continuation; // UserEnter / UserLeave
    uint64_t root;
    OsApi api;
    ProcessSlot *slot;
    UserProcess *replacement;
    char *const *execEnv;
    uint8_t *image, *permissions, *block;
    size_t size, entry, stack;
    ExecPersonality personality;
    uintptr_t imageBase, initialRsp, initialRip;
    uintptr_t signalEntry;
    int pending, raw, secret, hasMode;
    TerminalMode consoleMode;
    unsigned authenticated, targetUid, targetGid;
    char authenticatedName[32];
    char executable[256];
    int threadIndex;
    int argc, loading, fault, shell, dosChild, setupClient;
    AddressSpace *mm;
    FileGroup *group;
    UserFd *files;
    uint64_t fs,gs,clearTid,childTid;
    uint32_t mask;
    int sigreturn,signalDepth,inside;
    SignalFrame signals[4];
    LinuxActions *actions;
    RtEvent *rtPrivate,*rtShared;
    int rtInfo[32];
    uint64_t linuxMask,savedMask[4],altBase,altSize;
    UserFd held;
    uintptr_t pin; size_t pinSize;
    int error;
    unsigned depth;
    int waiting, truncatedName, allocating;
    size_t failedAllocation;
    ProcCommand command;
};
_Static_assert(offsetof(UserProcess,continuation)==0,"UserEnter stack ABI");
extern UserProcess *activeUser;
void UserTls(uint64_t *fs,uint64_t *gs) {
    *fs=activeUser->fs;
    *gs=activeUser->gs;
}
extern int userEnabled;
unsigned UserUid(void) { return activeUser ? activeUser->slot->euid : 0; }
unsigned UserGid(void) { return activeUser ? activeUser->slot->egid : 0; }
int UserPid(void) { return activeUser ? activeUser->slot->pid : 0; }

unsigned UserRunnable(void) {
    unsigned count=0;
    for (unsigned i=0;i<PROC_SLOTS;i++) {
        ProcessSlot *s=processes+i;
        if (s->program && !s->stopped && !s->program->waiting) count++;
    }
    return count;
}

unsigned UserParallel(UserProcess *p) {
    if(!p || !p->slot || p->slot->program!=p || p->slot->stopped ||
       p->slot->groupExit || p->slot->exited) return 0;
    return p->slot->affinity;
}
void UserSamplePeer(UserProcess *p) { p->slot->ticks++; }

void UserSample(void) {
    if (activeUser) activeUser->slot->ticks++;
}

// The scheduler switches only at explicit kernel yields or Ring 3 interrupts.
// Copy a complete record here without yielding or walking a foreign CR3.
int UserSnapshot(unsigned index, ProcInfo *out) {
    if (index >= PROC_SLOTS) return 0;
    ProcessSlot *s = processes + index;
    if (!s->pid) return 0;
    UserProcess *p = s->program;
    *out = (ProcInfo){.pid=s->pid,.tgid=s->tgid, .parent=s->parent, .group=s->pgid,
        .uid=s->uid,.gid=s->gid,.euid=s->euid,.egid=s->egid,
        .tty=s->tty+1, .foreground=foregroundGroup[s->tty],
        .state=s->exited ? 'Z' : s->stopped ? 'T' : p && p->waiting ? 'S' : 'R',
        .ticks=s->ticks, .start=s->start};
    for (unsigned i=0; i<PROC_SLOTS; i++) {
        if (processes[i].tgid==s->tgid && processes[i].pid) out->threads++;
        if (processes[i].leader && processes[i].tty==s->tty)
            out->session=processes[i].pid;
    }
    if (p) {
        out->command=p->command;
        out->bytes=PAGE_ROUND(p->size)+p->stack+p->mm->bytes+PAGE_ROUND(p->mm->heapSize)+ARG_SPACE+4096;
    } else {
        strcpy(out->command.name,s->exitedName);
    }
    return 1;
}

static int map(UserProcess *p, uintptr_t va, uintptr_t pa, size_t bytes, uint64_t flags) {
    for (size_t off = 0; off < bytes; off += 4096)
        if (!VmmMapPage(p->root, va + off, pa + off, flags))
            return 0;
    return 1;
}

static void releaseHeap(UserProcess *p) {
    for (size_t off = 0; off < p->mm->heapSize; off += 4096)
        VmmUnmapPage(p->root, HEAP + off);
    p->mm->heapSize = 0;
}

static int stringOk(UserProcess *p, uintptr_t address, size_t max) {
    while (max) {
        size_t count = 4096 - (address & 4095);
        if (count > max)
            count = max;
        if (!VmmUserRange(p->root, address, count, 0))
            return 0;
        if (memchr((void *)address, 0, count))
            return 1;
        max -= count;
        address += count;
    }
    return 0;
}

// A nested exec must finish copying argv while the parent's CR3 is active.
static int spawn(UserProcess *p, uintptr_t path, uintptr_t args) {
    if (p->depth >= 4 || !p->api.Spawn || !stringOk(p, path, 512))
        return -1;
    char *argv[65];
    for (unsigned i = 0; i < 65; ++i) {
        if (!VmmUserRange(p->root, args, 8, 0))
            return -1;
        memcpy(&argv[i], (void *)args, 8);
        if (!argv[i])
            return p->api.Spawn((char *)path, argv);
        if (!stringOk(p, (uintptr_t)argv[i], 512))
            return -1;
        args += 8;
    }
    return -1;
}

typedef struct {
    OsApi api;
    OsFileApi files;
    OsClockApi clock;
    char *argv[513];
    char *env[513];
} Params;

static int cloneProcess(UserProcess *p,const OsClone *r);

static ProcessSlot *findPid(int pid) {
    for (unsigned i=0; i<sizeof processes/sizeof *processes; i++)
        if (pid>0 && processes[i].pid==pid && !processes[i].exited) return processes+i;
    return NULL;
}

static int canInspect(ProcessSlot *s) {
    return !UserUid() || (UserUid()==s->uid && UserUid()==s->euid);
}

int UserMaps(int pid,char *out) {
    ProcessSlot *s=findPid(pid);
    if (!s || !s->program) return -ENOENT;
    if (!canInspect(s)) return -EACCES;
    return VmmMaps(s->program->root,out,PROC_BUFSIZE);
}

static int groupExists(int tty,int pgid) {
    for (unsigned i=0; i<sizeof processes/sizeof *processes; i++) {
        ProcessSlot *q = processes+i;
        if (q->pid && !q->exited && q->tty==tty && q->pgid==pgid) return 1;
    }
    return 0;
}

static int jobError(UserProcess *p,int error) {
    p->error=error;
    return -1;
}

static void stopSlot(ProcessSlot *slot,int sig) {
    if (slot->stopped) return;
    slot->stopped=sig;
    slot->reportStop=1;
}

static void queueSignal(ProcessSlot *q,int sig) {
    if (!sig) return;
    if (sig==SIGSTOP) {
        stopSlot(q,sig);
        return;
    }
    if (sig==SIGCONT || sig==SIGKILL) {
        int wasStopped=q->stopped;
        q->stopped=q->reportStop=0;
        q->signals &= ~((1u<<SIGTSTP)|(1u<<SIGTTIN)|(1u<<SIGTTOU));
        if (sig==SIGCONT && !wasStopped) return;
    }
    q->signals |= 1u<<sig;
}

// A virtual terminal is a session boundary. Never send a signal to a
// different session, a free slot or a process which is already a zombie.
static int sendSignal(UserProcess *p,int pid,int sig) {
    ProcessSlot *self=p->slot;
    if (sig<0 || sig>=NSIG || pid==INT_MIN) return jobError(p,EINVAL);
    int sent=0, denied=0;
    for (unsigned i=0;i<sizeof processes/sizeof *processes;i++) {
        ProcessSlot *q=processes+i;
        if (!q->pid || q->exited || q->tty!=self->tty) continue;
        if (pid>0 ? pid!=q->pid : pid==-1 ? q==self :
            q->pgid!=(pid ? -pid : self->pgid)) continue;
        if (self->euid && self->euid!=q->uid) { denied=1; continue; }
        if (sig && (q->pid==1 || (q->leader && q!=self &&
            !(q->parent==self->pid && !self->euid && !self->session && !q->tty)))) continue;
        queueSignal(q,sig);
        sent=1;
    }
    return sent ? 0 : jobError(p,denied ? EPERM : ESRCH);
}

void UserPtySignal(int group,int sig) {
    if (activeUser && group>0) sendSignal(activeUser,-group,sig);
}
static int groupCall(UserProcess *p,unsigned op,int id,int group) {
    ProcessSlot *self=p->slot;
    if (op==SYS_KILL) return sendSignal(p,id,group);
    if (op==SYS_GETPGID || op==SYS_SETPGID) {
        ProcessSlot *q=id ? findPid(id) : self;
        if (!q || self->tty!=q->tty) return jobError(p,ESRCH);
        if (op==SYS_GETPGID) return q->pgid;
        if (q!=self && q->parent!=self->pid) return jobError(p,ESRCH);
        if (group<0) return jobError(p,EINVAL);
        if (!group) group=q->pid;
        if (q->leader && group!=q->pid) return jobError(p,EPERM);
        if (group!=q->pid && !groupExists(q->tty,group)) return jobError(p,EPERM);
        q->pgid=group;
        return 0;
    }
    if (!FdIsConsole(p->files,id)) return jobError(p,ENOTTY);
    if (op==SYS_TCGETPGRP) return foregroundGroup[self->tty];
    if (!self->leader && self->pgid!=foregroundGroup[self->tty] && group!=self->pgid)
        return jobError(p,EPERM);
    if (group<=0 || !groupExists(self->tty,group)) return jobError(p,ESRCH);
    foregroundGroup[self->tty]=group;
    return 0;
}

int UserAllocating(void) {
    return activeUser && activeUser->allocating;
}

// Never leave an address space, print, allocate, or schedule from malloc.
// Let the failing operation unwind its own partially built structures.
void UserAllocationFailed(size_t requested) {
    if (UserAllocating() && !activeUser->failedAllocation)
        activeUser->failedAllocation=requested ? requested : 1;
}

static int killable(const ProcessSlot *s) {
    return s->pid!=1 && s->program && !s->leader && !s->exited && s->program->api.Spawn &&
           !s->program->setupClient && !(s->signals & (1u<<SIGKILL));
}

#define SYS_COW_FAULT UINTPTR_MAX
static void outOfMemory(UserProcess *p,uintptr_t op,size_t requested) {
    ProcessSlot *victim=p->slot;
    // Charge the requester by default. A bad size must never let a normal
    // process nominate some other program for termination.
    if (!killable(victim)) {
        if (!victim->leader || op!=SYS_FORK) return;
        // If the shell can no longer fork, reclaim one large native job.
        // A size/fragmentation failure with ample free memory is just ENOMEM.
        size_t total,available,largest=0;
        HeapUsage(&total,&available);
        if (available>total/8) return;
        victim=NULL;
        for (unsigned i=0;i<PROC_SLOTS;i++) {
            ProcessSlot *s=processes+i;
            if (!killable(s) || s->program->loading) continue;
            UserProcess *q=s->program;
            size_t bytes=q->size+q->stack+q->mm->bytes+q->mm->heapSize;
            if (bytes>largest) { largest=bytes; victim=s; }
        }
        if (!victim) return;
    }
    unsigned count=1;
    queueSignal(victim,SIGKILL);
    // A failed fork or CoW split may have left many live copies. Follow parent links
    // before reparenting, without signalling unrelated pipeline members.
    if ((op==SYS_FORK || op==SYS_COW_FAULT) && victim==p->slot) {
        for (unsigned i=0;i<PROC_SLOTS;i++) {
            ProcessSlot *child=processes+i;
            if (!killable(child)) continue;
            ProcessSlot *q=child;
            while (q && q!=victim) q=findPid(q->parent);
            if (q) { queueSignal(child,SIGKILL); count++; }
        }
    }
    const char *name=victim->program->command.name;
    FsSerialPrintf("OOM: killed pid=%d name=%s tty=%d count=%u request=%llu\n",
        victim->pid,name,victim->tty+1,count,(unsigned long long)requested);
    kprintf("\nOut of memory: killed %s (PID %d, tty%d)\n",name,victim->pid,victim->tty+1);
}

// A stopped or background client must never suppress the console refresh.
static UserProcess *presenter[TTY_SLOTS];
// A presenter can delegate window terminals to its foreground desktop child.
// Each terminal remains accessible only to its direct parent.
static int windowManager(ProcessSlot *s) {
    UserProcess *server=presenter[s->tty];
    return server && (s->program==server ||
        (s->parent==server->slot->pid && s->pgid==server->slot->pgid &&
         s->euid==server->slot->euid));
}
int UserPresents(unsigned tty) {
    UserProcess *p=presenter[tty];
    return p && !p->slot->stopped && p->slot->pgid==foregroundGroup[tty];
}

int UserForeground(void) {
    if (!activeUser) return 1;
    ProcessSlot *slot=activeUser->slot;
    return slot->pgid==foregroundGroup[slot->tty];
}

static void resumePoint(UserProcess *p) {
    ProcessSlot *q=p->slot;
    while (q->stopped) ThreadYield();
    if (q->signals & (1u<<SIGKILL)) {
        p->fault=SIGKILL;
        UserLeave(128+SIGKILL);
    }
}

int UserConsoleRead(void) {
    UserProcess *p=activeUser;
    if (!p) return 0;
    if (!UserForeground()) {
        sendSignal(p,-p->slot->pgid,SIGTTIN);
    }
    return UserInterrupted();
}

static int waitChild(UserProcess *p, int pid, int *status, int options) {
    if ((options & ~(OS_WNOHANG|OS_WUNTRACED)) || pid==INT_MIN) {
        p->error = EINVAL;
        return -1;
    }
    for (;;) {
        int found = 0;
        for (unsigned i = 0; i < sizeof processes / sizeof *processes; ++i) {
            ProcessSlot *child = &processes[i];
            if (!child->pid || child->tgid!=child->pid || child->parent != p->slot->tgid ||
                (pid>0 && child->pid!=pid) ||
                (!pid && child->pgid!=p->slot->pgid) ||
                (pid < -1 && child->pgid!=-pid)) continue;
            found = 1;
            if (!child->exited) {
                if (!(options&OS_WUNTRACED) || !child->reportStop) continue;
                child->reportStop=0;
                if (status) *status=(child->stopped<<8)|0x7f;
                return child->pid;
            }
            if (status) memcpy(status, &child->status, sizeof *status);
            int result = child->pid;
            *child = (ProcessSlot){0};
            return result;
        }
        if (!found) {
            p->error = ECHILD;
            return -1;
        }
        if (options & OS_WNOHANG) return 0;
        if (UserInterrupted()) return jobError(p,EINTR);
        ThreadYield();
    }
}

static int checkVector(UserProcess *p, uintptr_t v) {
    if (!v) return 0;
    for (unsigned i = 0; i <= 512; ++i, v += sizeof(uintptr_t)) {
        uintptr_t item;
        if (!VmmUserRange(p->root, v, sizeof item, 0)) return EFAULT;
        memcpy(&item, (void *)v, sizeof item);
        if (!item) return 0;
        if (!stringOk(p, item, ARG_SPACE)) return EFAULT;
    }
    return E2BIG;
}

// Every physical terminal starts an authenticated session.
// A missing account database must never authorize a root shell.
static int alternateInit;
static InitMessage initMessage;
static int initClient, initPending;
static unsigned initSent;
static InitNotification notifications[32];
static unsigned notifyHead,notifyCount;
static int initRegistered;
static char *initArgs[]={"C:/bin/RUNIT.EXE",NULL};
static int useSystemd(void) {
    FsDirEntry entry;
    char choice[8];
    return FsFindPath((const CHAR8 *)"C:/etc/init.conf",&entry) &&
        !entry.IsDirectory && !entry.uid && !(entry.permissions & 0022) &&
        entry.FileSize == sizeof choice && FsReadFile(&entry, choice, sizeof choice)==sizeof choice &&
        !memcmp(choice, "systemd\n", sizeof choice) &&
        FsFindPath((const CHAR8 *)"C:/bin/SYSTEMD.EXE",&entry) &&
        !entry.IsDirectory && !entry.uid && !(entry.permissions & 0022);
}
void UserBootNetwork(void) {
    FsDirEntry entry;
    if (useSystemd() && FsFindPath((const CHAR8 *)"C:/bin/SYSTEMD-NETWORKD.EXE",&entry) &&
        !entry.IsDirectory && !entry.uid && !(entry.permissions & 0022) &&
        FsFindPath((const CHAR8 *)"C:/etc/systemd/system/systemd-networkd.service",&entry) &&
        !entry.IsDirectory && !entry.uid && !(entry.permissions & 0022)) {
        IpEnsure();
        return;
    }
    IpBoot();
}
static struct InitChannel {
    int server,client,state;
    unsigned sent;
    InitCall call;
} channels[INIT_CHANNELS];

int UserStartInit(void) {
    TtyEnable();
    if (useSystemd()) {
        alternateInit=1;
        initArgs[0]="C:/bin/SYSTEMD.EXE";
    }
    FsSerialPrintf("Starting %s as PID 1\n",initArgs[0]);
    return ExecPeProgram(initArgs[0],initArgs);
}
static char *const loginArgs[]={"C:/bin/login.exe",NULL};
int UserStartShell(void) {
    TtyEnable();
    for (;;) {
        int rc=ExecPeProgram(loginArgs[0],loginArgs);
        if (rc<0) return rc;
    }
}

static int listNames(const char *path, char *out, unsigned capacity) {
#ifdef EDOS_FUSE
    if (FusePath(path)) return FuseList(path,out,capacity);
#endif
    FsDirEntry dir;
    char full[256];
    int node=DevLookup(path);
    if (node) return DevList(node,out,capacity);
    if (ProcPath(path,full)) return ProcList(full,out,capacity);
    if (!FsResolvePath(path,full) || !FsFindPath((const CHAR8 *)full,&dir)) {
        errno=ENOENT;
        return -1;
    }
    if (!dir.IsDirectory) { errno=ENOTDIR; return -1; }
    int access=FsAccess(path,5,0);
    if (access) { errno=access; return -1; }
    FsDirEntry *entries=HeapTryAlloc(capacity*sizeof(*entries));
    if (!entries) { errno=ENOMEM; return -1; }
    unsigned count=FsListDir(&dir,entries,capacity);
    if (!strcmp(full,"C:/")) {
        const char *roots[]={"proc","dev","mnt"};
        for (unsigned k=0;k<3 && count<capacity;k++) {
            unsigned i=0;
            for (;i<count;i++) {
                const CHAR8 *name=entries[i].LongName[0] ? entries[i].LongName : entries[i].Name;
                if (!strcasecmp((const char *)name,roots[k])) break;
            }
            if (i==count) {
                memset(entries+count,0,sizeof(*entries));
                strcpy((char *)entries[count++].Name,roots[k]);
            }
        }
    }
    for (unsigned i=0;i<count;i++) {
        const CHAR8 *name=entries[i].LongName[0] ? entries[i].LongName : entries[i].Name;
        strncpy(out+i*256,(const char *)name,255);
        out[i*256+255]=0;
    }
    free(entries);
    return count;
}

// No scheduling during the sample. Never export kernel pointers or arguments.
static void sampleTasks(OsTaskSample *out) {
    memset(out,0,sizeof *out);
    out->tty=TtyCurrent()+1;
    out->uptimeMs=ClockUptimeMs();
    out->hz=PROC_HZ;
    out->threads=ThreadCount();
    out->network=IpActive();
    out->inputWorker=KbdWorkerId();
    out->ioWorker=ProcWorkerId();
    ProcCounters(&out->user,&out->system,&out->idle,&out->polls);
    HeapUsage(&out->total,&out->available);
    DiskCacheStats(&out->hits,&out->misses);
    for (unsigned i=0;i<OS_ADAPTER_LIMIT;i++) {
        const NetInfo *dev=NetGetInfo(i);
        if (!dev) break;
        OsAdapter *a=&out->net[out->adapters++];
        snprintf(a->name,sizeof a->name,"%s",dev->name);
        a->link=dev->link;
        a->address=IpAddress(i);
        a->rx=dev->rx; a->tx=dev->tx; a->errors=dev->errors;
        a->received=dev->received; a->sent=dev->sent;
    }
    _Static_assert(PROC_SLOTS<=OS_TASK_LIMIT,"task sample capacity");
    for (unsigned i=0;i<PROC_SLOTS;i++) {
        ProcInfo info;
        if (!UserSnapshot(i,&info)) continue;
        ProcessSlot *s=processes+i;
        OsTask *t=&out->tasks[out->count++];
        t->pid=info.pid; t->parent=info.parent; t->group=info.group;
        t->tty=info.tty; t->session=info.session; t->uid=info.euid;
        t->priority=s->priority; t->leader=s->leader;
        t->ticks=info.ticks; t->start=info.start; t->bytes=info.bytes;
        t->state=info.state;
        strcpy(t->name,info.command.name);
        if (*s->owner) strcpy(t->owner,s->owner);
        else if (!s->euid) strcpy(t->owner,"root");
        else snprintf(t->owner,sizeof t->owner,"uid %u",s->euid);
        if (s->program) for (int j=0;j<OS_FD_LIMIT;j++)
            if (s->program->files[j].file) t->handles++;
    }
}

unsigned UserQuantum(void) {
    return activeUser ? 1u << (1+activeUser->slot->priority) : 2;
}

static int canManage(ProcessSlot *s) {
    return s && s->pid!=1 && s->program && !s->leader && s!=activeUser->slot &&
           (!UserUid() || (s->uid==UserUid() && s->euid==UserUid()));
}

static int taskControl(int pid,uint64_t start,unsigned action) {
    ProcessSlot *s=findPid(pid);
    if (!s || s->start!=start) return ESRCH;
    if (!canManage(s) || presenter[s->tty]==s->program) return EPERM;
    switch (action) {
    case TASK_STOP: queueSignal(s,SIGSTOP); break;
    case TASK_RESUME: queueSignal(s,SIGCONT); break;
    case TASK_END: queueSignal(s,SIGKILL); break;
    case TASK_KILL_TREE: {
        // Check the entire tree before changing any process, including
        // protection for the caller, its ancestors and other users.
        unsigned char member[PROC_SLOTS]={0};
        member[s-processes]=1;
        for (unsigned pass=0;pass<PROC_SLOTS;pass++) {
            int changed=0;
            for (unsigned i=0;i<PROC_SLOTS;i++) {
                ProcessSlot *q=processes+i;
                if (member[i] || !q->program) continue;
                ProcessSlot *parent=findPid(q->parent);
                if (parent && member[parent-processes]) {
                    if (!canManage(q)) return EPERM;
                    member[i]=1;
                    changed=1;
                }
            }
            if (!changed) break;
        }
        for (unsigned i=0;i<PROC_SLOTS;i++) if (member[i]) queueSignal(processes+i,SIGKILL);
        break;
    }
    case TASK_LOW: case TASK_NORMAL: case TASK_HIGH:
        if (action==TASK_HIGH && UserUid()) return EPERM;
        s->priority=(int)action-TASK_NORMAL;
        break;
    default: return EINVAL;
    }
    return 0;
}

// A blocked syscall can hold a validated user pointer across ThreadYield.
// Reject destructive changes only while its user span is in use.
static int memoryBusy(UserProcess *p,uintptr_t addr,size_t size) {
    if (p->mm->refs==1) return 0;
    for (int i=0;i<PROC_SLOTS;i++) {
        UserProcess *q=processes[i].program;
        if (!q || q==p || q->mm!=p->mm || !q->inside) continue;
        switch (q->inside-1) {
        case SYS_FUTEX: case SYS_POLL: case SYS_SELECT: case SYS_CLONE: break;
        case SYS_READ: case SYS_WRITE:
            if (q->pinSize && addr<q->pin+q->pinSize && q->pin<addr+PAGE_ROUND(size)) return 1;
            break;
        default: return 1;
        }
    }
    return 0;
}
static void terminatePeers(ProcessSlot *s) {
    for (int i=0;i<PROC_SLOTS;i++) {
        ProcessSlot *q=processes+i;
        if (q!=s && q->tgid==s->tgid && q->program) {
            queueSignal(q,SIGKILL);
        }
    }
}

static intptr_t heldIO(UserProcess *p,int op,uintptr_t fd,uintptr_t addr,size_t n) {
    if (fd>=OS_FD_LIMIT || !p->files[fd].file) return jobError(p,EBADF);
    p->held=p->files[fd];
    FdRetain(&p->held);
    intptr_t rc=FdCall(&p->api,&p->held,op,0,addr,n);
    FdRelease(&p->held);
    return rc;
}
static intptr_t sys_execve(UserProcess *p,uintptr_t a,uintptr_t b,uintptr_t c) {
    ProcessSlot *s=p->slot;
    OsApi *api=&p->api;
    if (s->tgid!=s->pid) return jobError(p,EBUSY);
    if (!stringOk(p, a, 512)) return jobError(p,EFAULT);
    p->error = checkVector(p, b);
    if (!p->error) p->error = checkVector(p, c);
    if (p->error) return -1;
    // The loader stages a new image without switching CR3. Only leave
    // the old image after the loader has unwound and released its buffers.
    // The DOS emulator remains restricted to the authenticated root shell.
    // Run it synchronously in the forked shell child, never as a PE image.
    if ((p->shell || p->dosChild) && !UserUid() && !FsAccess((char *)a,1,0) &&
        IsDosExecutable((char *)a)) {
        char *args[16] = {(char *)a};
        char *const *in = (char *const *)b;
        int n = 1;
        if (in && in[0]) {
            while (in[n]) {
                if (n == 15) return jobError(p,E2BIG);
                args[n] = in[n];
                n++;
            }
        }
        int status = RunDosArgv(n,args,0);
        FsFlushWrites();
        UserLeave(status < 0 ? 126 : status);
    }
    p->loading = 1;
    p->execEnv = (char *const *)c;
    int rc = api->Spawn((char *)a, (char *const *)b);
    p->loading = 0;
    p->execEnv = NULL;
    if (p->replacement) UserLeave(0);
    p->error = rc == -3 ? ENOMEM : rc == -2 ? ENOEXEC :
               rc == -4 ? E2BIG : errno ? errno : ENOENT;
    return -1;
}

// Typed kernel-side data for translated structures. Never accept a kernel
// pointer in a user register, even when the two layouts happen to match.
typedef struct {
    const char *resolved;
    union {
    OsMap map;
    OsClone clone;
    OsFutex futex;
    OsXattr xattr;
    struct stat st;
    struct timespec time;
    struct { struct timespec request,remaining; } sleep;
    };
} TranslatedArg;

static intptr_t dispatch(UserProcess *p,uintptr_t op,uintptr_t a,uintptr_t b,uintptr_t c,
                         TranslatedArg *arg) {
    OsApi *api = &p->api;
    const OsFileApi *f = api->Files;
    const OsClockApi *clock = api->Clock;
#define VALID(addr, n, w) VmmUserRange(p->root, (addr), (n), (w))
    // The installer's in-memory compiler has no process-launch capability.
    if (!api->Spawn && (op == SYS_FORK || op == SYS_EXECVE)) {
        p->error = EPERM;
        return -1;
    }
#ifdef EDOS_NO_TLS
    if (op==SYS_TLS_SOCKETPAIR || op==SYS_TLS_EXCHANGE) return jobError(p,ENOSYS);
#else
    if (op==SYS_TLS_SOCKETPAIR) {
        // Only the isolated HTTPS child may attach to the active exchange.
        if (api->Spawn || !f || f->Open!=TlsOpen) return jobError(p,EPERM);
        if (a!=OS_AF_UNIX || b!=OS_SOCK_STREAM || c) return jobError(p,EINVAL);
        return TlsSocketPair(p->files);
    }
#endif
    if (!api->Spawn && op >= SYS_GETCWD && op!=SYS_EXIT_GROUP) {
        p->error = EPERM;
        return -1;
    }
    ProcessSlot *s=p->slot;
    int err;
    switch (op) {
    case SYS_MMAP: {
        if (!arg && !VALID(a,sizeof(OsMap),0)) break;
        OsMap r=arg?arg->map:*(OsMap *)a;
        if ((r.flags&MAP_FIXED) && memoryBusy(p,r.addr,r.length)) return jobError(p,EBUSY);
        intptr_t result=MapCreate(p->mm,p->files,&r,&api->Screen);
        return result<0?jobError(p,-result):result;
    }
    case SYS_MUNMAP: case SYS_MPROTECT: case SYS_MSYNC:
        if (op!=SYS_MSYNC && memoryBusy(p,a,b)) return jobError(p,EBUSY);
        err=MapChange(p->mm,op,a,b,op==SYS_MUNMAP?0:c);
        return err?jobError(p,err):0;
    case SYS_POLL:
        err=UserPoll(p->root,p->files,a,b,c);
        return err<0?jobError(p,-err):err;
    case SYS_SELECT: {
        if (!VALID(b,sizeof(OsSelect),0)) break;
        OsSelect r=*(OsSelect *)b;
        err=UserSelect(p->root,p->files,a,&r);
        return err<0?jobError(p,-err):err;
    }
    case SYS_CLONE: {
        if (!arg && !VALID(a,sizeof(OsClone),0)) break;
        OsClone r=arg?arg->clone:*(OsClone *)a;
        return cloneProcess(p,&r);
    }
    case SYS_FUTEX: {
        if (!arg && !VALID(a,sizeof(OsFutex),0)) break;
        OsFutex r=arg?arg->futex:*(OsFutex *)a;
        err=UserFutex(p->root,&r);
        return err<0?jobError(p,-err):err;
    }
    case SYS_ARCH_PRCTL:
        if(a==ARCH_EDOS_CPU_COUNTS) {
            if(!VALID(b,8,1)) break;
            unsigned counts[2]={SmpCount(),SmpConfigured()};
            memcpy((void *)b,counts,sizeof counts);
            return 0;
        }
        if(a==ARCH_EDOS_GET_AFFINITY || a==ARCH_EDOS_SET_AFFINITY) {
            if(!VALID(b,8,a==ARCH_EDOS_GET_AFFINITY)) break;
            unsigned *arg=(void *)b;
            ProcessSlot *target=arg[0]?findPid(arg[0]):s;
            if(!target || target->tgid!=s->tgid || !target->program) return jobError(p,ESRCH);
            if(a==ARCH_EDOS_GET_AFFINITY) arg[1]=target->affinity;
            else {
                unsigned mask=arg[1]&SmpMask();
                if(!mask) return jobError(p,EINVAL);
                // All kernel transitions and initial execution require the BSP.
                if(!(mask&1)) return jobError(p,ENOTSUP);
                target->affinity=mask;
            }
            return 0;
        }
        if(a==ARCH_EDOS_STACK) {
            if(!VALID(b,16,1)) break;
            uint64_t bounds[2]={TOP-p->stack,p->stack};
            memcpy((void *)b,bounds,sizeof bounds);
            return 0;
        }
        if (a==ARCH_SET_FS || a==ARCH_SET_GS) {
            if (b>=0x800000000000ull) return jobError(p,EPERM);
            if (a==ARCH_SET_FS) p->fs=b; else p->gs=b;
            UserLoadTls();
            return 0;
        }
        if (a!=ARCH_GET_FS && a!=ARCH_GET_GS) return jobError(p,EINVAL);
        if (!VALID(b,8,1)) break;
        *(uint64_t *)b=a==ARCH_GET_FS?p->fs:p->gs;
        return 0;
    case SYS_GETTID: return s->pid;
    case SYS_SET_TID_ADDRESS:
        if (a && !VALID(a,4,1)) break;
        p->clearTid=a;
        return s->pid;
    case SYS_SIGMASK: {
        if ((b && !VALID(b,sizeof(sigset_t),0)) || (c && !VALID(c,sizeof(sigset_t),1))) break;
        uint32_t mask=b?*(sigset_t *)b:0;
        if (c) *(sigset_t *)c=p->mask;
        if (!b) return 0;
        mask&=~((1u<<SIGKILL)|(1u<<SIGSTOP));
        if (a==SIG_SETMASK) p->mask=mask;
        else if (a==SIG_BLOCK) p->mask|=mask;
        else if (a==SIG_UNBLOCK) p->mask&=~mask;
        else return jobError(p,EINVAL);
        return 0;
    }
    case SYS_SIGRETURN: {
        if (!p->signalDepth) return jobError(p,EINVAL);
        SignalFrame *save=p->signals+--p->signalDepth;
        p->mask=save->mask;
        p->error=save->error;
        p->inside=0;
        UserRestoreSignal(save);
    }
    case SYS_EXIT_GROUP: {
        ProcessSlot *leader=findPid(s->tgid);
        if (leader && !leader->groupExit) leader->groupExit=1+(a&255);
        terminatePeers(s);
        UserLeave((int)a);
    }
    case SYS_WINDOW_TTY: {
        if (a==WT_DIMENSIONS) return ConsoleDimensions();
        if (a==WT_ATTACH) {
            ProcessSlot *owner=findPid(s->parent);
            if (!owner || s->leader || s->tty>=TTY_COUNT || !owner->program ||
                !windowManager(owner) || owner->tty!=s->tty)
                return jobError(p,EPERM);
            for (int t=TTY_COUNT;t<TTY_SLOTS;t++) {
                unsigned i=0;
                while (i<PROC_SLOTS && (!processes[i].pid || processes[i].tty!=t)) i++;
                if (i<PROC_SLOTS) continue;
                if (FdNewConsole(p->files)) return jobError(p,ENOMEM);
                memset(ports+(t-TTY_COUNT),0,sizeof *ports);
                WindowScreenReset(t);
                WindowInputReset(t);
                s->tty=t;
                s->leader=1;
                s->session=s->pid;
                foregroundGroup[t]=s->pgid=s->pid;
                ThreadAttachTty(t);
                return t+1;
            }
            return jobError(p,EAGAIN);
        }
        if (a==WT_LAUNCH) {
            if (s->tty<TTY_COUNT || !UserForeground()) return jobError(p,ENOTTY);
            if (!VALID(c,sizeof(OsWindowLaunch),0)) break;
            WindowPort *port=ports+(s->tty-TTY_COUNT);
            if (port->launch.program[0]) return jobError(p,EAGAIN);
            ProcessSlot *leader=NULL;
            for (unsigned i=0;i<PROC_SLOTS;i++)
                if (processes[i].pid && processes[i].leader && processes[i].tty==s->tty)
                    leader=processes+i;
            ProcessSlot *desktop=leader?findPid(leader->parent):NULL;
            if (!desktop || !windowManager(desktop) || desktop->euid!=s->euid ||
                desktop->egid!=s->egid) return jobError(p,EPERM);
            OsWindowLaunch request=*(OsWindowLaunch *)c;
            if (!request.program[0] || !memchr(request.program,0,sizeof request.program) ||
                !memchr(request.path,0,sizeof request.path)) return jobError(p,EINVAL);
            port->launch=request;
            return 0;
        }
        if (a==WT_PUBLISH || a==WT_POLL || a==WT_SURFACE) {
            if (s->tty<TTY_COUNT || !UserForeground()) return jobError(p,ENOTTY);
            WindowPort *port=ports+(s->tty-TTY_COUNT);
            OsWindowFrame *frame=&port->frame;
            if (a==WT_POLL) {
                if (frame->owner!=s->pid || port->head==port->tail) return 0;
                if (!VALID(c,sizeof(OsWindowEvent),1)) break;
                memcpy((void *)c,&port->queue[port->head++%32],sizeof(OsWindowEvent));
                return 1;
            }
            if (!c) {
                // A resize retires the pixel storage but keeps queued input.
                if (a==WT_SURFACE) {
                    if (frame->owner==s->pid) port->pixels=0;
                } else releaseFrame(s);
                return 0;
            }
            if (a==WT_SURFACE) {
                if (!VALID(c,sizeof(OsPixelSurface),0)) break;
                OsPixelSurface surface=*(OsPixelSurface *)c;
                if (!surface.width || !surface.height || surface.width>4096 || surface.height>4096 ||
                    surface.pitch<surface.width*4 || surface.pitch>16384 || (surface.pitch&3))
                    return jobError(p,EINVAL);
                size_t span=(surface.height-1)*surface.pitch+surface.width*4;
                if (!VALID(surface.pixels,span,0)) break;
                if (frame->owner!=s->pid) port->head=port->tail=0;
                port->pixels=surface.pixels;
                port->pitch=surface.pitch;
                frame->version++;
                frame->owner=s->pid;
                frame->width=surface.width;
                frame->height=surface.height;
                frame->count=1;
                frame->words[0]=OS_PIXELS;
                memcpy(frame->title,surface.title,sizeof frame->title);
                frame->title[sizeof frame->title-1]=0;
                return 0;
            }
            if (!VALID(c,sizeof *frame,0)) break;
            const OsWindowFrame *src=(const OsWindowFrame *)c;
            if (src->count>OS_WORDS || src->width>8192 || src->height>8192)
                return jobError(p,EINVAL);
            if (frame->owner!=s->pid) port->head=port->tail=0;
            port->pixels=0;
            unsigned version=frame->version+1;
            memcpy(frame,src,sizeof *frame);
            frame->owner=s->pid;
            frame->version=version;
            frame->title[sizeof frame->title-1]=0;
            return 0;
        }
        // Keep the last screen readable until waitpid reaps the leader.
        ProcessSlot *q=NULL;
        for (unsigned i=0;i<PROC_SLOTS;i++)
            if (b && processes[i].pid==(int)b) { q=processes+i; break; }
        if (!q || q->parent!=s->pid || !q->leader || q->tty<TTY_COUNT ||
            !windowManager(s)) return jobError(p,EPERM);
        WindowPort *port=ports+(q->tty-TTY_COUNT);
        if (a==WT_RECEIVE) {
            if (!port->launch.program[0]) return 0;
            if (!VALID(c,sizeof(OsWindowLaunch),1)) break;
            *(OsWindowLaunch *)c=port->launch;
            memset(&port->launch,0,sizeof port->launch);
            return 1;
        }
        if (a==WT_REGION) {
            if (!VALID(c,sizeof(OsPixelRegion),0)) break;
            OsPixelRegion r=*(OsPixelRegion *)c;
            OsWindowFrame *f=&port->frame;
            ProcessSlot *owner=findPid(f->owner);
            if (!port->pixels || !owner || !owner->program || owner->tty!=q->tty ||
                f->version!=r.version) return jobError(p,EAGAIN);
            if (!r.width || !r.height || r.x>=f->width || r.y>=f->height ||
                r.width>f->width-r.x || r.height>f->height-r.y ||
                r.width*r.height>16384) return jobError(p,EINVAL);
            unsigned bytes=r.width*4;
            if (!VALID(r.dest,bytes*r.height,1)) break;
            for (unsigned i=0;i<r.height;i++) {
                uint64_t src=port->pixels+(r.y+i)*port->pitch+r.x*4;
                if (!VmmReadUser(owner->program->root,(void *)(r.dest+i*bytes),src,bytes))
                    return jobError(p,EFAULT);
            }
            return 0;
        }
        if (a==WT_FRAME) {
            if (!VALID(c,sizeof(OsWindowFrame),1)) break;
            if (((OsWindowFrame *)c)->version==port->frame.version) return 0;
            memcpy((void *)c,&port->frame,sizeof port->frame);
            return 1;
        }
        if (a==WT_SEND) {
            if (!VALID(c,sizeof(OsWindowEvent),0)) break;
            if (!port->frame.owner || port->tail-port->head>=32) return 0;
            memcpy(&port->queue[port->tail++%32],(void *)c,sizeof(OsWindowEvent));
            return 1;
        }
        if (a==WT_DRAIN) {
            if (!VALID(c,WT_CHUNK,1)) break;
            return WindowDrain(q->tty,(char *)c);
        }
        if (a==WT_READ) {
            if (!VALID(c,sizeof(OsTextScreen),1)) break;
            return WindowScreenRead(q->tty,(void *)c,((OsTextScreen *)c)->sequence);
        }
        if (q->exited) return jobError(p,ESRCH);
        if (a==WT_INPUT) {
            if (!VALID(c,8,0)) break;
            const char *bytes=(const char *)c;
            unsigned n=0;
            while (n<8 && bytes[n]) n++;
            return WindowInput(q->tty,bytes,n);
        }
        if (a==WT_CLOSE) { queueSignal(q,SIGKILL); return 0; }
        return jobError(p,EINVAL);
    }
    case SYS_TASK_SAMPLE:
        if (b!=sizeof(OsTaskSample) || !VALID(a,sizeof(OsTaskSample),1)) break;
        sampleTasks((OsTaskSample *)a);
        return 0;
    case SYS_TASK_CONTROL:
        if (!UserForeground()) return jobError(p,EPERM);
        err=taskControl((int)a,b,(unsigned)c);
        return err ? jobError(p,err) : 0;
    case SYS_TASK_SERVICE:
        if (InstallerActive) return jobError(p,EPERM);
        if (s->pid!=channels[INIT_NETWORK].server || (a!=SERVICE_DHCP && a!=SERVICE_OFFLINE)) {
            if (UserUid() || !UserForeground() || TtyVisible()!=TtyCurrent() ||
                !FdIsConsole(p->files,0)) return jobError(p,EPERM);
        }
        if (a==SERVICE_FLUSH) return FsFlushWrites() ? 0 : jobError(p,EIO);
        if (a==SERVICE_OFFLINE) { IpStop(); return 0; }
        if (a!=SERVICE_DHCP || b>=OS_ADAPTER_LIMIT || !NetGetInfo(b)) return jobError(p,EINVAL);
        err=IpStartDhcp(b);
        return err ? jobError(p,-err) : 0;
    case SYS_SWITCH_TTY:
        if (!UserForeground() || TtyVisible()!=TtyCurrent() || !FdIsConsole(p->files,0))
            return jobError(p,EPERM);
        return a && a<=TTY_COUNT && TtyRequest(a-1) ? 0 : jobError(p,EINVAL);
    case SYS_GETUID: return s->uid;
    case SYS_GETGID: return s->gid;
    case SYS_GETEUID: return s->euid;
    case SYS_GETEGID: return s->egid;
    case SYS_ACCOUNT: {
        if (a==ACCOUNT_CANCEL) { p->authenticated=0; return 0; }
        if (a>ACCOUNT_LAST || !VALID(b,sizeof(OsAccount),1)) break;
        if (!UserForeground() || (!FdIsConsole(p->files,0) &&
            (a!=ACCOUNT_CHANGE || UserUid()))) return jobError(p,ENOTTY);
        p->authenticated=0;
        OsAccount request=*(OsAccount *)b;
        err=AccountRequest(a,&request);
        memset(request.password,0,sizeof request.password);
        memset(request.replacement,0,sizeof request.replacement);
        *(OsAccount *)b=request;
        if (err) return jobError(p,err);
        if (a<=ACCOUNT_SU || a==ACCOUNT_SUDO) {
            // One credential transition only, never inherited or exec'd.
            p->authenticated=1;
            strcpy(p->authenticatedName,request.name);
            p->targetUid=request.uid;
            p->targetGid=request.gid;
        }
        return 0;
    }
    case SYS_SETUID:
        if (p->mm->refs>1 || p->group->refs>1) return jobError(p,EBUSY);
        if (a>=UINT16_MAX) return jobError(p,EINVAL);
        if (s->euid && a!=s->uid && !(p->authenticated && a==p->targetUid &&
            s->gid==p->targetGid)) return jobError(p,EPERM);
        if (p->authenticated && a==p->targetUid) strcpy(s->owner,p->authenticatedName);
        else if (s->euid!=a) s->owner[0]=0;
        p->authenticated=0;
        s->uid=s->euid=a;
        return 0;
    case SYS_SETGID:
        if (p->mm->refs>1 || p->group->refs>1) return jobError(p,EBUSY);
        if (a>=UINT16_MAX) return jobError(p,EINVAL);
        if (s->euid && a!=s->gid && !(p->authenticated && a==p->targetGid)) return jobError(p,EPERM);
        s->gid=s->egid=a;
        return 0;
    case SYS_CHMOD: case SYS_CHOWN:
        if (!stringOk(p,a,256)) break;
        if (ProcPath((char *)a,NULL) || DevLookup((char *)a)) return jobError(p,EROFS);
        if (op==SYS_CHOWN && (b>UINT16_MAX || c>UINT16_MAX)) return jobError(p,EINVAL);
        err=op==SYS_CHMOD ? FsSetOwnerMode((char *)a,-1,-1,b&0777) :
            FsSetOwnerMode((char *)a,b==UINT16_MAX ? -1 : (int)b,c==UINT16_MAX ? -1 : (int)c,-1);
        return err ? jobError(p,err) : 0;
    case SYS_TTY_SECRET:
        if (a && (!UserForeground() || !FdIsConsole(p->files,0))) return jobError(p,ENOTTY);
        if (!a && !p->secret) return 0;
        p->secret=!!a;
        KbdSecret(p->secret);
        return 0;
    case SYS_INIT:
        if (a==INIT_FALLBACK && alternateInit && s->pid==1 && !initRegistered) {
            if (IpActive()<0) IpBoot();
            return 0;
        }
        if (a==INIT_VISIBLE && s->pid==1 && initRegistered) return TtyVisible()+1;
        if (a>=INIT_BIND && a<=INIT_COLLECT) {
            if (!initRegistered || b>=INIT_CHANNELS) return jobError(p,ENOSYS);
            struct InitChannel *ch=channels+b;
            if (a==INIT_BIND) {
                if (s->parent!=1 || s->uid || s->euid || s->session || s->leader)
                    return jobError(p,EPERM);
                if (ch->server) return jobError(p,EADDRINUSE);
                ch->server=s->pid;
                if (b==INIT_NETWORK) NetInit();
                return 0;
            }
            if (!ch->server) return jobError(p,ENOTCONN);
            if (!VALID(c,sizeof(InitCall),a==INIT_TAKE || a==INIT_COLLECT)) break;
            if (a==INIT_CALL) {
                if (s->uid || s->euid) return jobError(p,EPERM);
                if (ch->client && (unsigned)(ClockUptimeMs()-ch->sent)<5000)
                    return jobError(p,EBUSY);
                memcpy(&ch->call,(void *)c,sizeof ch->call);
                ch->call.host[sizeof ch->call.host-1]=0;
                ch->client=s->pid;
                ch->sent=ClockUptimeMs();
                ch->state=1;
                return 0;
            }
            if (a==INIT_COLLECT) {
                if (ch->client!=s->pid) return jobError(p,EPERM);
                if (ch->state!=3) return 0;
                memcpy((void *)c,&ch->call,sizeof ch->call);
                ch->client=ch->state=0;
                return 1;
            }
            if (s->pid!=ch->server) return jobError(p,EPERM);
            if (a==INIT_TAKE) {
                if (ch->state!=1) return 0;
                memcpy((void *)c,&ch->call,sizeof ch->call);
                ch->state=2;
                return 1;
            }
            if (ch->state!=2) return jobError(p,EINVAL);
            memcpy(&ch->call,(void *)c,sizeof ch->call);
            ch->state=3;
            return 0;
        }
        if (a==INIT_REGISTER) {
            if (!alternateInit || s->pid!=1) return jobError(p,EPERM);
            if (b==TTY_COUNT) TtyManaged();
            initRegistered=1;
            return 0;
        }
        if (a==INIT_BOOTED) return initRegistered;
        if (a==INIT_NOTIFY) {
            if (!initRegistered) return jobError(p,ENOSYS);
            ProcessSlot *leader=findPid(s->tgid);
            if (!leader || leader->parent!=1) return jobError(p,EPERM);
            if (!c || c>=sizeof notifications[0].text) return jobError(p,EMSGSIZE);
            if (!VALID(b,c,0)) break;
            if (notifyCount==32) return jobError(p,EAGAIN);
            InitNotification *msg=&notifications[(notifyHead+notifyCount)%32];
            msg->pid=leader->pid;
            memcpy(msg->text,(void *)b,c);
            msg->text[c]=0;
            notifyCount++;
            return 1;
        }
        if (a==INIT_READ_NOTIFY) {
            if (s->pid!=1) return jobError(p,EPERM);
            if (!notifyCount) return 0;
            if (c!=sizeof(InitNotification) || !VALID(b,c,1)) break;
            memcpy((void *)b,notifications+notifyHead,c);
            notifyHead=(notifyHead+1)%32;
            notifyCount--;
            return 1;
        }
        // One outstanding control transaction. No pointers cross address spaces.
        if (a>=INIT_SEND && a<=INIT_RESULT) {
            if (!alternateInit) return jobError(p,ENOSYS);
            const size_t prefix=offsetof(InitMessage,details);
            if ((c!=prefix && c!=offsetof(InitMessage,jobStart) && c!=sizeof(InitMessage)) || !VALID(b,c,a==INIT_RECEIVE || a==INIT_RESULT)) break;
            InitMessage *m=(InitMessage *)b;
            if (a==INIT_SEND) {
                if (initClient && (unsigned)(ClockUptimeMs()-initSent)<5000) return jobError(p,EBUSY);
                // Only the original prefix contains request fields.
                InitMessage request;
                memcpy(&request,m,prefix);
                if (request.action<UNIT_LIST || request.action>UNIT_STATUS_TEXT) return jobError(p,EINVAL);
                if (request.action!=UNIT_LIST && request.action!=UNIT_STATUS &&
                    request.action!=UNIT_STATUS_TEXT && request.action!=UNIT_ACTIVE && request.action!=UNIT_FAILED && request.action!=UNIT_ENABLED &&
                    (s->uid || s->euid)) return jobError(p,EPERM);
                request.name[sizeof request.name-1]=0;
                memset(&initMessage,0,sizeof initMessage);
                memcpy(&initMessage,&request,prefix);
                initSent=ClockUptimeMs();
                initClient=s->pid;
                initPending=1;
                return 0;
            }
            if (a==INIT_RESULT) {
                if (initClient!=s->pid) return jobError(p,EPERM);
                if (initPending) return 0;
                memcpy(m,&initMessage,c);
                initClient=0;
                return 1;
            }
            if (s->pid!=1) return jobError(p,EPERM);
            if (a==INIT_RECEIVE) {
                if (initPending!=1) return 0;
                memcpy(m,&initMessage,c);
                initPending=2;
                return 1;
            }
            if (initPending!=2) return jobError(p,EINVAL);
            memcpy(&initMessage,m,c);
            initPending=0;
            return 0;
        }
        if (s->uid || s->euid) return jobError(p,EPERM);
        if (a==1) { rebootRequested=1; return 0; }
        if (a==2) return rebootRequested;
        if (a==4 && s->parent==1 && !s->tty && !s->session) {
            foregroundGroup[0]=s->pgid;
            return 0;
        }
        if (a==3 && s->pid==1) {
            // Stage 2 may have died before it could stop its services.
            for (unsigned i=0;i<PROC_SLOTS;i++) {
                ProcessSlot *q=processes+i;
                if (q!=s && q->program && !q->tty) queueSignal(q,SIGKILL);
            }
            return 0;
        }
        if (a==INIT_GETTY) {
            if (!initRegistered || s->parent!=1 || b<1 || b>TTY_COUNT || s->session || s->leader ||
                s->tty || !FdIsConsole(p->files,0)) return jobError(p,EPERM);
            unsigned tty=b-1;
            for (unsigned i=0;i<PROC_SLOTS;i++)
                if (processes[i].leader && processes[i].tty==tty && processes[i].program)
                    return jobError(p,EBUSY);
            if (!ConsoleAllocate(tty) || FdNewConsole(p->files)) return jobError(p,ENOMEM);
            s->tty=tty;
            s->leader=1;
            s->session=foregroundGroup[tty]=s->pgid=s->pid;
            ThreadAttachTty(tty);
            if (!tty) KlogBootConsole(0);
            return 1;
        }
        if (a || s->tty || s->pid==1 || s->session || !FdIsConsole(p->files,0))
            return jobError(p,EPERM);
        for (unsigned i=0;i<PROC_SLOTS;i++)
            if (processes[i].leader && !processes[i].tty && processes[i].program)
                return jobError(p,EBUSY);
        s->leader=1;
        s->session=foregroundGroup[0]=s->pgid=s->pid;
        // tty1 is ready for login. Earlier runit
        // scripts also execute sh, so loading the shell image is too early.
        KlogBootConsole(0);
        return 1; // Older runit versions also must exec LOGIN.EXE.
    case SYS_REBOOT:
        if (s->uid) return jobError(p,EPERM);
        if (!FsFlushWrites()) return jobError(p,EIO);
        AtkbdcReboot();
        return jobError(p,EIO);
    case SYS_TIME_ZONE: return ClockZoneMinutes()-PREF_ZONE_MIN;
    case SYS_NTP_STATUS: return NtpStatus(a);
    case SYS_TIME_CONFIG:
    case SYS_NTP_START: {
        if (s->uid) return jobError(p,EPERM);
        if (!VALID(a,PREF_HOST_SIZE,0)) break;
        char host[PREF_HOST_SIZE];
        memcpy(host,(void *)a,sizeof host);
        if (!prefValidHost(host)) return jobError(p,EINVAL);
        if (op==SYS_NTP_START) return NtpStart(host);
        if (b>PREF_ZONE_MAX-PREF_ZONE_MIN || c>2) return jobError(p,EINVAL);
        NtpConfigure(host,(int)b+PREF_ZONE_MIN);
        if (c) NtpAutomatic(c==1);
        return 0;
    }
    case SYS_CLOCK_REFERENCE: return ClockReference();
    case SYS_CLOCK_SET: {
        if (s->uid) return jobError(p,EPERM);
        if (!VALID(b,sizeof(struct timespec),0)) break;
        struct timespec t=*(struct timespec *)b;
        if (a!=CLOCK_REALTIME || t.tv_nsec<0 || t.tv_nsec>=1000000000 ||
            (uint64_t)t.tv_sec>(UINT64_MAX-t.tv_nsec)/1000000000) return jobError(p,EINVAL);
        ClockSetRealtime((uint64_t)t.tv_sec*1000000000+t.tv_nsec);
        return 0;
    }
    case SYS_READLINE:
        if (c<2 || c>4096 || !VALID(b,c,1)) break;
        return heldIO(p,op,a,b,c);
#ifndef EDOS_NO_TLS
    case SYS_TLS_EXCHANGE: {
        if (!VALID(a,sizeof(OsTlsRequest),0)) break;
        OsTlsRequest r=*(const OsTlsRequest *)a;
        if (!r.port || !r.length || !r.capacity || !memchr(r.host,0,sizeof r.host))
            return jobError(p,EINVAL);
        if (r.length>OS_TLS_MAX_REQUEST || r.capacity>OS_TLS_MAX_RESPONSE)
            return jobError(p,EMSGSIZE);
        if (!VALID(r.request,r.length,0) || !VALID(r.response,r.capacity,1)) break;
        if (InstallerActive || TlsBusy()) return jobError(p,EBUSY);
        // User addresses belong to the caller's CR3. Only supervisor buffers
        // may be used by the nested Ring 3 service's file callbacks.
        unsigned char *reply=HeapTryAlloc(r.capacity);
        if (!reply) return jobError(p,ENOMEM);
        int n=TlsClient(r.host,r.port,(void *)r.request,r.length,reply,r.capacity);
        if (n>0) {
            if (!VALID(r.response,n,1)) n=-EFAULT;
            else memcpy((void *)r.response,reply,n);
        }
        free(reply);
        return n<0 ? jobError(p,-n) : n;
    }
#endif
    case SYS_ADD_FEATURES:
#ifdef EDOS_DIRECT_BOOT
        return jobError(p,ENOSYS);
#else
        if (UserUid() || !p->setupClient || !UserForeground() || InstallerActive || TlsBusy() || FsSystemDisk() < 0 || !FsIsEfs(2)) {
            p->error = EPERM;
            return -1;
        }
        RunSetup();
        return 0;
#endif
    case SYS_SHELL_COMMAND: {
        if (UserUid() || !p->shell) { p->error=EPERM; return -1; }
        if (!stringOk(p,a,BOOT_LINE_SIZE)) break;
        char line[BOOT_LINE_SIZE];
        strcpy(line,(const char *)a);
        return ShellCommand(line);
    }
#ifdef EDOS_FUSE
    case SYS_XATTR: {
        if (!api->Spawn) return jobError(p,EPERM);
        if (!arg && !VALID(a,sizeof(OsXattr),0)) break;
        OsXattr x=arg?arg->xattr:*(OsXattr *)a;
        if ((!x.by_fd && !stringOk(p,x.path,256)) ||
            (x.op!=OS_XLIST && !stringOk(p,x.name,256))) break;
        int result=FuseXattr(p->files,&x,p->root);
        return result<0?jobError(p,-result):result;
    }
    case SYS_FUSE_MOUNT: case SYS_FUSE_UNMOUNT:
        if (!stringOk(p,a,256)) break;
        if (!api->Spawn) return jobError(p,EPERM);
        return FuseControl(p->files,(void *)a,op==SYS_FUSE_UNMOUNT,b,c);
#endif
    case SYS_LIST_NAMES:
        if (c && c<=1024 && stringOk(p,a,256) && VALID(b,c*256,1))
            return listNames((const char *)a,(char *)b,c);
        break;
    case SYS_KLOG_SINCE:
        if (UserUid()) return jobError(p,EPERM);
        if (c>8192 || !VALID(a,sizeof(uint64_t),1) || !VALID(b,c,1)) break;
        return KlogSince((uint64_t *)a,(char *)b,c);
    case SYS_KLOG_CLEAR:
        if (p->slot->uid) return jobError(p,EPERM);
        KlogClear();
        return 0;
    case SYS_VOLUME: {
        if (a!=OS_TMPFS_DEV && (a<2 || a>=26 || !FsPresent(a))) return jobError(p,ENODEV);
        if (!VALID(b,sizeof(OsVolumeSpace),1)) break;
        UINT32 sectors,total,available;
        if (!FsVolumeSpace(a,&sectors,&total,&available)) return jobError(p,EIO);
        uint64_t bytes=(uint64_t)sectors*512;
        *(OsVolumeSpace *)b=(OsVolumeSpace){bytes*total,bytes*available};
        return 0;
    }
    case SYS_GETCWD:
        if (c==256 && VALID(b,c,1)) return getcwd((char *)b,c) ? 0 : -1;
        break;
    case SYS_CHDIR:
        if (stringOk(p,a,256)) {
#ifdef EDOS_FUSE
            if (api->Spawn && FusePath((void *)a)) return chdir((const char *)a);
#endif
            if (!DevLookup((char *)a) && !ProcPath((char *)a,NULL) &&
                (err=FsAccess((char *)a,1,0))) return jobError(p,err);
            return chdir((const char *)a);
        }
        break;
    case SYS_EXIT:
        UserLeave((int)a);
    case SYS_PRINT:
        if (!stringOk(p, a, 65536))
            break;
        return heldIO(p,SYS_WRITE,1,a,strlen((char *)a)) < 0 ? -1 : 0;
    case SYS_CHAR: {
        unsigned char ch;
        return heldIO(p,SYS_READ,0,(uintptr_t)&ch,1) == 1 ? ch : -1;
    }
    case SYS_ALLOC: {
        // Legacy one-argument callers create the arena as before. Passing its base asks for
        // a larger total capacity. Never move or discard live allocations.
        size_t old=p->mm->heapSize;
        if (!a || a>USER_HEAP_END-HEAP || (old && b!=HEAP)) return 0;
        for (size_t i=old;i<a;i+=4096) {
            if (!VmmPrivate(p->root,HEAP+i,NULL,RW)) {
                while (i>old) {
                    i-=4096;
                    VmmUnmapPage(p->root,HEAP+i);
                }
                return 0;
            }
        }
        if (a>old) p->mm->heapSize=PAGE_ROUND(a);
        return HEAP;
    }
    case SYS_FREE:
        if (memoryBusy(p,HEAP,p->mm->heapSize)) return jobError(p,EBUSY);
        if (a != HEAP || !p->mm->heapSize)
            break;
        releaseHeap(p);
        return 0;
    case SYS_SPAWN:
        return spawn(p, a, b);
    case SYS_ERROR:
        return p->error;
    case SYS_MOUSE: {
        if (!UserForeground() || TtyCurrent()!=TtyVisible()) return 0;
        if (!VALID(a,sizeof(OsMouse),1)) break;
        OsMouse m;
        m.buttons=MousePoll(&m.dx,&m.dy);
        *(OsMouse *)a=m;
        return 1;
    }
    case SYS_FB_DAMAGE: {
        unsigned tty=TtyCurrent();
        if (!p->api.Screen.pixels) return jobError(p,ENODEV);
        if (!a) {
            if (!b) {
                if (presenter[tty]==p) presenter[tty]=NULL;
                return 0;
            }
            if (!UserForeground() || (UserPresents(tty) && presenter[tty]!=p))
                return jobError(p,EBUSY);
            presenter[tty]=p;
            KbdBeginDesktop();
            if (tty==TtyVisible()) MouseDiscardPending();
            return 0;
        }
        if (presenter[tty]!=p || !UserForeground()) return jobError(p,EPERM);
        if (!VALID(a,sizeof(OsDamage),0)) break;
        OsDamage d=*(OsDamage *)a;
        return ConsoleDamage(d.x,d.y,d.width,d.height) ? 0 : jobError(p,EINVAL);
    }
    case SYS_KEY:
        if (VALID(a, sizeof(KbdEvent), 1)) {
            p->raw = 1;
            return api->PollKey((void *)a);
        }
        break;
    case SYS_GETPID: return s->tgid;
    case SYS_GETPPID: return p->slot->parent;
    case SYS_FORK: return cloneProcess(p,&(OsClone){0});
    case SYS_WAITPID:
        if (!b || VALID(b, sizeof(int), 1))
            return waitChild(p, (int)a, (int *)b, (int)c);
        break;
    case SYS_EXECVE: return sys_execve(p,a,b,c);
    case SYS_ENVIRON:
        return PARAMS + offsetof(Params, env);
    case SYS_OPEN:
        if (arg && arg->resolved) a=(uintptr_t)arg->resolved;
        else if (!stringOk(p, a, 512)) break;
#ifdef EDOS_FUSE
        if (api->Spawn && FusePath((void *)a)) return FdCall(api,p->files,op,a,b,c);
#endif
        if (api->Spawn && (b&0x100000)) { // musl O_NOFOLLOW
            char full[256],target[16];
            if (!strcmp((char *)a,"/proc/self/exe") ||
                (FsResolvePath((char *)a,full) && FsRootLink(full,target))) return jobError(p,ELOOP);
        }
        if (api->Spawn && !DevLookup((char *)a) && !ProcPath((char *)a,NULL)) {
            unsigned need=(b&O_ACCMODE)==O_WRONLY ? 0 : 4;
            if ((b&O_ACCMODE)!=O_RDONLY || (b&O_TRUNC)) need|=2;
            err=FsAccess((char *)a,need,(b&O_CREAT) ? ACCESS_CREATE : 0);
            if (err) return jobError(p,err);
        }
        return FdCall(api, p->files, op, a, b, c);
    case SYS_PIPE:
        if (!VALID(a, sizeof(int)*2, 1)) break;
        return FdCall(api, p->files, op, a, b, c);
    case SYS_READ:
    case SYS_WRITE:
        if (c > INT32_MAX || (c && !VALID(b, c, op == SYS_READ))) break;
        p->pin=b; p->pinSize=c;
        return heldIO(p,op,a,b,c);
    case SYS_DRIVER: {
        if (UserUid() || p->slot->uid) return jobError(p,EPERM);
        if (!stringOk(p,b,256)) break;
        char path[256];
        memcpy(path,(void *)b,strlen((char *)b)+1);
        err=DriverManage(a,path);
        return err ? jobError(p,err) : 0;
    }
    case SYS_IOCTL: {
        unsigned size=b>=0x5401 && b<=0x5404?36:b==0x5413 || b==0x5414?8:
            b==0x540f || b==0x5410 || b==0x541b || b==0x80045430 || b==0x80045439 || b==0x40045431?4:0;
        if (size || b==0x540e) {
            int writing=b==0x5401 || b==0x540f || b==0x5413 || b==0x541b || b==0x80045430 || b==0x80045439;
            if (size && !VALID(c,size,writing)) break;
            int rc=FdPty(p->files,a,b,(void *)c,s->pgid);
            if (rc!=-ENOTTY) return rc<0?jobError(p,-rc):0;
            if (b>=0x5401 && b<=0x5404 && FdIsConsole(p->files,a)) {
                if (!p->hasMode) p->consoleMode=(TerminalMode)DEFAULT_TERMIOS;
                if (b==0x5401) memcpy((void *)c,&p->consoleMode,sizeof(TerminalMode));
                else {
                    memcpy(&p->consoleMode,(void *)c,sizeof(TerminalMode));
                    p->hasMode=1;
                    p->raw=!(p->consoleMode.local&1);
                }
                return 0;
            }
        }
        int node=FdDevice(p->files,a,NULL);
        if (node>=DEV_DRIVER) {
            long rc=DriverIoctl(p->root,node,b,c);
            return rc<0 ? jobError(p,rc>=-4095 ? -rc : EIO) : rc;
        }
        err=DevIoctl(p->root,&api->Screen,node,b,c);
        return err ? jobError(p,err) : 0;
    }
    case SYS_FSTAT:
        if (arg) b=(uintptr_t)&arg->st;
        else if (!VALID(b, sizeof(struct stat), 1)) break;
        return heldIO(p,op,a,b,c);
    case SYS_RECORD_LOCK: {
        if (a>=OS_FD_LIMIT) return jobError(p,EBADF);
        if (b>OS_WAIT_LOCK) return jobError(p,EINVAL);
        if (!VALID(c,sizeof(OsRecordLock),b==OS_QUERY_LOCK)) break;
        OsRecordLock lock;
        memcpy(&lock,(void *)c,sizeof lock);
        err=FdRecordLock(p->files,a,b,&lock,s->tgid);
        if (err) return jobError(p,err);
        if (b==OS_QUERY_LOCK) memcpy((void *)c,&lock,sizeof lock);
        return 0;
    }
    case SYS_INET: {
        if (a>=OS_FD_LIMIT || !VALID(b,sizeof(OsInet),1)) break;
        OsInet req;
        memcpy(&req,(void *)b,sizeof req);
        if (req.operation==OS_DNS) {
            if (!stringOk(p,req.buffer,256)) break;
            char host[256];
            strcpy(host,(const char *)req.buffer);
            uint32_t ip=0x7f000001;
            if (strcasecmp(host,"localhost")) {
                int rc=IpResolve(host,&ip);
                if (rc) return jobError(p,-rc);
            }
            if (!VALID(b,sizeof(OsInet),1)) break;
            req.address=ip;
            memcpy((void *)b,&req,sizeof req);
            return 0;
        }
        if (req.operation>=OS_SEND && req.operation<=OS_PEEK) {
            if (req.length>65535) return jobError(p,EMSGSIZE);
            if (req.length && !VALID(req.buffer,req.length,req.operation>=OS_RECV)) break;
        }
        int rc=FdInet(p->files,a,&req);
        if (rc<0) return jobError(p,-rc);
        memcpy((void *)b,&req,sizeof req);
        return rc;
    }
    case SYS_SEEK:
    case SYS_SYNC:
    case SYS_FTRUNCATE:
        return heldIO(p,op,a,b,c);
    case SYS_CLOSE:
    case SYS_DUP:
    case SYS_DUP2:
    case SYS_FLOCK: case SYS_FCHMOD: case SYS_FMTIME:
    case SYS_FCNTL:
        return FdCall(api, p->files, op, a, b, c);
    case SYS_DLOPEN: {
        if (a && !stringOk(p,a,256)) break;
        char path[256];
        if (a) memcpy(path,(const void *)a,strlen((const char *)a)+1);
        intptr_t result=LinkOpen(p->mm,a ? path : NULL,b);
        return result<0 ? jobError(p,-result) : result;
    }
    case SYS_DLSYM: {
        if (!stringOk(p,b,128)) break;
        intptr_t result=LinkSymbol(p->mm,a,(const char *)b);
        return result<0 ? jobError(p,-result) : result;
    }
    case SYS_DLCLOSE: {
        int err=LinkClose(p->mm,a);
        return err ? jobError(p,err) : 0;
    }
    case SYS_READLINK: {
        if (!stringOk(p,a,512)) break;
        if (!c) return jobError(p,EINVAL);
        if (!strncmp((char *)a,"/proc/",6)) {
            char *end=(char *)a+6;
            long pid;
            if (!strncmp(end,"self/",5)) { pid=UserPid(); end+=4; }
            else pid=strtol(end,&end,10);
            if (!strcmp(end,"/cwd")) {
                ProcessSlot *target=pid>0 && pid<=INT32_MAX ? findPid(pid) : NULL;
                if (!target || !target->program) return jobError(p,ENOENT);
                if (!canInspect(target)) return jobError(p,EACCES);
                const char *cwd=FsThreadCwd(target->program->threadIndex);
                size_t n=strlen(cwd);
                if (n>c) n=c;
                if (!VALID(b,n,1)) break;
                memcpy((void *)b,cwd,n);
                return n;
            }
        }
        if (!strcmp((char *)a,"/proc/self/exe")) {
            char path[264];
            if (!p->executable[0]) return jobError(p,ENOENT);
            if (p->executable[0]=='C') strcpy(path,p->executable+2);
            else snprintf(path,sizeof path,"/mnt/%c%s",p->executable[0],p->executable+2);
            size_t len=strlen(path);
            if (len>c) len=c;
            if (!VALID(b,len,1)) break;
            memcpy((void *)b,path,len);
            return len;
        }
        char full[256], target[16];
        if ((err=FsAccess((char *)a,0,0))) return jobError(p,err);
        if (!FsResolvePath((char *)a,full)) return jobError(p,ENOENT);
        size_t n=FsRootLink(full,target);
        if (!n) return jobError(p,EINVAL);
        if (n>c) n=c;
        if (!VALID(b,n,1)) break;
        memcpy((void *)b,target,n);
        return n;
    }
    case SYS_STAT:
        if (arg && arg->resolved) a=(uintptr_t)arg->resolved;
        if (((arg && arg->resolved) || stringOk(p, a, 512)) && (arg || VALID(b, sizeof(struct stat), 1))) {
            if (arg) b=(uintptr_t)&arg->st;
#ifdef EDOS_FUSE
            if (api->Spawn && FusePath((void *)a)) return FuseStat((void *)a,(void *)b);
#endif
            if (api->Spawn && !strcmp((char *)a,"/proc/self/exe")) {
                if (!p->executable[0]) return jobError(p,ENOENT);
                if (c==1) {
                    struct stat *st=(void *)b;
                    memset(st,0,sizeof *st);
                    st->st_mode=S_IFLNK|0777;
                    st->st_nlink=1;
                    st->st_size=strlen(p->executable+2)+(p->executable[0]=='C'?0:6);
                    return 0;
                }
                if ((err=FsAccess(p->executable,0,0))) return jobError(p,err);
                return f->Stat(p->executable,(void *)b);
            }
            if (api->Spawn && !DevLookup((char *)a) && !ProcPath((char *)a,NULL) &&
                (err=FsAccess((char *)a,0,0))) return jobError(p,err);
            if (c == 1) {
                char full[256], target[16];
                int n;
                if (FsResolvePath((char *)a,full) && (n=FsRootLink(full,target))) {
                    struct stat *st = (void *)b;
                    memset(st,0,sizeof *st);
                    st->st_mode = S_IFLNK | 0777;
                    st->st_size = n;
                    st->st_nlink = 1;
                    return 0;
                }
            }
            return f->Stat((char *)a, (void *)b);
        }
        break;
    case SYS_KILL_NAMED: {
        // A named request may span terminals for the same user or root.
        // Recheck the loaded image name and protect terminal leaders.
        if (!stringOk(p,c,64)) break;
        ProcessSlot *q=findPid((int)a);
        if (!q || !q->program || q->program->truncatedName ||
            strcasecmp(q->program->command.name,(char *)c))
            return jobError(p,ESRCH);
        if ((UserUid() && UserUid()!=q->uid) || q->pid==1 || q->leader || q==p->slot) return jobError(p,EPERM);
        if (b>=NSIG) return jobError(p,EINVAL);
        queueSignal(q,(int)b);
        if (q->stopped && (b==SIGTERM || b==SIGHUP)) queueSignal(q,SIGCONT);
        return 0;
    }
    case SYS_GETPGID: case SYS_SETPGID:
        return groupCall(p,op,(int)a,(int)b);
    case SYS_TCGETPGRP: case SYS_TCSETPGRP: {
        int group=b;
        int rc=FdPty(p->files,a,op==SYS_TCGETPGRP?0x540f:0x5410,&group,s->pgid);
        if (rc!=-ENOTTY) return rc<0?jobError(p,-rc):op==SYS_TCGETPGRP?group:0;
        return groupCall(p,op,(int)a,(int)b);
    }
    case SYS_KILL:
        return groupCall(p,op,(int)a,(int)b);
    case SYS_TTY_RAW:
        p->raw = !!a;
        return 0;
    case SYS_SIGNAL_ENTRY:
        if (!VALID(a,1,0)) break;
        p->signalEntry = a;
        p->sigreturn=b==1;
        return 0;
    case SYS_SIGNAL_TAKE: {
        int sig = p->pending;
        p->pending = 0;
        return sig;
    }
    case SYS_SIGNAL_EXIT:
        if (!a || a>=NSIG) break;
        if (a==SIGCHLD || a==SIGCONT) return 0;
        if (a==SIGTSTP || a==SIGTTIN || a==SIGTTOU || a==SIGSTOP) {
            stopSlot(p->slot,(int)a);
            resumePoint(p);
            return UserInterrupted()!=0;
        }
        p->fault = (int)a;
        UserLeave(128 + (int)a);
    case SYS_RESOLVE:
        if (!stringOk(p,a,256) || !VALID(b,256,1)) break;
        if (FsResolvePath((char *)a,(char *)b)) return 0;
        p->error = ENAMETOOLONG;
        return -1;
    case SYS_LINK: {
        if (!stringOk(p,a,256) || !stringOk(p,b,256)) break;
        char src[256],dst[256];
        if (!*(char *)a || !*(char *)b || !FsResolvePath((char *)a,src) ||
            !FsResolvePath((char *)b,dst)) return jobError(p,ENOENT);
        if (!api->Spawn || DevLookup(src) || DevLookup(dst) ||
            ProcPath(src,NULL) || ProcPath(dst,NULL)) return jobError(p,EROFS);
        err=FsAccess(src,0,0);
        if (!err) err=FsAccess(dst,0,ACCESS_PARENT);
        if (!err) err=FsHardLink(src,dst);
        return err ? jobError(p,err) : 0;
    }
    case SYS_UNLINK:
    case SYS_RMDIR:
    case SYS_RENAME:
    case SYS_TOUCH: {
        if (arg && arg->resolved) a=(uintptr_t)arg->resolved;
        else if (!stringOk(p,a,256) || (op == SYS_RENAME && !stringOk(p,b,256))) break;
#ifdef EDOS_FUSE
        if (api->Spawn && FusePath((void *)a)) {
            if (op==SYS_UNLINK || op==SYS_RMDIR) return FuseChange((void *)a,op,0);
            return jobError(p,ENOTSUP);
        }
#endif
        if (DevLookup((char *)a) || ProcPath((char *)a,NULL) ||
            (op==SYS_RENAME && (DevLookup((char *)b) || ProcPath((char *)b,NULL))))
            return jobError(p,EROFS);
        char path[256], dest[256];
        FsDirEntry entry;
        if (!*(char *)a || !FsResolvePath((char *)a,path) ||
            !FsFindPath((CHAR8 *)path,&entry)) { p->error=ENOENT; return -1; }
        err=op==SYS_TOUCH ? FsAccess(path,2,0) : FsAccess(path,0,ACCESS_PARENT);
        if (!err && op==SYS_RENAME) err=FsAccess((char *)b,0,ACCESS_PARENT);
        if (err) return jobError(p,err);
        if (FsIsCdPath(path)) { p->error=EROFS; return -1; }
        if (op == SYS_TOUCH) {
            if (FsTouch(&entry)) return 0;
            p->error=ENOTSUP;
            return -1;
        }
        if (!path[3]) { p->error=EBUSY; return -1; }
        if (op == SYS_RENAME) {
            if (!*(char *)b || !FsResolvePath((char *)b,dest) || !dest[3]) {
                p->error=EINVAL;
                return -1;
            }
            FsDirEntry target;
            if (FsFindPath((CHAR8 *)dest,&target) && target.IsDirectory) {
                p->error=EISDIR;
                return -1;
            }
            return rename(path,dest);
        }
        if (op == SYS_UNLINK) {
            if (entry.IsDirectory) { p->error=EISDIR; return -1; }
            return unlink(path);
        }
        if (!entry.IsDirectory) { p->error=ENOTDIR; return -1; }
        FsDirEntry children[3];
        unsigned count = FsListDir(&entry,children,3);
        for (unsigned i=0; i<count; i++) {
            const char *name = (const char *)children[i].Name;
            if (strcmp(name,".") && strcmp(name,"..")) { p->error=ENOTEMPTY; return -1; }
        }
        return rmdir(path);
    }
    case SYS_MKDIR:
        if (stringOk(p, a, 512)) {
#ifdef EDOS_FUSE
            if (api->Spawn && FusePath((void *)a)) return FuseChange((void *)a,op,b);
#endif
            if (api->Spawn && (err=FsAccess((char *)a,0,ACCESS_PARENT))) return jobError(p,err);
            return f->Mkdir((char *)a,b);
        }
        break;
    case SYS_TIME:
    case SYS_RES:
        if (arg) b=(uintptr_t)&arg->time;
        // musl clock IDs 2 and 3 are process and thread CPU time. Named
        // thread clocks are the complemented TID and scoped to this group.
        if(a==2 || a==3 || (int)a < -1) {
            if(!arg && (op==SYS_TIME || b) && !VALID(b,sizeof(struct timespec),1)) break;
            uint64_t ticks=s->ticks;
            if(a==2) {
                ticks=0;
                for(int i=0;i<PROC_SLOTS;i++)
                    if(processes[i].tgid==s->tgid)
                        ticks+=processes[i].ticks+processes[i].departedTicks;
            } else if(a!=3) {
                ProcessSlot *q=findPid(~(int)a);
                if(!q || !q->program || q->tgid!=s->tgid) return jobError(p,ESRCH);
                ticks=q->ticks;
            }
            if(op==SYS_RES) ticks=1;
            if(b) *(struct timespec *)b=(struct timespec){ticks/250,(ticks%250)*4000000};
            return 0;
        }
        if (arg || VALID(b, sizeof(struct timespec), 1))
            return (op == SYS_TIME ? clock->GetTime : clock->GetRes)(a, (void *)b);
        break;
    case SYS_SLEEP:
        if (arg) return clock->Sleep(&arg->sleep.request,&arg->sleep.remaining);
        if (VALID(a, sizeof(struct timespec), 0) && (!b || VALID(b, sizeof(struct timespec), 1)))
            return clock->Sleep((void *)a, (void *)b);
        break;
    default:
        p->error = ENOSYS;
        return -1;
    }
    p->error = EFAULT;
    return -1;
#undef VALID
}

static intptr_t checked_call(UserProcess *p,uintptr_t op,uintptr_t a,uintptr_t b,uintptr_t c,TranslatedArg *arg) {
    if (op == SYS_ERROR)
        return p->error;
    p->error = 0;
    p->waiting = op==SYS_POLL || op==SYS_SELECT || op==SYS_FUTEX || op==SYS_SLEEP || op==SYS_WAITPID || op==SYS_READLINE ||
                 op==SYS_READ || op==SYS_WRITE || op==SYS_SPAWN || op==SYS_TLS_EXCHANGE;
    // Kernel services (including Setup) have their own lifetime and may
    // run synchronously under a shell. Only account native resource calls.
    p->allocating = op==SYS_FTRUNCATE || op==SYS_MMAP || op==SYS_CLONE || op==SYS_MSYNC || op==SYS_MUNMAP ||
                    op==SYS_DLOPEN || op==SYS_ALLOC || op==SYS_FORK || op==SYS_EXECVE ||
                    op==SYS_SPAWN || op==SYS_OPEN || op==SYS_WRITE ||
                    op==SYS_PRINT || op==SYS_PIPE || op==SYS_LIST_NAMES ||
                    op==SYS_RENAME || op==SYS_MKDIR || op==SYS_CLOSE ||
                    op==SYS_DUP2 || op==SYS_SYNC || op==SYS_ACCOUNT;
    p->inside=op+1;
    intptr_t result = dispatch(p, op, a, b, c,arg);
    p->inside=0;
    p->allocating = 0;
    p->waiting = 0;
    size_t failed=p->failedAllocation;
    p->failedAllocation=0;
    if (failed && (result<0 || (op==SYS_ALLOC && !result))) {
        p->error=ENOMEM;
        if (op!=SYS_MMAP && op!=SYS_CLONE) outOfMemory(p,op,failed);
        resumePoint(p);
    }
    if (result < 0 && !p->error)
        p->error = p->api.LastError();
    return result;
}

static intptr_t native_call(UserProcess *p,uintptr_t op,uintptr_t a,uintptr_t b,uintptr_t c) {
    return checked_call(p,op,a,b,c,NULL);
}

#include <asm/linux_syscalls.inc>

intptr_t syscall_dispatch(uintptr_t op,ArchSyscallFrame *frame) {
    SmpStop();
    ArchIrqEnable();
    UserProcess *p=activeUser;
    resumePoint(p);
    if (p->personality==PERS_LINUX_ELF) {
        intptr_t rc=linux_syscall(p,op,frame);
        return linuxReturn(p,frame,rc);
    }
    return native_call(p,op,frame->r10,frame->rdx,frame->r8);
}

int UserRaw(void) { return activeUser && activeUser->raw; }
int UserIsShell(void) { return activeUser && activeUser->shell; }

// A blocked descriptor reports EINTR to the runtime. A compute-bound
// application instead resumes through its Ring 3 trampoline after IRET.
int UserInterrupted(void) {
    UserProcess *p = activeUser;
    if (!p) return 0;
    resumePoint(p);
    if (p->pending) return p->pending;
    if (!p->raw && UserForeground()) {
        int sig=KbdTakeSignal();
        if (sig) sendSignal(p,-p->slot->pgid,sig);
    }
    uint32_t deliver=p->slot->signals&~p->mask;
    if (deliver) {
        int sig=__builtin_ctz(deliver);
        p->slot->signals &= ~(1u<<sig);
        unsigned n=linuxNumber(sig);
        uintptr_t handler=p->actions?p->actions->action[n].handler:p->signalEntry;
        if (p->actions && handler==1) return 0;
        if (!handler) {
            if (sig==SIGCONT || sig==SIGCHLD) return 0;
            if (sig==SIGTSTP || sig==SIGTTIN || sig==SIGTTOU) {
                stopSlot(p->slot,sig);
                resumePoint(p);
                return 0;
            }
            p->fault=sig;
            UserLeave(128+sig);
        }
        p->pending=sig;
    } else if (p->actions) {
        unsigned n;
        while ((n=rtTake(p,~p->linuxMask,p->rtInfo))) {
            if (p->actions->action[n].handler==1) continue;
            p->pending=n;
            break;
        }
    }
    return p->pending;
}

void UserTimer(uint64_t *frame,const void *fx) {
    UserProcess *p = activeUser;
    if (!p) return;
    if (p->actions) {
        if (UserInterrupted()) linuxDeliver(p,frame,fx);
        return;
    }
    if (p->pending) { resumePoint(p); return; }
    if (!UserInterrupted()) return;
    if (p->sigreturn) {
        if (!ArchSignalStackValid(p->root,frame)) UserLeave(128+SIGSEGV);
        if (p->signalDepth==4) UserLeave(128+SIGSEGV);
        SignalFrame *save=p->signals+p->signalDepth++;
        ArchSaveSignal(save,frame,fx,p->signalEntry);
        save->mask=p->mask;
        save->error=p->error;
        p->mask|=1u<<p->pending;
        return;
    }
    ArchDeliverSignal(p->root,frame,p->signalEntry);
}

static int resolveCow(unsigned vector,uint64_t error,uint64_t address) {
    if (!activeUser || !ArchUserWriteFault(vector,error)) return 0;
    activeUser->allocating=1;
    int rc=VmmCow(activeUser->root,address);
    activeUser->allocating=0;
    if (rc<0) {
        outOfMemory(activeUser,SYS_COW_FAULT,4096);
        activeUser->fault=SIGKILL;
        UserLeave(128+SIGKILL);
    }
    return rc==1;
}

void UserException(uint64_t *frame,const void *fx,uint64_t address) {
    unsigned vector=frame[-1];
    UserProcess *p=activeUser;
    int sig=vector==3?SIGTRAP:ArchFaultSignal(vector);
    if (p && p->actions && !(p->mask&(1u<<sig)) &&
        p->actions->action[linuxNumber(sig)].handler>1) {
        if (resolveCow(vector,frame[0],address)) return;
        p->pending=sig;
        linuxDeliver(p,frame,fx);
        uint64_t fault=vector==14?address:p->signals[p->signalDepth-1].frame[17];
        int *info=(void *)frame[-6];
        info[2]=vector==14 && (frame[0]&1)?2:1;
        memcpy(info+4,&fault,8);
        return;
    }
    UserFault(vector,frame[0],frame[1],address);
}

void UserFault(unsigned vector, uint64_t error, uint64_t rip, uint64_t address) {
    if (resolveCow(vector,error,address)) return;
    if (!activeUser)
        return;
    // This target's Newlib formats %p as a 32-bit long.
    FsSerialPrintf("Ring 3 exception %u error=%x rip=%08x%08x cr2=%08x%08x\n", vector, (unsigned)error,
                   (unsigned)(rip >> 32), (unsigned)rip, (unsigned)(address >> 32), (unsigned)address);
    activeUser->fault = ArchFaultSignal(vector);
    ProcessSlot *slot=activeUser->slot;
    if(slot->tgid!=slot->pid) {
        ProcessSlot *leader=findPid(slot->tgid);
        if(leader && !leader->groupExit) leader->groupExit=-activeUser->fault;
        terminatePeers(slot);
    }
    UserLeave(128 + vector);
}

// Compatibility thunks for PE applications that use the v4 function table.
// The table contains only user addresses. Never copy supervisor callbacks.
static int setup(UserProcess *p, Params *params, unsigned char *code, char *const argv[], char *const env[]) {
    ArchBuildGates(code,SYS_SLEEP);
#define GATE(n) ((void *)(GATES + ARCH_GATE_SIZE * SYS_##n))
    params->files = (OsFileApi){GATE(OPEN),  GATE(READ), GATE(WRITE), GATE(SEEK), GATE(CLOSE),
                                GATE(FSTAT), GATE(STAT), GATE(SYNC),  GATE(MKDIR)};
    params->clock = (OsClockApi){GATE(TIME), GATE(RES), GATE(SLEEP)};
    OsFramebuffer screen = p->api.Screen;
    if (screen.pixels) {
        size_t length = (size_t)screen.stride * screen.height * 4;
        if (((uintptr_t)screen.pixels & 4095) || ((length & 4095) && !ConsoleOwnsBuffer(screen.pixels)))
            screen = (OsFramebuffer){0};
        else {
            if (!map(p, VIDEO, (uintptr_t)screen.pixels, length, RW))
                return -1;
            screen.pixels = (void *)VIDEO;
        }
    }
    params->api = (OsApi){OS_API_MAGIC,
                          GATE(PRINT),
                          GATE(CHAR),
                          GATE(ALLOC),
                          GATE(FREE),
                          GATE(SPAWN),
                          (void *)(PARAMS + offsetof(Params, files)),
                          screen,
                          (void *)(PARAMS + offsetof(Params, clock)),
                          GATE(ERROR),
                          GATE(KEY)};
#undef GATE
    size_t used = sizeof(*params);
    int argc = 0;
    for (int pass = 0; pass < 2; ++pass) {
        char *const *src = pass ? env : argv;
        char **dst = pass ? params->env : params->argv;
        int i = 0;
        while (src && src[i]) {
            size_t len = strlen(src[i]) + 1;
            if (i >= 512 || len > ARG_SPACE - used) return -4;
            memcpy((char *)params + used, src[i], len);
            dst[i++] = (void *)(PARAMS + used);
            used += len;
        }
        if (!pass) argc = i;
    }
    return argc;
}

static ProcessSlot *newSlot(int parent) {
    for (unsigned i = 0; i < sizeof processes / sizeof *processes; ++i) {
        if (processes[i].pid) continue;
        for (;;) {
            lastPid = lastPid == INT32_MAX ? 2 : lastPid + 1;
            unsigned j = 0;
            while (j < sizeof processes / sizeof *processes && processes[j].pid != lastPid) ++j;
            if (j == sizeof processes / sizeof *processes) break;
        }
        ProcessSlot *owner=findPid(parent);
        processes[i] = (ProcessSlot){.pid=lastPid,.tgid=lastPid,.parent=parent,.tty=TtyCurrent(),
            .affinity=owner?owner->affinity:SmpMask(),
            .pgid=owner ? owner->pgid : lastPid};
        if (owner) {
            strcpy(processes[i].owner,owner->owner);
            processes[i].priority=owner->priority;
            processes[i].session=owner->session;
            processes[i].uid=owner->uid;
            processes[i].gid=owner->gid;
            processes[i].euid=owner->euid;
            processes[i].egid=owner->egid;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC,&now);
        processes[i].start=(uint64_t)now.tv_sec*PROC_HZ + now.tv_nsec/(1000000000/PROC_HZ);
        return &processes[i];
    }
    return NULL;
}

static void discard(UserProcess *p) {
    if (!p) return;
    rtFree(p->rtPrivate); rtFree(p->rtShared);
    if (p->actions && !--p->actions->refs) free(p->actions);
    MapRelease(p->mm);
    VmmFree(p->block);
    VmmFree(p->image);
    free(p->permissions);
    // Closing a dirty file may need temporary filesystem buffers.
    FdRelease(&p->held);
    if (p->group && !--p->group->refs) {
        FdCloseAll(p->files,0);
        free(p->group);
    }
    free(p);
}

static int nativeStack(UserProcess *p,char *const argv[],char *const env[]) {
    Params *params=VmmAllocate(ARG_SPACE+4096);
    if (!params) return -3;
    unsigned char *code=(unsigned char *)params+ARG_SPACE;
    p->argc=setup(p,params,code,argv,env);
    int ok=VmmPrivate(p->root,GATES,code,VM_USER);
    for (size_t i=0;ok && i<ARG_SPACE;i+=4096)
        ok=VmmPrivate(p->root,PARAMS+i,(char *)params+i,RW);
    // Reuse the gate scratch page for the initial stack return address.
    memset(code,0,4096);
    *(uint64_t *)(code+4096-ARCH_ENTRY_SPACE)=GATES;
    if (ok) ok=VmmPrivate(p->root,TOP-4096,code,RW);
    VmmFree(params);
    if (p->argc<0) return p->argc==-4 ? -4 : -3;
    if (!ok) return -3;
    for (size_t i=8192;i<=p->stack;i+=4096)
        if (!VmmPrivate(p->root,TOP-i,NULL,RW)) return -3;
    p->initialRsp=TOP-ARCH_ENTRY_SPACE;
    return 0;
}

// SysV AMD64 process entry has no return address or MS ABI shadow space.
static int linuxStack(UserProcess *p,char *const argv[],char *const env[],const ElfStart *elf) {
    uint8_t *buf=VmmAllocate(ARG_SPACE);
    if (!buf) return -3;
    int rc=-4;
    size_t off=ARG_SPACE-16,n=1;
    uintptr_t words[2*513+48],base=TOP-ARG_SPACE;
    if (DevRandom(buf+off,16)!=16) { rc=-1; errno=EIO; goto done; }
    for (int v=0;v<2;v++) {
        char *const *vec=v?env:argv;
        for (unsigned i=0;vec && vec[i];i++) {
            size_t len=strlen(vec[i])+1;
            if (i>=512 || len>off) goto done;
            off-=len;
            memcpy(buf+off,vec[i],len);
            words[n++]=base+off;
        }
        if (!v) words[0]=p->argc=n-1;
        words[n++]=0;
    }
    size_t len=strlen(p->executable)+1;
    if (len>off) goto done;
    off-=len;
    memcpy(buf+off,p->executable,len);
    ProcessSlot *s=activeUser?activeUser->slot:NULL;
    uintptr_t aux[]={
        3,elf->phdr,4,56,5,elf->phnum,6,4096,7,elf->interpBase,8,0,9,p->imageBase+p->entry,
        11,s?s->uid:0,12,s?s->euid:0,13,s?s->gid:0,14,s?s->egid:0,17,PROC_HZ,
        23,s && (s->uid!=s->euid || s->gid!=s->egid),25,TOP-16,31,base+off,0,0
    };
    size_t bytes=n*sizeof(*words);
    if (off<bytes+sizeof aux) goto done;
    off=(off-bytes-sizeof aux)&~(size_t)15;
    memcpy(buf+off,words,bytes);
    memcpy(buf+off+bytes,aux,sizeof aux);
    p->initialRsp=base+off;
    rc=-3;
    for (size_t i=4096;i<=p->stack;i+=4096)
        if (!VmmPrivate(p->root,TOP-i,i<=ARG_SPACE?buf+ARG_SPACE-i:NULL,RW)) goto done;
    rc=0;
done:
    VmmFree(buf);
    return rc;
}

static int prepare(UserProcess *p, char *const argv[], char *const env[],
                   const void *dynamic, size_t dynBytes,const ElfStart *elf) {
    p->mm=HeapTryAlloc(sizeof *p->mm);
    if (!p->mm) return -3;
    *p->mm=(AddressSpace){.refs=1,.imageSize=PAGE_ROUND(p->size)};
    p->group=HeapTryAlloc(sizeof *p->group);
    if (!p->group) return -3;
    *p->group=(FileGroup){.refs=1};
    p->files=p->group->table;
    p->mm->root=p->root = VmmCloneKernelMappings();
    if (!p->root) return -3;
    if (dynBytes && !LinkStartup(p->mm,p->image,p->size,dynamic,dynBytes)) return -2;
    p->block = VmmAllocate(KSTACK);
    if (!p->block) return -3;
    if (elf) {
        p->actions=HeapTryAlloc(sizeof *p->actions);
        if (!p->actions) return -3;
        *p->actions=(LinuxActions){.refs=1};
        if (activeUser && activeUser->loading && activeUser->actions) {
            linuxMask(p,activeUser->linuxMask);
            for (int i=1;i<=64;i++)
                if (activeUser->actions->action[i].handler==1) p->actions->action[i].handler=1;
        }
    }
    int rc=elf?linuxStack(p,argv,env,elf):nativeStack(p,argv,env);
    if (rc) return rc;
    for (unsigned part=0;part<2;part++) {
        if (part && (!elf || !elf->interpSize)) break;
        size_t length=part?elf->interpSize:p->size;
        uintptr_t base=part?elf->interpBase:p->imageBase;
        uint8_t *image=part?elf->interpImage:p->image;
        uint8_t *permissions=part?elf->interpPerms:p->permissions;
        for (size_t i=0;i<length;i+=4096) {
            char perm=permissions[i/4096];
            if (!perm) continue;
            uint64_t flags=perm=='X'?VM_USER:perm=='W'?RW:VM_USER|VM_NX;
            if (!VmmPrivate(p->root,base+i,image+i,flags)) return -3;
        }
    }
    p->initialRip=elf && elf->interpEntry?elf->interpEntry:p->imageBase+p->entry;
    VmmFree(p->image);
    p->image=NULL;
    free(p->permissions);
    p->permissions=NULL;
    return 0;
}

static int run(UserProcess *p) {
    ProcessSlot *slot = p->slot;
    for (;;) {
        slot->program = p;
        p->threadIndex=ThreadCurrentId();
        ThreadSpace old = ThreadBind((ThreadSpace){p->root, (uintptr_t)p->block + KSTACK, p});
        if (p->childTid && VmmUserRange(p->root,p->childTid,4,1))
            *(int *)p->childTid=slot->pid;
        int linuxElf=p->personality==PERS_LINUX_ELF;
        int rc=UserEnter(p->argc,linuxElf?0:PARAMS+offsetof(Params,argv),
                         linuxElf?0:PARAMS,p->initialRsp,p->initialRip);
        UserWakeTid(p->root,p->clearTid);
        if (slot->tgid==slot->pid) {
            if (p->replacement || p->fault) terminatePeers(slot);
            for (;;) {
                int live=0;
                for (int i=0;i<PROC_SLOTS;i++)
                    if (processes+i!=slot && processes[i].tgid==slot->pid && processes[i].program) live++;
                if (!live) break;
                ArchIrqEnable();
                ThreadYield();
            }
        }
        releaseFrame(slot);
        if (presenter[slot->tty]==p) presenter[slot->tty]=NULL;
        if (p->secret) KbdSecret(0);
        ThreadBind(old);
        if (initClient==slot->pid) initClient=initPending=0;
        slot->program = NULL;
        if (slot->tgid!=slot->pid) {
            ProcessSlot *leader=findPid(slot->tgid);
            if(leader) leader->departedTicks+=slot->ticks;
            discard(p);
            *slot=(ProcessSlot){0};
            return rc;
        }
        if (p->replacement) {
            UserProcess *next = p->replacement;
            next->slot = slot;
            FdCopy(next->files,p->files);
            FdMoveLocks(p->files,next->files);
            if (next->actions && !p->actions) {
                uint64_t mask=0;
                for (int i=1;i<32;i++)
                    if (p->mask&(1u<<nativeSignal[i])) mask|=1ull<<(i-1);
                linuxMask(next,mask);
            } else next->mask=p->mask;
            if (p->actions && next->actions) {
                next->rtPrivate=p->rtPrivate; next->rtShared=p->rtShared;
                p->rtPrivate=p->rtShared=NULL;
            }
            FdCloseAll(next->files, 1);
            discard(p);
            p = next;
            continue;
        }
        if (slot->groupExit<0) {
            p->fault=-slot->groupExit;
        } else if (slot->groupExit) {
            rc=slot->groupExit-1;
            p->fault=0;
        }
        for (int i=0;i<INIT_CHANNELS;i++) {
            struct InitChannel *ch=channels+i;
            if (ch->server==slot->pid) *ch=(struct InitChannel){0};
            else if (ch->client==slot->pid) ch->client=ch->state=0;
        }
        memcpy(slot->exitedName,p->command.name,sizeof slot->exitedName);
        slot->status = p->fault ? p->fault : (rc & 255) << 8;
        discard(p);
        // Init waits for adopted children, including already exited ones.
        if (slot->leader && !slot->tty) foregroundGroup[0]=1;
        for (unsigned i = 0; i < sizeof processes / sizeof *processes; ++i) {
            ProcessSlot *child = processes+i;
            // A new shell can reuse this terminal. Hang up the previous
            // session, including suspended pipelines and orphaned jobs.
            if (slot->leader && child != slot && child->pid && !child->exited &&
                child->tty == slot->tty && child->session==slot->pid) {
                queueSignal(child,slot->tty>=TTY_COUNT ? SIGKILL : SIGHUP);
                queueSignal(child,SIGCONT);
            }
            if (child->parent != slot->pid) continue;
            if (child->leader && child->tty>=TTY_COUNT && !child->exited)
                queueSignal(child,SIGKILL);
            if (findPid(1)) child->parent=1;
            else if (child->exited) *child=(ProcessSlot){0};
            else child->parent=0;
        }
        if (!slot->parent) *slot = (ProcessSlot){0};
        else slot->exited = 1;
        return rc;
    }
}

static void childMain(void *arg) {
    run(arg);
}

static int cloneProcess(UserProcess *p,const OsClone *r) {
    unsigned flags=r->flags;
    const unsigned supported=CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD|
        CLONE_PARENT|CLONE_SETTLS|CLONE_PARENT_SETTID|CLONE_CHILD_SETTID|
        CLONE_CHILD_CLEARTID|CLONE_SYSVSEM|CLONE_DETACHED|CLONE_VFORK;
    if ((flags&~(supported|255u)) || ((flags&255) && (flags&255)!=SIGCHLD) ||
        ((flags&CLONE_SIGHAND) && !(flags&CLONE_VM)) ||
        ((flags&CLONE_THREAD) && (!(flags&CLONE_SIGHAND) || (flags&(255|CLONE_VFORK)))) ||
        ((flags&CLONE_VM) && !r->stack && !(flags&CLONE_VFORK)))
        return jobError(p,EINVAL);
    if ((flags&CLONE_SETTLS) && r->tls>=0x800000000000ull) return jobError(p,EPERM);
    if ((r->stack && (r->stack>=USER_END || !VmmUserRange(p->root,r->stack-8,8,1))) ||
        ((flags&CLONE_PARENT_SETTID) && !VmmUserRange(p->root,r->ptid,4,1)) ||
        ((flags&(CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID)) && !VmmUserRange(p->root,r->ctid,4,1)))
        return jobError(p,EFAULT);
    UserProcess *child=HeapTryAlloc(sizeof *child);
    if (!child) goto nomem;
    *child=(UserProcess){.api=p->api,.depth=p->depth,.size=p->size,
        .personality=p->personality,.imageBase=p->imageBase,.initialRsp=p->initialRsp,
        .stack=p->stack,.entry=p->entry,.argc=-1,.command=p->command,
        .dosChild=!(flags&CLONE_VM) && (p->shell || p->dosChild),
        .truncatedName=p->truncatedName,.signalEntry=p->signalEntry,
        .sigreturn=p->sigreturn,.mask=p->mask,.raw=p->raw,.hasMode=p->hasMode,.consoleMode=p->consoleMode,
        .fs=(flags&CLONE_SETTLS)?r->tls:p->fs,.gs=p->gs,
        .clearTid=(flags&CLONE_CHILD_CLEARTID)?r->ctid:0,
        .childTid=(flags&CLONE_CHILD_SETTID)?r->ctid:0};
    if (p->actions) {
        if (flags&CLONE_SIGHAND) {
            child->actions=p->actions;
            child->actions->refs++;
        } else {
            child->actions=HeapTryAlloc(sizeof *p->actions);
            if (!child->actions) goto nomem;
            *child->actions=*p->actions;
            child->actions->refs=1;
        }
        child->linuxMask=p->linuxMask;
        if (!(flags&CLONE_VM)) {
            child->altBase=p->altBase;
            child->altSize=p->altSize;
        }
        memcpy(child->savedMask,p->savedMask,sizeof p->savedMask);
    }
    strcpy(child->executable,p->executable);
    if (!r->stack) {
        child->signalDepth=p->signalDepth;
        memcpy(child->signals,p->signals,sizeof p->signals);
    }
    child->block=VmmAllocate(KSTACK);
    if (!child->block) goto nomem;
    if (flags&CLONE_VM) {
        child->mm=p->mm;
        child->mm->refs++;
    } else {
        child->mm=HeapTryAlloc(sizeof *child->mm);
        if (!child->mm) goto nomem;
        *child->mm=(AddressSpace){.refs=1,.root=VmmFork(p->root),.imageSize=p->mm->imageSize};
        if (!child->mm->root || !MapCopy(child->mm,p->mm)) goto nomem;
        if ((flags&CLONE_PARENT_SETTID) && !VmmUserRange(p->root,r->ptid,4,1)) goto nomem;
    }
    child->root=child->mm->root;
    enum { FRAME=ARCH_VECTOR_SIZE+sizeof(ArchSyscallFrame) };
    memcpy(child->block+KSTACK-FRAME,p->block+KSTACK-FRAME,FRAME);
    if (r->stack) *(uint64_t *)(child->block+KSTACK-8)=r->stack;
    if (flags&CLONE_FILES) {
        child->group=p->group;
        child->group->refs++;
    } else {
        child->group=HeapTryAlloc(sizeof *child->group);
        if (!child->group) goto nomem;
        *child->group=(FileGroup){.refs=1};
        FdCopy(child->group->table,p->files);
    }
    child->files=child->group->table;
    child->slot=newSlot(p->slot->pid);
    int thread=child->slot?ThreadCreate(childMain,child,KSTACK):-1;
    if (thread<0) {
        if (child->slot) *child->slot=(ProcessSlot){0};
        discard(child);
        return jobError(p,EAGAIN);
    }
    if (flags&CLONE_FS) FsThreadShare(thread);
    ProcessSlot *s=child->slot;
    s->parent=(flags&(CLONE_PARENT|CLONE_THREAD))?p->slot->parent:p->slot->tgid;
    if (flags&CLONE_THREAD) s->tgid=p->slot->tgid;
    s->program=child;
    int tid=s->pid;
    if (flags&CLONE_PARENT_SETTID) *(int *)r->ptid=tid;
    if (flags&CLONE_VFORK)
        while (s->pid==tid && s->program==child) ThreadYield();
    return tid;
nomem:
    discard(child);
    return jobError(p,ENOMEM);
}

int UserRun(void *image, size_t size, uint8_t *permissions, size_t entry, size_t stack,
            const void *dynamic, size_t dynBytes,
            char *const argv[], OsApi *api, const char *path) {
    return UserRunImage(image,size,permissions,entry,stack,dynamic,dynBytes,argv,api,path,NULL);
}

int UserRunImage(void *image, size_t size, uint8_t *permissions, size_t entry, size_t stack,
            const void *dynamic, size_t dynBytes,
            char *const argv[], OsApi *api, const char *path,const ElfStart *elf) {
    int valid = userEnabled && api && entry < size && permissions[entry / 4096] == 'X';
    UserProcess *p = valid ? HeapTryAlloc(sizeof *p) : NULL;
    if (!p) {
        free(permissions);
        VmmFree(image);
        return valid ? -3 : -2;
    }
    UserProcess *caller = activeUser;
    int replacing = caller && caller->loading;
    *p = (UserProcess){.api = *api, .image = image, .permissions = permissions,
                       .personality=elf?PERS_LINUX_ELF:PERS_NATIVE,
                       .imageBase=elf?elf->base:USER_IMAGE,
                       .size = size, .entry = entry, .stack = PAGE_ROUND(stack),
                       .depth = caller ? caller->depth + !replacing : 1};

    // Use the file the loader opened. An arbitrary argv[0] cannot grant access.
    char resolved[256];
    if (path && !FsResolvePath(path,p->executable)) p->executable[0]=0;
    p->setupClient = !elf && path && FsResolvePath(path, resolved) &&
                     !strcasecmp(resolved, "C:/usr/bin/SETUP.EXE");
    if (!elf && replacing && !UserUid() && path && FsResolvePath(path,resolved) &&
        (!strcasecmp(resolved,"C:/bin/sh.exe") ||
         !strcasecmp(resolved,"C:/bin/bash.exe"))) p->shell=1;
    // Native launches have no parent environment. Preserve explicit execve environments.
    char *consoleEnv[]={"TERM=edos-256color","COLORTERM=truecolor",NULL};
    int rc = prepare(p, argv, replacing ? caller->execEnv : consoleEnv, dynamic, dynBytes,elf);
    if (rc) {
        discard(p);
        return rc;
    }
    const char *base=path ? path : "unknown";
    for (const char *s=base; *s; ++s)
        if (*s=='/' || *s=='\\' || *s==':') base=s+1;
    ProcCommand *cmd=&p->command;
    size_t n=strlen(base);
    if (n>4 && !strcasecmp(base+n-4,".exe")) n-=4;
    // Never signal a long executable through a truncated prefix.
    if (n>=sizeof cmd->name) { p->truncatedName=1; n=sizeof cmd->name-1; }
    for (size_t i=0;i<n;i++) {
        unsigned char ch=base[i];
        cmd->name[i]=ch<32 || ch==127 ? '?' : ch;
    }
    for (int i=0;i<p->argc && cmd->length<sizeof cmd->args;i++) {
        size_t len=strlen(argv[i])+1;
        if (len>sizeof cmd->args-cmd->length) len=sizeof cmd->args-cmd->length;
        memcpy(cmd->args+cmd->length,argv[i],len);
        cmd->length+=len;
        cmd->args[cmd->length-1]=0;
    }
    if (replacing) {
        caller->replacement = p;
        return 0;
    }
    // Restricted compiler and TLS children must not inherit caller files.
    if (caller && api->Spawn) {
        FdCopy(p->files, caller->files);
        FdCloseAll(p->files, 1);
    } else if (FdInit(p->files)) {
        discard(p);
        return -3;
    }
    ProcessSlot *slot = newSlot(caller ? caller->slot->pid : 0);
    if (!slot) {
        discard(p);
        return -3;
    }
    p->slot = slot;
    if (!caller && argv==initArgs) slot->pid=slot->tgid=slot->pgid=1;
    slot->leader=p->shell || (!caller && argv==loginArgs);
    if (slot->leader) slot->session=slot->pid;
    int tty=slot->tty;
    int previous=foregroundGroup[tty];
    if (!caller) foregroundGroup[tty]=slot->pgid;
    KbdStream stream = {0};
    // Only synchronous foreground launches can safely nest the global
    // keyboard queue. A forked thread can outlive the foreground caller.
    int foreground = !caller || UserForeground();
    KbdStream *parent = foreground ? KbdSwitchStream(&stream) : NULL;
    rc = run(p);
    if (!caller) foregroundGroup[tty]=previous;
    *slot = (ProcessSlot){0}; // synchronous shell/Spawn caller
    if (foreground) {
        ConsoleResetAnsi();
        KbdSwitchStream(parent);
    }
    return rc;
}
