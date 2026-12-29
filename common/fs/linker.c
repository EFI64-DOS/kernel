// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Native EDOS linker. All metadata and fixups are checked in kernel staging
// buffers. A module's pages never need a writable executable mapping.
#include "heap.h"
#include "mapping.h"
#include "user.h"
#include "pmm.h"
#include "fs.h"
#include "edos.h"
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>

#define MAX_LIBS 24
#define LIB_LOW (USER_BASE + (80ull<<20))
#define LIB_HIGH (USER_BASE + (240ull<<20))
#define GLOBAL_HANDLE 1
enum { LAZY=1, NOW=2, NOLOAD=4, GLOBAL=256, NODELETE=4096 };
// Export tables are immutable and contain RVAs. Reuse an exact match
// across independently launched processes, even at different load bases.
typedef struct Symbols {
    struct Symbols *next;
    unsigned refs, mask, count;
    unsigned *slots;
    EdosExport list[];
} Symbols;
static Symbols *symbolList;

// Cache only live library pages. Compare all relocated bytes before sharing,
// including any PC-relative imports. Replacing a file cannot reuse stale text.
typedef struct Code {
    struct Code *next;
    unsigned refs, pages;
    uintptr_t frames[];
} Code;
static Code *codeList;

// Count redundant mappings avoided, excluding each cache reference and
// the first process mapping. A private copy stops contributing on write.
size_t LinkSharedBytes(void) {
    size_t pages=0;
    for (Code *c=codeList;c;c=c->next) {
        if (c->refs<2) continue;
        for (unsigned i=0;i<c->pages;i++) {
            unsigned refs=PmmRefs(c->frames[i]);
            if (refs>2) pages+=refs-2;
        }
    }
    return pages*4096;
}

static Code *retainCode(const uint8_t *image,unsigned pages) {
    for (Code *c=codeList;c;c=c->next) {
        if (c->pages!=pages) continue;
        unsigned i=0;
        while (i<pages && !memcmp((void *)c->frames[i],image+4096*i,4096)) i++;
        if (i==pages) {
            c->refs++;
            return c;
        }
    }
    Code *c=HeapTryAlloc(sizeof *c+pages*sizeof(uintptr_t));
    if (!c) return NULL;
    c->refs=1;
    c->pages=pages;
    for (unsigned i=0;i<pages;i++) {
        c->frames[i]=PmmFrame(image+4096*i);
        if (!c->frames[i]) {
            while (i) PmmRelease(c->frames[--i]);
            free(c);
            return NULL;
        }
    }
    c->next=codeList;
    codeList=c;
    return c;
}

static void releaseCode(Code *c) {
    if (!c || --c->refs) return;
    Code **link=&codeList;
    while (*link!=c) link=&(*link)->next;
    *link=c->next;
    for (unsigned i=0;i<c->pages;i++) PmmRelease(c->frames[i]);
    free(c);
}

typedef struct {
    struct ModuleName {
        unsigned refs;
        char text[256];
    } *name;
    uintptr_t base;
    size_t size, mapped;
    Symbols *symbols;
    Code *code;
    unsigned deps, opens, flags;
    int loading;
} Module;
typedef struct LinkMap {
    Module slot[MAX_LIBS];
    unsigned startup;
    Symbols *main;
} LinkMap;

static void drop(Symbols *s) {
    if (!s || --s->refs) return;
    Symbols **link=&symbolList;
    while (*link!=s) link=&(*link)->next;
    *link=s->next;
    free(s);
}

static LinkMap *registry(AddressSpace *mm) {
    if (!mm->modules) {
        mm->modules=HeapTryAlloc(sizeof(LinkMap));
        if (mm->modules) memset(mm->modules,0,sizeof(LinkMap));
    }
    return mm->modules;
}

int LinkCopy(AddressSpace *dst,AddressSpace *src) {
    if (src->linking) return 0;
    if (!src->modules) return 1;
    LinkMap *map=registry(dst);
    if (!map) return 0;
    *map=*src->modules;
    if (map->main) map->main->refs++;
    for (int i=0;i<MAX_LIBS;i++) {
        if (map->slot[i].name) map->slot[i].name->refs++;
        if (map->slot[i].symbols) map->slot[i].symbols->refs++;
        if (map->slot[i].code) map->slot[i].code->refs++;
    }
    return 1;
}

static void releaseModule(Module *m) {
    if (m->name && !--m->name->refs) free(m->name);
    drop(m->symbols);
    releaseCode(m->code);
}

void LinkRelease(AddressSpace *mm) {
    LinkMap *map=mm->modules;
    if (!map) return;
    for (int i=0;i<MAX_LIBS;i++) {
        releaseModule(&map->slot[i]);
    }
    drop(map->main);
    free(map);
}

static unsigned closure(LinkMap *map,unsigned mask) {
    unsigned old;
    do {
        old=mask;
        for (unsigned i=0;i<MAX_LIBS;i++)
            if (mask&(1u<<i)) mask|=map->slot[i].deps;
    } while (old!=mask);
    return mask;
}

// Sweep after a failed load as well as after the last explicit close.
static void collect(AddressSpace *mm) {
    LinkMap *map=mm->modules;
    unsigned keep=map->startup;
    for (int i=0;i<MAX_LIBS;i++) {
        Module *m=map->slot+i;
        if (m->opens || (m->flags&NODELETE)) keep|=1u<<i;
    }
    keep=closure(map,keep);
    for (int i=0;i<MAX_LIBS;i++) {
        Module *m=map->slot+i;
        if (!m->name || (keep&(1u<<i))) continue;
        for (size_t j=0;j<m->mapped;j+=4096) VmmUnmapPage(mm->root,m->base+j);
        mm->bytes-=m->mapped;
        releaseModule(m);
        memset(m,0,sizeof *m);
    }
}

static unsigned symbolHash(const char *name) {
    unsigned h=5381;
    while (*name) h=h*33+(unsigned char)*name++;
    return h;
}

static uintptr_t lookup(Symbols *s,uintptr_t base,const char *name) {
    if (!s) return 0;
    for (unsigned i=symbolHash(name)&s->mask;s->slots[i];i=(i+1)&s->mask) {
        EdosExport *e=s->list+s->slots[i]-1;
        if (!strcmp(e->name,name)) return base+e->rva;
    }
    return 0;
}

static int parse(const EdosDynamic *d,size_t bytes,size_t span,Symbols **out) {
    if (bytes<sizeof *d || d->magic!=EDOS_DYN_MAGIC || d->exports>16384 ||
        d->imports>65536 || bytes!=sizeof *d+d->exports*sizeof(EdosExport)+
        d->imports*sizeof(EdosImport)) return ENOEXEC;
    const EdosExport *e=(const void *)(d+1);
    for (unsigned i=0;i<d->exports;i++)
        if (!e[i].name[0] || !memchr(e[i].name,0,sizeof e[i].name) ||
            e[i].rva>=span) return ENOEXEC;
    if (d->exports) {
        for (Symbols *s=symbolList;s;s=s->next) {
            if (s->count==d->exports && !memcmp(s->list,e,d->exports*sizeof *e)) {
                s->refs++;
                *out=s;
                return 0;
            }
        }
        unsigned capacity=2;
        while (capacity<2*d->exports) capacity*=2;
        Symbols *s=HeapTryAlloc(sizeof *s+d->exports*sizeof *e+capacity*sizeof(unsigned));
        if (!s) return ENOMEM;
        s->mask=capacity-1;
        s->refs=1;
        memcpy(s->list,e,d->exports*sizeof *e);
        s->slots=(unsigned *)(s->list+d->exports);
        memset(s->slots,0,capacity*sizeof(unsigned));
        for (unsigned j=0;j<d->exports;j++) {
            unsigned i=symbolHash(e[j].name)&s->mask;
            while (s->slots[i]) {
                if (!strcmp(e[s->slots[i]-1].name,e[j].name)) { free(s); return ENOEXEC; }
                i=(i+1)&s->mask;
            }
            s->slots[i]=j+1;
        }
        s->count=d->exports;
        s->next=symbolList;
        symbolList=s;
        *out=s;
    }
    return 0;
}

static int load(AddressSpace *,const char *,int,unsigned *);

static int bindImage(AddressSpace *mm,const EdosDynamic *d,void *image,size_t bytes,
                     uintptr_t base,unsigned *deps) {
    const EdosImport *r=(const void *)((const EdosExport *)(d+1)+d->exports);
    for (unsigned i=0;i<d->imports;i++,r++) {
        unsigned width=r->type==EDOS_IMPORT_ADDR64 ? 8 : 4;
        if ((width==4 && r->type!=EDOS_IMPORT_PC32) || r->site>bytes ||
            width>bytes-r->site || !memchr(r->library,0,sizeof r->library) ||
            !memchr(r->name,0,sizeof r->name) || !r->name[0] ||
            strpbrk(r->library,"/:\\") || !strcmp(r->library,".") ||
            !strcmp(r->library,"..")) return ENOEXEC;
        unsigned index;
        int err=load(mm,r->library,0,&index);
        if (err) return err;
        *deps|=1u<<index;
        Module *m=&mm->modules->slot[index];
        uintptr_t value=lookup(m->symbols,m->base,r->name);
        if (!value) return ENOEXEC;
        value+=(uintptr_t)r->addend;
        if (width==4) {
            value-=base+r->site;
            if ((uintptr_t)(int64_t)(int32_t)value!=value) return ENOEXEC;
        }
        memcpy((char *)image+r->site,&value,width);
    }
    return 0;
}

static uintptr_t reserve(LinkMap *map,size_t size) {
    uintptr_t base=LIB_LOW;
    for (;;) {
        if (size>LIB_HIGH-base) return 0;
        unsigned i;
        for (i=0;i<MAX_LIBS;i++) {
            Module *m=&map->slot[i];
            if (base<m->base+m->size && m->base<base+size) {
                base=m->base+m->size;
                break;
            }
        }
        if (i==MAX_LIBS) return base;
    }
}

static int mapLibrary(AddressSpace *mm,Module *m,const EdosExecHeader *h,size_t bytes) {
    unsigned required=EDOS_FLAG_DYNAMIC|EDOS_FLAG_LIBRARY|EDOS_FLAG_SPLIT|EDOS_FLAG_PIE;
    if (h->magic!=EDOS_MAGIC || h->version!=EDOS_VERSION ||
        (h->flags&required)!=required || (h->flags&~(required|EDOS_FLAG_NEEDS_FPU)) ||
        !h->reserved || h->reserved%4096 || h->reserved>h->file_size ||
        h->file_size>h->mem_size || h->mem_size>EDOS_MAX_IMAGE ||
        h->reloc_offset!=sizeof *h+h->file_size ||
        h->reloc_offset+8ull*h->reloc_count>bytes) return ENOEXEC;
    size_t end=h->reloc_offset+8ull*h->reloc_count;
    const EdosDynamic *d=(const void *)((const char *)h+end);
    int err=parse(d,bytes-end,h->mem_size,&m->symbols);
    if (err) return err;
    m->size=PAGE_ROUND(h->mem_size);
    m->base=reserve(mm->modules,m->size);
    if (!m->base) return ENOMEM;
    uint8_t *image=VmmAllocate(m->size);
    if (!image) return ENOMEM;
    memcpy(image,h+1,h->file_size);
    uint64_t next=0;
    for (unsigned i=0;i<h->reloc_count;i++) {
        uint64_t site,value;
        memcpy(&site,(const char *)h+h->reloc_offset+8ull*i,8);
        if (site<next || site>h->file_size-8) { err=ENOEXEC; goto out; }
        next=site+8;
        memcpy(&value,image+site,8);
        value+=m->base-h->preferred_base;
        memcpy(image+site,&value,8);
    }
    err=bindImage(mm,d,image,h->file_size,m->base,&m->deps);
    if (err) goto out;
    // Share the initialized template for small libraries as well as text.
    // Limit retained backing pages for large, mostly writable modules.
    size_t cached=m->size-h->reserved <= 16*4096 ? m->size : h->reserved;
    m->code=retainCode(image,cached/4096);
    if (!m->code) { err=ENOMEM; goto out; }
    while (m->mapped<m->size) {
        size_t off=m->mapped;
        int ok=off<cached
            ? VmmMapLibrary(mm->root,m->base+off,m->code->frames[off/4096],off>=h->reserved)
            : VmmPrivate(mm->root,m->base+off,image+off,VM_USER|VM_WRITE|VM_NX);
        if (!ok) { err=ENOMEM; break; }
        m->mapped+=4096;
        mm->bytes+=4096;
    }
out:
    VmmFree(image);
    return err;
}

static int load(AddressSpace *mm,const char *name,int noLoad,unsigned *index) {
    if (!*name) return EINVAL;
    LinkMap *map=mm->modules;
    char path[256];
    if (strpbrk(name,"/:\\")) {
        if (!FsResolvePath(name,path)) return ENOENT;
    } else if (snprintf(path,sizeof path,"C:/usr/lib64/%s",name)>=(int)sizeof path)
        return ENAMETOOLONG;
    int slot=-1;
    for (int i=0;i<MAX_LIBS;i++) {
        Module *m=map->slot+i;
        if (!m->name) { if (slot<0) slot=i; continue; }
        if (!strcasecmp(m->name->text,path)) {
            if (m->loading) return ELOOP;
            *index=i;
            return 0;
        }
    }
    if (noLoad) return ENOENT;
    if (slot<0) return ENOMEM;
    FsDirEntry f;
    int err=FsAccess(path,4,0);
    if (err) return err;
    if (!FsFindPath((const CHAR8 *)path,&f) || f.IsDirectory) return ENOENT;
    if (f.FileSize<sizeof(EdosExecHeader) || f.FileSize>EDOS_MAX_IMAGE) return ENOEXEC;
    void *raw=HeapTryAlloc(f.FileSize);
    if (!raw) return ENOMEM;
    Module *m=map->slot+slot;
    m->name=HeapTryAlloc(sizeof *m->name);
    if (!m->name) { free(raw); return ENOMEM; }
    m->name->refs=1;
    strcpy(m->name->text,path);
    m->loading=1;
    err=FsReadFile(&f,raw,f.FileSize)==f.FileSize ? mapLibrary(mm,m,raw,f.FileSize) : EIO;
    free(raw);
    m->loading=0;
    *index=slot;
    return err;
}

int LinkStartup(AddressSpace *mm,void *image,size_t initialized,const void *table,size_t bytes) {
    LinkMap *map=registry(mm);
    if (!map) return 0;
    int err=parse(table,bytes,initialized,&map->main);
    if (!err) err=bindImage(mm,table,image,initialized,USER_IMAGE,&map->startup);
    if (err) FsSerialPrintf("EDOS: startup link failed (%d)\\n",err);
    return !err;
}

intptr_t LinkOpen(AddressSpace *mm,const char *name,unsigned flags) {
    if (flags&~(LAZY|NOW|NOLOAD|GLOBAL|NODELETE)) return -EINVAL;
    if (!name) return GLOBAL_HANDLE;
    if (mm->linking) return -EBUSY;
    LinkMap *map=registry(mm);
    if (!map) return -ENOMEM;
    mm->linking=1;
    unsigned index=0;
    int err=load(mm,name,flags&NOLOAD,&index);
    Module *m=map->slot+index;
    if (!err && m->opens==UINT32_MAX) err=ENOMEM;
    if (!err) {
        m->opens++;
        m->flags|=flags;
    } else collect(mm);
    mm->linking=0;
    return err ? -(intptr_t)err : (intptr_t)m->base;
}

intptr_t LinkSymbol(AddressSpace *mm,uintptr_t handle,const char *name) {
    if (mm->linking) return -EBUSY;
    LinkMap *map=mm->modules;
    if (!map) return handle>GLOBAL_HANDLE ? -EINVAL : -ENOENT;
    unsigned mask=0;
    if (handle<=GLOBAL_HANDLE) {
        uintptr_t address=lookup(map->main,USER_IMAGE,name);
        if (address) return address;
        mask=map->startup;
        for (unsigned i=0;i<MAX_LIBS;i++)
            if (map->slot[i].flags&GLOBAL) mask|=1u<<i;
    } else {
        for (unsigned i=0;i<MAX_LIBS;i++) {
            Module *m=map->slot+i;
            if (m->base!=handle || !m->opens) continue;
            uintptr_t address=lookup(m->symbols,m->base,name);
            if (address) return address;
            mask=m->deps;
            if (!mask) return -ENOENT;
            break;
        }
        if (!mask) return -EINVAL;
    }
    mask=closure(map,mask);
    for (unsigned i=0;i<MAX_LIBS;i++) if (mask&(1u<<i)) {
        Module *m=map->slot+i;
        uintptr_t address=lookup(m->symbols,m->base,name);
        if (address) return address;
    }
    return -ENOENT;
}

int LinkClose(AddressSpace *mm,uintptr_t handle) {
    if (mm->linking) return EBUSY;
    if (handle==GLOBAL_HANDLE) return 0;
    LinkMap *map=mm->modules;
    if (map) for (unsigned i=0;i<MAX_LIBS;i++) {
        Module *m=map->slot+i;
        if (m->base==handle && m->opens) {
            m->opens--;
            collect(mm);
            return 0;
        }
    }
    return EINVAL;
}
