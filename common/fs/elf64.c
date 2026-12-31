// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "user.h"
#include "elf64.h"
#include "edos.h"
#include "heap.h"
#include "fs.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t ident[16];
    uint16_t type,machine;
    uint32_t version;
    uint64_t entry,phoff,shoff;
    uint32_t flags;
    uint16_t ehsize,phentsize,phnum,shentsize,shnum,shstrndx;
} ElfHeader;
typedef struct {
    uint32_t type,flags;
    uint64_t offset,vaddr,paddr,filesz,memsz,align;
} ProgramHeader;
_Static_assert(sizeof(ElfHeader)==64 && sizeof(ProgramHeader)==56,"ELF64 layout");
enum { ET_EXEC=2,ET_DYN=3,PT_LOAD=1,PT_DYNAMIC=2,PT_INTERP=3,PT_GNU_STACK=0x6474e551,
       PF_X=1,PF_W=2 };

static int within(uint64_t pos,uint64_t length,uint64_t limit) {
    return pos<=limit && length<=limit-pos;
}

// Resolve only explicit-addend relative relocations. Read the table from
// the immutable file so a relocation cannot alter a subsequent record.
static int relocate(const uint8_t *file,const ProgramHeader *ph,unsigned n,
                    const ProgramHeader *dyn,uint8_t *image,const uint8_t *perms,
                    uint64_t low,uint64_t span,uint64_t bias) {
    if (!dyn) return 1;
    uint64_t rela=0,size=0,ent=24;
    int terminated=0;
    for (uint64_t i=0;i+16<=dyn->filesz;i+=16) {
        uint64_t tag[2];
        memcpy(tag,file+dyn->offset+i,16);
        if (!tag[0]) { terminated=1; break; }
        switch (tag[0]) {
        case 1: case 17: case 22: case 23: case 36: return 0; // NEEDED, REL, TEXTREL, JMPREL, RELR
        case 7: rela=tag[1]; break;
        case 8: size=tag[1]; break;
        case 9: ent=tag[1]; break;
        }
    }
    if (!terminated || ent!=24 || size%24) return 0;
    if (!size) return 1;
    for (unsigned i=0;i<n;i++) {
        const ProgramHeader *p=ph+i;
        if (p->type!=PT_LOAD || rela<p->vaddr || !within(rela-p->vaddr,size,p->filesz)) continue;
        const uint8_t *records=file+p->offset+(rela-p->vaddr);
        for (size_t j=0;j<size;j+=24) {
            uint64_t r[3];
            memcpy(r,records+j,24);
            if (!r[1]) continue;
            if (r[1]!=8 || r[0]<low || !within(r[0]-low,8,span)) return 0;
            size_t site=r[0]-low;
            if (perms[site/4096]!='W' || perms[(site+7)/4096]!='W') return 0;
            uint64_t value=bias+r[2];
            memcpy(image+site,&value,8);
        }
        return 1;
    }
    return 0;
}

typedef struct {
    ElfStart start;
    uint8_t *image,*perms;
    size_t span,entry;
    const char *interpreter;
} ParsedElf;

static int parseElf(const uint8_t *file,size_t length,int loader,ParsedElf *out) {
    const uint64_t origin=loader?USER_BASE+(5ull<<29):USER_IMAGE;
    const uint64_t limit=loader?USER_BASE+(3ull<<30):USER_IMAGE+EDOS_MAX_IMAGE;
    int rc=-2;
    uint8_t *image=NULL,*perms=NULL;
    const ElfHeader *h=(void *)file;
    if (length<sizeof *h || memcmp(h->ident,"\177ELF\2\1\1",7) ||
        (h->ident[7]!=0 && h->ident[7]!=3) || h->machine!=62 || h->version!=1 ||
        (h->type!=ET_DYN && h->type!=ET_EXEC) || h->ehsize!=sizeof *h ||
        h->phentsize!=sizeof(ProgramHeader) || !h->phnum || h->phnum>256 ||
        h->phoff<sizeof *h || (h->phoff&7) ||
        !within(h->phoff,h->phnum*sizeof(ProgramHeader),length)) goto done;
    const ProgramHeader *ph=(void *)(file+h->phoff),*dyn=NULL;
    uint64_t low=UINT64_MAX,high=0,bias=h->type==ET_DYN?origin:0;
    int executable=0;
    ElfStart start={.phnum=h->phnum};
    for (int i=0;i<h->phnum;i++) {
        const ProgramHeader *p=ph+i;
        if (p->type==PT_INTERP) {
            if (loader || out->interpreter || p->filesz<2 || p->filesz>256 ||
                !within(p->offset,p->filesz,length)) goto done;
            const char *name=(const char *)file+p->offset;
            if (*name!='/' || name[p->filesz-1] || strlen(name)!=p->filesz-1) goto done;
            out->interpreter=name;
        }
        if (p->type==PT_GNU_STACK && (p->flags&PF_X)) goto done;
        if (p->type==PT_DYNAMIC) {
            if (dyn || !within(p->offset,p->filesz,length)) goto done;
            dyn=p;
        }
        if (p->type!=PT_LOAD) continue;
        if (p->filesz>p->memsz || !within(p->offset,p->filesz,length) ||
            (p->align && ((p->align&(p->align-1)) || (((p->vaddr-p->offset)|bias)&(p->align-1)))) ||
            ((p->vaddr^p->offset)&4095) || (p->flags&(PF_W|PF_X))==(PF_W|PF_X)) goto done;
        if (!p->memsz) continue;
        if (p->vaddr<origin-bias || !within(p->vaddr,p->memsz,limit-bias)) goto done;
        uint64_t page=p->vaddr&~4095ull;
        if (page<low) low=page;
        if (p->vaddr+p->memsz>high) high=p->vaddr+p->memsz;
        if (h->entry>=p->vaddr && h->entry-p->vaddr<p->filesz && (p->flags&PF_X)) executable=1;
        if (p->offset<=h->phoff && within(h->phoff-p->offset,h->phnum*sizeof *ph,p->filesz))
            start.phdr=bias+p->vaddr+h->phoff-p->offset;
    }
    if (!executable || !start.phdr || high<=low) goto done;
    start.base=bias+low;
    size_t span=high-low,pages=PAGE_ROUND(span)/4096;
    perms=HeapTryAlloc(pages);
    if (!perms) { rc=-3; goto done; }
    memset(perms,0,pages);
    for (unsigned i=0;i<h->phnum;i++) {
        const ProgramHeader *p=ph+i;
        if (p->type!=PT_LOAD || !p->memsz) continue;
        for (size_t j=(p->vaddr-low)/4096;j<PAGE_ROUND(p->vaddr-low+p->memsz)/4096;j++) {
            if (perms[j]) goto done;
            perms[j]=(p->flags&PF_X)?'X':(p->flags&PF_W)?'W':'R';
        }
    }
    image=VmmAllocate(span);
    if (!image) { rc=-3; goto done; }
    for (unsigned i=0;i<h->phnum;i++) {
        const ProgramHeader *p=ph+i;
        if (p->type==PT_LOAD && p->filesz)
            memcpy(image+(p->vaddr-low),file+p->offset,p->filesz);
    }
    if (!loader && !out->interpreter && !relocate(file,ph,h->phnum,dyn,image,perms,low,span,bias)) goto done;
    out->start=start;
    out->image=image;
    out->perms=perms;
    out->span=span;
    out->entry=h->entry-low;
    return 0;
done:
    VmmFree(image);
    free(perms);
    return rc;
}

static int readLoader(const char *name,ParsedElf *loader) {
    int err=FsAccess(name,1,0);
    if (err) { errno=err; return -1; }
    FsDirEntry item;
    if (!FsFindPath((const CHAR8 *)name,&item)) { errno=ENOENT; return -1; }
    if (item.IsDirectory || item.FileSize<sizeof(ElfHeader) || item.FileSize>(1u<<29)) return -2;
    uint8_t *bytes=HeapTryAlloc(item.FileSize);
    if (!bytes) return -3;
    int rc=FsReadFile(&item,bytes,item.FileSize)==item.FileSize?
        parseElf(bytes,item.FileSize,1,loader):-2;
    free(bytes);
    return rc;
}

int elf64_load(uint8_t *file,size_t length,char *const argv[],OsApi *api,const char *path) {
    ParsedElf main={0},loader={0};
    int rc=parseElf(file,length,0,&main);
    if (!rc && main.interpreter) rc=readLoader(main.interpreter,&loader);
    free(file);
    if (rc) {
        VmmFree(main.image);
        free(main.perms);
        return rc;
    }
    main.start.interpBase=loader.start.base;
    main.start.interpEntry=loader.start.base+loader.entry;
    main.start.interpImage=loader.image;
    main.start.interpPerms=loader.perms;
    main.start.interpSize=loader.span;
    // Both images are copied into the staged address space before user entry.
    rc=UserRunImage(main.image,main.span,main.perms,main.entry,1024*1024,NULL,0,
                    argv,api,path,&main.start);
    VmmFree(loader.image);
    free(loader.perms);
    return rc;
}
