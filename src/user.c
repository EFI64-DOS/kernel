#include "user.h"
#include "edos.h"
#include "keyboard.h"
#include "font.h"
#include "fs.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define GATES (USER_BASE + 0x10000)
#define PARAMS (USER_BASE + 0x20000)
#define HEAP (USER_BASE + 0x10000000)
#define VIDEO (USER_BASE + 0x20000000)
#define TOP (USER_END - 4096)
#define KSTACK (256 * 1024)
#define ARG_SPACE 65536
#define RW (VM_USER | VM_WRITE | VM_NX)

struct UserProcess {
    uintptr_t continuation; // UserEnter / UserLeave
    uint64_t root;
    OsApi *api;
    void *heap;
    size_t heapSize;
    uint8_t owned[OS_FD_LIMIT];
    int error;
    unsigned depth;
};
extern UserProcess *activeUser;
extern int userEnabled;
extern int UserEnter(int, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
extern _Noreturn void UserLeave(int);

static int map(UserProcess *p, uintptr_t va, uintptr_t pa, size_t bytes, uint64_t flags) {
    for (size_t off = 0; off < bytes; off += 4096)
        if (!VmmMapPage(p->root, va + off, pa + off, flags))
            return 0;
    return 1;
}

static void releaseHeap(UserProcess *p) {
    for (size_t off = 0; off < p->heapSize; off += 4096)
        VmmUnmapPage(p->root, HEAP + off);
    VmmFree(p->heap);
    p->heap = NULL;
    p->heapSize = 0;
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
    if (p->depth >= 4 || !p->api->Spawn || !stringOk(p, path, 512))
        return -1;
    char *argv[65];
    for (unsigned i = 0; i < 65; ++i) {
        if (!VmmUserRange(p->root, args, 8, 0))
            return -1;
        memcpy(&argv[i], (void *)args, 8);
        if (!argv[i])
            return p->api->Spawn((char *)path, argv);
        if (!stringOk(p, (uintptr_t)argv[i], 512))
            return -1;
        args += 8;
    }
    return -1;
}

static intptr_t dispatch(UserProcess *p, uintptr_t op, uintptr_t a, uintptr_t b, uintptr_t c) {
    OsApi *api = p->api;
    const OsFileApi *f = api->Files;
    const OsClockApi *clock = api->Clock;
    if ((op >= SYS_READ && op <= SYS_FSTAT) || op == SYS_SYNC) {
        if (a >= OS_FD_LIMIT || !p->owned[a]) {
            p->error = EBADF;
            return -1;
        }
    }
#define VALID(addr, n, w) VmmUserRange(p->root, (addr), (n), (w))
    switch (op) {
    case SYS_EXIT:
        UserLeave((int)a);
    case SYS_PRINT:
        if (!stringOk(p, a, 65536))
            break;
        api->Print((char *)a);
        return 0;
    case SYS_CHAR:
        return api->GetChar();
    case SYS_ALLOC:
        // Newlib requests one contiguous arena per process.
        if (p->heap || !a || a > (32u << 20))
            return 0;
        p->heap = VmmAllocate(a);
        if (!p->heap)
            return 0;
        p->heapSize = a;
        if (!map(p, HEAP, (uintptr_t)p->heap, a, RW)) {
            releaseHeap(p);
            return 0;
        }
        return HEAP;
    case SYS_FREE:
        if (a != HEAP || !p->heap)
            break;
        releaseHeap(p);
        return 0;
    case SYS_SPAWN:
        return spawn(p, a, b);
    case SYS_ERROR:
        return p->error;
    case SYS_KEY:
        if (VALID(a, sizeof(KbdEvent), 1))
            return api->PollKey((void *)a);
        break;
    case SYS_OPEN: {
        if (!stringOk(p, a, 512))
            break;
        int fd = f->Open((char *)a, (int)b, 0666);
        if (fd < 0)
            return -1;
        if (fd < 3 || fd >= OS_FD_LIMIT) {
            f->Close(fd);
            return -1;
        }
        p->owned[fd] = 1;
        return fd;
    }
    case SYS_READ:
        if (c <= INT32_MAX && VALID(b, c, 1))
            return f->Read(a, (void *)b, c);
        break;
    case SYS_WRITE:
        if (c <= INT32_MAX && VALID(b, c, 0))
            return f->Write(a, (void *)b, c);
        break;
    case SYS_SEEK:
        return f->Seek(a, (off_t)b, (int)c);
    case SYS_CLOSE:
        p->owned[a] = 0;
        return f->Close(a);
    case SYS_FSTAT:
        if (VALID(b, sizeof(struct stat), 1))
            return f->Fstat(a, (void *)b);
        break;
    case SYS_STAT:
        if (stringOk(p, a, 512) && VALID(b, sizeof(struct stat), 1))
            return f->Stat((char *)a, (void *)b);
        break;
    case SYS_SYNC:
        return f->Sync(a);
    case SYS_MKDIR:
        if (stringOk(p, a, 512))
            return f->Mkdir((char *)a, b);
        break;
    case SYS_TIME:
    case SYS_RES:
        if (VALID(b, sizeof(struct timespec), 1))
            return (op == SYS_TIME ? clock->GetTime : clock->GetRes)(a, (void *)b);
        break;
    case SYS_SLEEP:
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

intptr_t syscall_dispatch(uintptr_t op, uintptr_t a, uintptr_t b, uintptr_t c) {
    UserProcess *p = activeUser;
    if (op == SYS_ERROR)
        return p->error;
    p->error = 0;
    intptr_t result = dispatch(p, op, a, b, c);
    if (result < 0 && !p->error)
        p->error = p->api->LastError();
    return result;
}

void UserFault(unsigned vector, uint64_t error, uint64_t rip, uint64_t address) {
    if (!activeUser)
        return;
    // This target's Newlib formats %p as a 32-bit long.
    FsSerialPrintf("Ring 3 exception %u error=%x rip=%08x%08x cr2=%08x%08x\n", vector, (unsigned)error,
                   (unsigned)(rip >> 32), (unsigned)rip, (unsigned)(address >> 32), (unsigned)address);
    UserLeave(128 + vector);
}

// Compatibility thunks for PE applications that use the v4 function table.
// The table contains only user addresses. Never copy supervisor callbacks.
typedef struct {
    OsApi api;
    OsFileApi files;
    OsClockApi clock;
    char *argv[513];
} Params;

static int setup(UserProcess *p, Params *params, unsigned char *code, char *const argv[]) {
    // Return from _start: mov r10d,eax; xor eax,eax; syscall; ud2
    memcpy(code, "\x41\x89\xc2\x31\xc0\x0f\x05\x0f\x0b", 9);
    for (int i = 1; i <= SYS_SLEEP; ++i) {
        unsigned char *stub = code + 16 * i;
        // mov r10,rcx; mov eax,imm32; syscall; ret
        memcpy(stub, "\x49\x89\xca\xb8\0\0\0\0\x0f\x05\xc3", 11);
        stub[4] = i;
    }
#define GATE(n) ((void *)(GATES + 16 * SYS_##n))
    params->files = (OsFileApi){GATE(OPEN),  GATE(READ), GATE(WRITE), GATE(SEEK), GATE(CLOSE),
                                GATE(FSTAT), GATE(STAT), GATE(SYNC),  GATE(MKDIR)};
    params->clock = (OsClockApi){GATE(TIME), GATE(RES), GATE(SLEEP)};
    OsFramebuffer screen = p->api->Screen;
    if (screen.pixels) {
        size_t length = (size_t)screen.stride * screen.height * 4;
        if (((uintptr_t)screen.pixels & 4095) || (length & 4095))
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
    int argc = 0;
    size_t used = sizeof(*params);
    while (argv && argv[argc]) {
        size_t len = strlen(argv[argc]) + 1;
        if (argc >= 512 || len > ARG_SPACE - used)
            return -1;
        memcpy((char *)params + used, argv[argc], len);
        params->argv[argc++] = (void *)(PARAMS + used);
        used += len;
    }
    return argc;
}

int UserRun(void *image, size_t size, const uint8_t *permissions, size_t entry, size_t stack,
            char *const argv[], OsApi *api) {
    if (!userEnabled || !api || entry >= size || permissions[entry / 4096] != 'X')
        return -2;
    UserProcess p = {.root = VmmCloneKernelMappings(), .api = api};
    if (!p.root)
        return -3;
    p.depth = activeUser ? activeUser->depth + 1 : 1;
    int result = -3;
    stack = PAGE_ROUND(stack);
    unsigned char *block = VmmAllocate(KSTACK + stack + ARG_SPACE + 4096);
    if (!block)
        goto done;
    uintptr_t rsp0 = (uintptr_t)block + KSTACK;
    Params *params = (void *)(rsp0 + stack);
    unsigned char *code = (unsigned char *)params + ARG_SPACE;
    if (!map(&p, TOP - stack, rsp0, stack, RW) || !map(&p, PARAMS, (uintptr_t)params, ARG_SPACE, RW) ||
        !map(&p, GATES, (uintptr_t)code, 4096, VM_USER))
        goto done;
    for (size_t i = 0; i < size; i += 4096) {
        char perm = permissions[i / 4096];
        if (!perm)
            continue;
        uint64_t flags = perm == 'X' ? VM_USER : perm == 'W' ? RW : VM_USER | VM_NX;
        if (!VmmMapPage(p.root, USER_IMAGE + i, (uintptr_t)image + i, flags))
            goto done;
    }
    int argc = setup(&p, params, code, argv);
    if (argc < 0)
        goto done;
    *(uint64_t *)(rsp0 + stack - 40) = GATES;
    KbdStream stream = {0};
    KbdStream *parent = KbdSwitchStream(&stream);
    ThreadSpace old = ThreadBind((ThreadSpace){p.root, rsp0, &p});
    result = UserEnter(argc, PARAMS + offsetof(Params, argv), PARAMS, TOP - 40, USER_IMAGE + entry);
    ThreadBind(old);
    ConsoleResetAnsi();
    KbdSwitchStream(parent);
    for (int fd = 3; fd < OS_FD_LIMIT; ++fd)
        if (p.owned[fd])
            api->Files->Close(fd);
    releaseHeap(&p);
done:
    VmmDestroy(p.root);
    VmmFree(block);
    return result;
}
