#include "heap.h"
#include "pmm.h"
#include "vmm.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define PRESENT 1ull
#define LARGE 128ull
#define ADDRESS 0x000ffffffffff000ull
static uint64_t kernel;
static int nxEnabled;

static uint64_t active(void) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    return cr3 & ADDRESS;
}

void VmmInit(int nx) {
    uint64_t cr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (!(cr4 & (1ull << 12)))
        kernel = active();
    nxEnabled = nx;
}

uint64_t VmmKernelRoot(void) { return kernel; }

// Validate inherited MMIO windows without dereferencing an unmapped BAR.
// Firmware may use 1 GiB, 2 MiB or 4 KiB leaves.
int VmmIdentityRange(uint64_t base,size_t size) {
    if (!kernel || !size || base>=(1ull<<47) || size>(1ull<<47)-base) return 0;
    uint64_t end=base+size;
    if (base<USER_END && end>USER_BASE) return 0;
    while (base<end) {
        uint64_t *table=(void *)kernel;
        for (int shift=39;shift>=12;shift-=9) {
            uint64_t entry=table[(base>>shift)&511];
            if (!(entry&PRESENT) || !(entry&VM_WRITE)) return 0;
            if (shift==12 || (shift<39 && (entry&LARGE))) {
                uint64_t mask=(1ull<<shift)-1;
                if ((entry&ADDRESS&~mask)!=(base&~mask)) return 0;
                base=(base|mask)+1;
                break;
            }
            table=(void *)(entry&ADDRESS);
        }
    }
    return 1;
}

void VmmSwitch(uint64_t root) {
    if (root && active() != root)
        __asm__ volatile("mov %0,%%cr3" ::"r"(root) : "memory");
}

// BootInfo supplies a contiguous identity-mapped heap. Never expose allocator
// headers or partial pages. Only free through the supervisor identity alias.
void *VmmAllocate(size_t size) {
    if (!size || size > SIZE_MAX - 8192)
        return NULL;
    size = PAGE_ROUND(size);
    void *raw = HeapTryAlloc(size + 4096 + sizeof(void *));
    if (!raw)
        return NULL;
    void **page = (void **)PAGE_ROUND((uintptr_t)raw + sizeof(void *));
    page[-1] = raw;
    return memset(page, 0, size);
}

void VmmFree(void *page) {
    if (page)
        free(((void **)page)[-1]);
}

uint64_t VmmCloneKernelMappings(void) {
    if (!kernel || (((uint64_t *)kernel)[USER_BASE >> 39] & PRESENT))
        return 0;
    uint64_t *root = VmmAllocate(4096);
    if (!root)
        return 0;
    for (int i = 0; i < 512; ++i)
        root[i] = ((uint64_t *)kernel)[i] & ~VM_USER;
    root[USER_BASE >> 39] = 0;
    return (uintptr_t)root;
}

static uint64_t *leaf(uint64_t root, uint64_t va, int create) {
    if (!root || root == kernel || va < USER_BASE || va >= USER_END)
        return NULL;
    uint64_t *table = (void *)root;
    for (int shift = 39; shift > 12; shift -= 9) {
        uint64_t *slot = &table[(va >> shift) & 511];
        if (!(*slot & PRESENT)) {
            if (!create)
                return NULL;
            void *child = VmmAllocate(4096);
            if (!child)
                return NULL;
            *slot = (uintptr_t)child | PRESENT | VM_WRITE | VM_USER;
        }
        if ((*slot & (LARGE | VM_USER | VM_WRITE)) != (VM_USER | VM_WRITE))
            return NULL;
        table = (void *)(*slot & ADDRESS);
    }
    return &table[(va >> 12) & 511];
}

static void flush(uint64_t root, uint64_t va) {
    if (root == active())
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

int VmmMapPage(uint64_t root, uint64_t va, uint64_t pa, uint64_t flags) {
    if ((va & PAGE_MASK_4K) || !pa || (pa & ~ADDRESS) || !(flags & VM_USER) ||
        (flags & ~(VM_USER | VM_WRITE | VM_NX)) || ((flags & VM_WRITE) && !(flags & VM_NX)))
        return 0;
    uint64_t *pte = leaf(root, va, 1);
    if (!pte || (*pte & PRESENT))
        return 0;
    *pte = pa | PRESENT | (nxEnabled ? flags : flags & ~VM_NX);
    flush(root, va);
    return 1;
}

// Software bits 9 and 10. Only managed RAM is copied on write.
#define PTE_COW (1ull<<9)
#define MANAGED (1ull<<10)
#define SHARED (1ull<<11)

// The library cache owns a separate reference. A later mprotect to RW
// therefore breaks sharing through the usual managed-page CoW path.
int VmmMapLibrary(uint64_t root,uint64_t va,uintptr_t frame,int data) {
    if (!VmmMapPage(root,va,frame,VM_USER | (data ? VM_NX : 0))) return 0;
    PmmRetain(frame);
    *leaf(root,va,0)|=MANAGED | (data ? PTE_COW : 0);
    return 1;
}

int VmmPrivate(uint64_t root,uint64_t va,const void *data,uint64_t flags) {
    uintptr_t pa=PmmFrame(data);
    if (!pa) return 0;
    if (!VmmMapPage(root,va,pa,flags)) {
        PmmRelease(pa);
        return 0;
    }
    *leaf(root,va,0)|=MANAGED;
    return 1;
}

static int cloneTable(uint64_t *src,uint64_t *dst,int level) {
    for (int i=0;i<512;i++) {
        uint64_t entry=src[i];
        if (!(entry&PRESENT)) continue;
        if (level>1) {
            uint64_t *child=VmmAllocate(4096);
            if (!child) return 0;
            dst[i]=(uintptr_t)child|PRESENT|VM_USER|VM_WRITE;
            if (!cloneTable((void *)(entry&ADDRESS),child,level-1)) return 0;
        } else {
            if (entry&MANAGED) {
                PmmRetain(entry&ADDRESS);
                if ((entry&VM_WRITE) && !(entry&SHARED)) src[i]=entry=(entry&~VM_WRITE)|PTE_COW;
            }
            dst[i]=entry; // framebuffer intentionally remains shared
        }
    }
    return 1;
}

uint64_t VmmFork(uint64_t parent) {
    uint64_t root=VmmCloneKernelMappings();
    if (!root) return 0;
    unsigned index=USER_BASE>>39;
    uint64_t *child=VmmAllocate(4096);
    if (!child) { VmmDestroy(root); return 0; }
    ((uint64_t *)root)[index]=(uintptr_t)child|PRESENT|VM_USER|VM_WRITE;
    int ok=cloneTable((void *)(((uint64_t *)parent)[index]&ADDRESS),child,3);
    // Flush parent writes even on partial failure. A sole owner can
    // upgrade a leftover CoW entry without allocating.
    if (active()==parent) __asm__ volatile("mov %0,%%cr3"::"r"(parent):"memory");
    if (!ok) { VmmDestroy(root); return 0; }
    return root;
}

int VmmCow(uint64_t root,uint64_t va) {
    uint64_t *pte=leaf(root,va,0);
    const uint64_t required=PRESENT|VM_USER|MANAGED|PTE_COW;
    if (!pte || (*pte&required)!=required) return 0;
    uintptr_t old=*pte&ADDRESS;
    if (PmmRefs(old)>1) {
        uintptr_t pa=PmmFrame((void *)old);
        if (!pa) return -1;
        *pte=(*pte&~ADDRESS)|pa;
        PmmRelease(old);
    }
    *pte=(*pte&~PTE_COW)|VM_WRITE;
    flush(root,va);
    return 1;
}

int VmmUnmapPage(uint64_t root, uint64_t va) {
    uint64_t *pte = leaf(root, va, 0);
    if ((va & PAGE_MASK_4K) || !pte || !(*pte & PRESENT))
        return 0;
    if (*pte&MANAGED) PmmRelease(*pte&ADDRESS);
    *pte = 0;
    flush(root, va);
    return 1;
}

int VmmUserRange(uint64_t root, uint64_t va, size_t size, int write) {
    if (va < USER_BASE || va >= USER_END || size > USER_END - va)
        return 0;
    uint64_t need = PRESENT | VM_USER | (write ? VM_WRITE : 0);
    for (uint64_t p = va & ~PAGE_MASK_4K; p < va + size; p += 4096) {
        uint64_t *pte = leaf(root, p, 0);
        // Kernel copyout must break sharing even if CR0.WP is clear.
        if (write && pte && (*pte&PTE_COW) && VmmCow(root,p)!=1) return 0;
        if (!pte || (*pte & need) != need)
            return 0;
    }
    return 1;
}

// Copy from a non-current address space without switching CR3. No yield
// between validation and copying through the supervisor identity map.
int VmmReadUser(uint64_t root,void *dest,uint64_t src,size_t size) {
    if (!VmmUserRange(root,src,size,0)) return 0;
    unsigned char *out=dest;
    while (size) {
        size_t offset=src&PAGE_MASK_4K,n=4096-offset;
        if (n>size) n=size;
        uint64_t frame=*leaf(root,src,0)&ADDRESS;
        memcpy(out,(void *)(frame+offset),n);
        out+=n;
        src+=n;
        size-=n;
    }
    return 1;
}

static void destroyTable(uint64_t entry, int level) {
    if (!(entry & PRESENT))
        return;
    uint64_t *table = (void *)(entry & ADDRESS);
    if (level > 1)
        for (int i = 0; i < 512; ++i)
            destroyTable(table[i], level - 1);
    else
        for (int i=0;i<512;i++)
            if (table[i]&MANAGED) PmmRelease(table[i]&ADDRESS);
    VmmFree(table);
}

void VmmDestroy(uint64_t root) {
    if (!root || root == kernel || root == active())
        return;
    destroyTable(((uint64_t *)root)[USER_BASE >> 39], 3);
    VmmFree((void *)root);
}

// The lower gigabyte contains the gates, image and video.
// The growable heap, stack and guard live above mmap.
#include "mapping.h"
#include "dev.h"
#include "kdriver.h"
#include "tty.h"
#include <fcntl.h>
// SHARED without MANAGED marks borrowed device pages. The driver
// or console owns the underlying memory. Bit 52 is software-only.
#define DEVICE_RO (1ull<<52)
#include <sys/mman.h>
#include <errno.h>
// Low 2 GiB: executable and PC-relative imports. Next GiB: video.
#define MAP_LOW (USER_BASE+(3ull<<30))
#define MAP_HIGH USER_HEAP_BASE
#define DIRTY 64ull
struct MappingFile {
    MappingFile *next;
    UserFd fd;
    uintptr_t va;
    off_t offset;
    uint64_t root;
    MappingFile *other,**back;
};
// Index live aliases by open description, including mappings made after fork.
// Every registered node holds a reference until its PTE is removed.
static MappingFile *aliases[128];
static MappingFile **chain(struct Description *file) {
    return aliases+(((uintptr_t)file>>4)&127);
}
static void registerFile(MappingFile *f,uint64_t root) {
    f->root=root;
    f->back=chain(f->fd.file);
    f->other=*f->back;
    if (f->other) f->other->back=&f->other;
    *f->back=f;
}
static void unregisterFile(MappingFile *f) {
    *f->back=f->other;
    if (f->other) f->other->back=f->back;
    FdRelease(&f->fd);
    free(f);
}

uintptr_t VmmFutexKey(uint64_t root,uintptr_t address) {
    uint64_t *e=leaf(root,address,0);
    return e && (*e&SHARED) ? (*e&ADDRESS)+(address&4095) : 0;
}

static uint64_t protection(uint64_t entry,int prot) {
    entry &= ~(VM_NX|VM_USER|VM_WRITE|PTE_COW);
    // A supervisor-only leaf retains the managed frame for PROT_NONE.
    if (prot) entry|=VM_USER;
    if (nxEnabled && !(prot&PROT_EXEC)) entry|=VM_NX;
    if (prot&PROT_WRITE)
        entry|=(entry&SHARED) || PmmRefs(entry&ADDRESS)==1 ? VM_WRITE:PTE_COW;
    return entry;
}
static int range(uintptr_t a,size_t n) {
    return !(a&4095) && a>=MAP_LOW && a<MAP_HIGH && n<=MAP_HIGH-a;
}
static int validProt(int prot) {
    return !(prot&~7) && (prot&6)!=6;
}

static int syncFile(MappingFile *f) {
    uint64_t *pte=leaf(f->root,f->va,0);
    if (!f->fd.flags || !pte || !(*pte&MANAGED) || !(*pte&SHARED)) return 0;
    if (!(*pte&DIRTY)) return 0;
    int error=FdPage(&f->fd,(void *)(*pte&ADDRESS),f->offset,1);
    if (!error) { *pte&=~DIRTY; flush(f->root,f->va); }
    return error;
}

int MapFileSync(struct Description *file) {
    for (MappingFile *f=*chain(file);f;f=f->other)
        if (f->fd.file==file && syncFile(f)) return EIO;
    return 0;
}
void MapWritten(struct Description *file,off_t offset,const void *data,size_t size) {
    if (offset<0 || !size) return;
    for (MappingFile *f=*chain(file);f;f=f->other) {
        if (f->fd.file!=file) continue;
        uint64_t start=offset>f->offset?offset:f->offset;
        uint64_t end=offset+size,limit=(uint64_t)f->offset+4096;
        if (limit<end) end=limit;
        if (start>=end) continue;
        uintptr_t pa=*leaf(f->root,f->va,0)&ADDRESS;
        memmove((void *)(pa+start-f->offset),(const char *)data+(start-offset),end-start);
    }
}

// Coalesce adjacent user pages with identical logical permissions. Never
// expose physical addresses, kernel mappings or the transient CoW bit.
typedef struct {
    char *buf;
    size_t used, cap;
    uint64_t first,end,flags;
} MapReport;

static int emitMap(MapReport *m) {
    if (!m->end) return 0;
    int n=snprintf(m->buf+m->used,m->cap-m->used,
        "%x%08x-%x%08x %c%c%c%c 00000000 00:00 0\n",
        (unsigned)(m->first>>32),(unsigned)m->first,(unsigned)(m->end>>32),(unsigned)m->end,
        m->flags&VM_USER?'r':'-',m->flags&VM_WRITE?'w':'-',
        (m->flags&VM_USER) && !(m->flags&VM_NX)?'x':'-',m->flags&SHARED?'s':'p');
    if (n<0 || (size_t)n>=m->cap-m->used) return -EOVERFLOW;
    m->used+=n;
    return 0;
}

static int reportTable(MapReport *m,uint64_t *table,int shift,uint64_t base) {
    for (unsigned i=0;i<512;i++) {
        uint64_t e=table[i],va=base+((uint64_t)i<<shift);
        if (!(e&PRESENT)) continue;
        if (shift>12) {
            if (!(e&VM_USER) || (e&LARGE)) continue;
            int rc=reportTable(m,(void *)(e&ADDRESS),shift-9,va);
            if (rc) return rc;
            continue;
        }
        if (!(e&(VM_USER|MANAGED|SHARED))) continue;
        uint64_t flags=e&(VM_USER|VM_WRITE|VM_NX|SHARED);
        if (e&PTE_COW) flags|=VM_WRITE;
        if (va!=m->end || flags!=m->flags) {
            int rc=emitMap(m);
            if (rc) return rc;
            m->first=va;
            m->flags=flags;
        }
        m->end=va+4096;
    }
    return 0;
}

int VmmMaps(uint64_t root,char *buf,size_t cap) {
    uint64_t e=((uint64_t *)root)[USER_BASE>>39];
    if ((e&(PRESENT|VM_USER))!=(PRESENT|VM_USER)) return 0;
    MapReport m={.buf=buf,.cap=cap};
    int rc=reportTable(&m,(void *)(e&ADDRESS),30,USER_BASE);
    if (!rc) rc=emitMap(&m);
    return rc ? rc : (int)m.used;
}

// Walk only populated subtrees. Drop empty page tables on unmap, but
// retain them while committing a staged MAP_FIXED replacement.
static int eraseRange(AddressSpace *mm,uint64_t *table,int shift,
                      uintptr_t start,uintptr_t end,int keep,int pruneOnly) {
    uintptr_t step=1ull<<shift;
    while (start<end) {
        uintptr_t next=(start&~(step-1))+step;
        uint64_t *e=table+((start>>shift)&511);
        if (*e&PRESENT) {
            if (shift==12) {
                if (!pruneOnly && (*e&(MANAGED|SHARED))) {
                    if (*e&MANAGED) PmmRelease(*e&ADDRESS);
                    *e=0;
                    mm->bytes-=4096;
                    flush(mm->root,start);
                }
            } else {
                uint64_t *child=(void *)(*e&ADDRESS);
                if (eraseRange(mm,child,shift-9,start,next<end?next:end,keep,pruneOnly)) {
                    *e=0;
                    VmmFree(child);
                }
            }
        }
        start=next;
    }
    if (keep || shift==30) return 0;
    for (unsigned i=0;i<512;i++) if (table[i]&PRESENT) return 0;
    return 1;
}
static void erase(AddressSpace *mm,uintptr_t a,uintptr_t end,int keep,int pruneOnly) {
    uint64_t e=((uint64_t *)mm->root)[USER_BASE>>39];
    eraseRange(mm,(void *)(e&ADDRESS),30,a,end,keep,pruneOnly);
}

int MapChange(AddressSpace *mm,int op,uintptr_t a,size_t n,int arg) {
    if (op==SYS_MPROTECT) {
        // Also allow RELRO and stack guards on managed image/stack pages.
        // Never change the syscall gates, argument block or video aperture.
        if ((a&4095) || a<USER_BASE+0x400000 || a>=USER_END || n>USER_END-a) return EINVAL;
    } else if (!range(a,n)) return EINVAL;
    if (op==SYS_MPROTECT && !validProt(arg)) return EINVAL;
    if (op==SYS_MSYNC && ((arg&~7) || ((arg&MS_SYNC)&&(arg&MS_ASYNC)))) return EINVAL;
    if (!n) return op==SYS_MUNMAP?EINVAL:0;
    uintptr_t end=a+PAGE_ROUND(n);
    if (op!=SYS_MUNMAP) {
        for (uintptr_t v=a;v<end;v+=4096) {
            uint64_t *e=leaf(mm->root,v,0);
            if (!e || !(*e&(MANAGED|SHARED))) return ENOMEM;
            if (op==SYS_MPROTECT && !(*e&MANAGED) &&
                ((arg&PROT_EXEC) || ((arg&PROT_WRITE) && (*e&DEVICE_RO)))) return EACCES;
        }
    }
    for (MappingFile *f=mm->files;f;f=f->next) {
        if (f->va<a || f->va>=end) continue;
        if (op==SYS_MPROTECT) {
            if ((arg&PROT_WRITE) && !f->fd.flags) return EACCES;
        } else if (op==SYS_MSYNC) {
            // Dirty bits belong to each translation, including sibling aliases.
            for (MappingFile *other=*chain(f->fd.file);other;other=other->other)
                if (other->fd.file==f->fd.file && other->offset==f->offset && syncFile(other)) return EIO;
        } else if (syncFile(f)) return EIO;
    }
    if (op==SYS_MSYNC) return 0;
    if (op==SYS_MUNMAP) {
        MappingFile **it=&mm->files;
        while (*it) {
            MappingFile *f=*it;
            if (f->va<a || f->va>=end) { it=&f->next; continue; }
            *it=f->next;
            unregisterFile(f);
        }
        erase(mm,a,end,arg,0);
        return 0;
    }
    for (uintptr_t v=a;v<end;v+=4096) {
        uint64_t *e=leaf(mm->root,v,0);
        *e=protection(*e,arg);
        flush(mm->root,v);
    }
    return 0;
}

static uintptr_t hole(uint64_t root,uintptr_t base,size_t n,int fixed) {
    while (range(base,n)) {
        uintptr_t v=base;
        for (;v<base+n;v+=4096) {
            uint64_t *e=leaf(root,v,0);
            if (e && (*e&PRESENT)) break;
        }
        if (v==base+n) return base;
        if (fixed) return 0;
        base=v+4096;
    }
    return 0;
}

intptr_t MapCreate(AddressSpace *mm,UserFd *files,const OsMap *r,const OsFramebuffer *fb) {
    int flags=r->flags,shared=flags&MAP_SHARED;
    int fixed=flags&(MAP_FIXED|MAP_FIXED_NOREPLACE);
    uintptr_t a=r->addr;
    if (!validProt(r->prot) || !r->length || (flags&3)==0 || (flags&3)==3 ||
        (flags&~(3|MAP_FIXED|MAP_FIXED_NOREPLACE|MAP_ANON|MAP_STACK|MAP_NORESERVE)) ||
        (r->offset&4095) || r->offset<0) return -EINVAL;
    if (r->length>MAP_HIGH-MAP_LOW) return -ENOMEM;
    size_t n=PAGE_ROUND(r->length);
    if (fixed && !range(a,n)) return -EINVAL;
    if (flags&MAP_FIXED_NOREPLACE) {
        if (!hole(mm->root,a,n,1)) return -EEXIST;
    } else if (!fixed) {
        a=hole(mm->root,a&~4095ull,n,1);
        if (!a) a=hole(mm->root,MAP_LOW,n,0);
        if (!a) return -ENOMEM;
    }
    int mode;
    int node=(flags&MAP_ANON) ? DEV_NONE : FdDevice(files,r->fd,&mode);
    if (node==DEV_FB) {
        uintptr_t pixels=(uintptr_t)fb->pixels;
        size_t bytes=(size_t)fb->stride*fb->height*4;
        if (!pixels || (pixels&4095)) return -ENODEV;
        if (!shared || (size_t)r->offset>bytes || r->length>bytes-r->offset) return -EINVAL;
        if (n>bytes-r->offset && !ConsoleOwnsBuffer(fb->pixels)) return -EINVAL;
        if (mode==O_WRONLY || (r->prot&PROT_EXEC) ||
            ((r->prot&PROT_WRITE) && mode!=O_RDWR)) return -EACCES;
        for (size_t i=0;i<n;i+=4096) {
            if (!leaf(mm->root,a+i,1)) {
                erase(mm,a,a+n,0,1);
                return -ENOMEM;
            }
        }
        if (fixed) {
            int err=MapChange(mm,SYS_MUNMAP,a,n,1);
            if (err) { erase(mm,a,a+n,0,1); return -err; }
        }
        uint64_t bits=PRESENT|SHARED|(mode==O_RDWR?0:DEVICE_RO);
        for (size_t i=0;i<n;i+=4096) {
            *leaf(mm->root,a+i,0)=protection((pixels+r->offset+i)|bits,r->prot);
            flush(mm->root,a+i);
        }
        mm->bytes+=n;
        return a;
    }
    UserFd fd={0};
    uintptr_t borrowed=0;
    if (node>=DEV_DRIVER) {
        if (!shared || r->offset>INT64_MAX-n) return -EINVAL;
        if (mode==O_WRONLY || (r->prot&PROT_EXEC) ||
            ((r->prot&PROT_WRITE) && mode!=O_RDWR)) return -EACCES;
        borrowed=(uintptr_t)DriverMap(node,r->length,r->prot,r->offset);
        if (!borrowed) return -ENODEV;
        // The mapping owns a description reference per page, including
        // after fork and partial unmaps. Never write these pages to disk.
        fd=files[r->fd];
        fd.flags=(mode==O_RDWR && (r->prot&PROT_WRITE));
        FdRetain(&fd);
    } else if (!(flags&MAP_ANON)) {
        if (n>INT32_MAX || r->offset>INT32_MAX-n) return -EOVERFLOW;
        int err=FdBacking(files,r->fd,&fd);
        if (err) return -err;
        if (!shared && MapFileSync(fd.file)) { FdRelease(&fd); return -EIO; }
        if (shared && (r->prot&PROT_WRITE) && !fd.flags) { FdRelease(&fd); return -EACCES; }
    }
    // Stage all resources before replacing any MAP_FIXED translation.
    int err=ENOMEM;
    uintptr_t *frames=HeapTryAlloc(n/4096*sizeof *frames);
    MappingFile *pending=NULL;
    size_t count=0;
    if (!frames) goto fail;
    for (size_t i=0;i<n;i+=4096) {
        if (!leaf(mm->root,a+i,1)) goto fail;
        uintptr_t pa=0;
        if (shared && fd.file) {
            MappingFile *f=HeapTryAlloc(sizeof *f);
            if (!f) goto fail;
            *f=(MappingFile){pending,fd,a+i,r->offset+i};
            FdRetain(&f->fd);
            pending=f;
            if (borrowed) {
                frames[count++]=borrowed+i;
                continue;
            }
            for (MappingFile *old=*chain(fd.file);old;old=old->other)
                if (old->fd.file==fd.file && old->offset==f->offset) {
                    pa=*leaf(old->root,old->va,0)&ADDRESS;
                    PmmRetain(pa);
                    break;
                }
        }
        if (!pa) {
            pa=PmmFrame(NULL);
            if (!pa) goto fail;
            if (fd.file && FdPage(&fd,(void *)pa,r->offset+i,0)) {
                PmmRelease(pa); err=EIO; goto fail;
            }
        }
        frames[count++]=pa;
    }
    if (fixed && (err=MapChange(mm,SYS_MUNMAP,a,n,1))) goto fail;
    for (size_t i=0;i<count;i++) {
        uintptr_t v=a+i*4096;
        uint64_t ownership=borrowed ? (fd.flags ? 0 : DEVICE_RO) : MANAGED;
        *leaf(mm->root,v,0)=protection(frames[i]|PRESENT|ownership|(shared?SHARED:0),r->prot);
        flush(mm->root,v);
    }
    mm->bytes+=n;
    while (pending) {
        MappingFile *f=pending;
        registerFile(f,mm->root);
        pending=f->next; f->next=mm->files; mm->files=f;
    }
    free(frames);
    FdRelease(&fd);
    return a;
fail:
    erase(mm,a,a+n,0,1);
    while (!borrowed && count) PmmRelease(frames[--count]);
    free(frames);
    while (pending) {
        MappingFile *f=pending;
        pending=f->next; FdRelease(&f->fd); free(f);
    }
    FdRelease(&fd);
    return -err;
}
int MapCopy(AddressSpace *dst,AddressSpace *src) {
    if (!LinkCopy(dst,src)) return 0;
    dst->bytes=src->bytes;
    dst->heapSize=src->heapSize;
    dst->linuxBreak=src->linuxBreak;
    for (MappingFile *f=src->files;f;f=f->next) {
        MappingFile *copy=HeapTryAlloc(sizeof *copy);
        if (!copy) return 0;
        *copy=*f;
        FdRetain(&copy->fd);
        registerFile(copy,dst->root);
        copy->next=dst->files;
        dst->files=copy;
    }
    return 1;
}
void MapRelease(AddressSpace *mm) {
    if (!mm || --mm->refs) return;
    while (mm->files) {
        MappingFile *f=mm->files;
        mm->files=f->next;
        syncFile(f);
        unregisterFile(f);
    }
    LinkRelease(mm);
    VmmDestroy(mm->root);
    free(mm);
}
