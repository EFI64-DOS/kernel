// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#define EDOS_KERNEL_DRIVER_HOST
#include <driver.h>
#include "kdriver.h"
#include "dev.h"
#include "edos.h"
#include "fs.h"
#include "heap.h"
#include "vmm.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <poll.h>

enum { MODULES=16, NODES=64, MAX_IMAGE=4<<20, MAX_PAGES=16<<20 };
typedef struct {
    char name[56];
    void *image;
    int (*entry)(const edos_driver_api_t *,int);
    edos_driver_api_t api;
    struct { void *base; size_t size; } buffers[16];
    unsigned count,bytes,opens;
    int state;
} Module;
typedef struct {
    Module *owner;
    char name[56];
    edos_dev_ops_t ops;
    void *priv;
} Node;

static Module modules[MODULES];
static Node nodes[NODES];

static int validName(const char *s) {
    if (!s || !*s || *s=='.') return 0;
    for (unsigned i=0;s[i];i++) {
        unsigned char c=s[i];
        if (i>=55 || !((c>='a' && c<='z') || (c>='A' && c<='Z') ||
            (c>='0' && c<='9') || c=='_' || c=='-' || c=='.')) return 0;
    }
    return 1;
}

int DriverLookup(const char *name) {
    for (int i=0;i<NODES;i++)
        if (nodes[i].owner && !strcasecmp(name,nodes[i].name)) return DEV_DRIVER+i;
    return DEV_MISSING;
}

unsigned DriverList(char *out,unsigned n,unsigned cap) {
    for (int i=0;i<NODES && n<cap;i++)
        if (nodes[i].owner) strcpy(out+256*n++,nodes[i].name);
    return n;
}

static int registerNode(void *owner,const char *name,const edos_dev_ops_t *ops,void *priv) {
    Module *m=owner;
    if (name && !strncasecmp(name,"/dev/",5)) name+=5;
    if (m->state!=EDOS_DRIVER_LOAD || !ops || !validName(name)) return -EINVAL;
    char path[72];
    snprintf(path,sizeof path,"C:/dev/%s",name);
    if (DevLookup(path)!=DEV_MISSING || !strncasecmp(name,"tty",3) ||
        !strncasecmp(name,"fb",2)) return -EEXIST;
    for (int i=0;i<NODES;i++) {
        Node *d=nodes+i;
        if (d->owner) continue;
        strcpy(d->name,name);
        d->priv=priv;
        d->ops=*ops;
        d->owner=m;
        return 0;
    }
    return -ENOSPC;
}

static int unregisterNode(void *owner,const char *name) {
    Module *m=owner;
    if (!m->state || m->opens) return -EBUSY;
    if (name && !strncasecmp(name,"/dev/",5)) name+=5;
    if (!validName(name)) return -EINVAL;
    int id=DriverLookup(name);
    if (id==DEV_MISSING) return -ENOENT;
    Node *d=&nodes[id-DEV_DRIVER];
    if (d->owner!=m) return -EPERM;
    memset(d,0,sizeof *d);
    return 0;
}

static void *allocPages(void *owner,size_t size) {
    Module *m=owner;
    if (m->state!=EDOS_DRIVER_LOAD || !size || size>MAX_PAGES-m->bytes || m->count==16)
        return NULL;
    size=PAGE_ROUND(size);
    void *p=VmmAllocate(size);
    if (p) {
        m->buffers[m->count].base=p;
        m->buffers[m->count++].size=size;
        m->bytes+=size;
    }
    return p;
}

static void release(Module *m) {
    for (int i=0;i<NODES;i++)
        if (nodes[i].owner==m) memset(nodes+i,0,sizeof nodes[i]);
    while (m->count) VmmFree(m->buffers[--m->count].base);
    if (m->image) VmmFree(m->image);
    memset(m,0,sizeof *m);
}

// Read exactly the self-contained EDOS driver layout. Never accept user
// startup, shared libraries, imports or a relocation outside the payload.
static int loadImage(Module *m,FILE *file) {
    EdosExecHeader h;
    if (fread(&h,1,sizeof h,file)!=sizeof h || h.magic!=EDOS_MAGIC ||
        h.version!=EDOS_VERSION || h.flags!=(EDOS_FLAG_DRIVER|EDOS_FLAG_PIE|EDOS_FLAG_SPLIT) ||
        h.preferred_base || h.stack_size || h.entry_offset>=h.reserved || (h.reserved&4095) ||
        h.reserved>h.file_size || h.file_size>h.mem_size || h.mem_size>MAX_IMAGE ||
        h.reloc_offset!=sizeof h+h.file_size || h.reloc_count>h.file_size/8)
        return ENOEXEC;
    unsigned char *image=m->image=VmmAllocate(h.mem_size);
    if (!image) return ENOMEM;
    if (fread(image,1,h.file_size,file)!=h.file_size) return ENOEXEC;
    uint64_t next=0;
    for (unsigned i=0;i<h.reloc_count;i++) {
        uint64_t site,value;
        if (fread(&site,1,8,file)!=8 || site<next || site>h.file_size-8) return ENOEXEC;
        memcpy(&value,image+site,8);
        if (value>h.mem_size) return ENOEXEC;
        value+=(uintptr_t)image;
        memcpy(image+site,&value,8);
        next=site+8;
    }
    if (fgetc(file)!=EOF || ferror(file)) return ENOEXEC;
    m->entry=(void *)(image+h.entry_offset);
    return 0;
}

int DriverManage(int action,const char *path) {
    if (action!=EDOS_DRIVER_LOAD && action!=EDOS_DRIVER_UNLOAD) return EINVAL;
    const char *leaf=path;
    for (const char *s=path;*s;s++) if (*s=='/' || *s=='\\' || *s==':') leaf=s+1;
    size_t n=strlen(leaf);
    if (n>3 && !strcasecmp(leaf+n-3,".kd")) n-=3;
    else if (action==EDOS_DRIVER_LOAD) return ENOEXEC;
    char name[56];
    if (n>=sizeof name) return ENAMETOOLONG;
    memcpy(name,leaf,n);
    name[n]=0;
    if (!validName(name)) return EINVAL;
    Module *slot=NULL;
    for (int i=0;i<MODULES;i++) {
        Module *m=modules+i;
        if (!m->name[0]) { slot=m; continue; }
        if (strcasecmp(name,m->name)) continue;
        if (action==EDOS_DRIVER_LOAD) return EEXIST;
        if (m->state || m->opens) return EBUSY;
        m->state=EDOS_DRIVER_UNLOAD;
        // Unload is a final notification. Remove any remaining owned nodes.
        m->entry(&m->api,EDOS_DRIVER_UNLOAD);
        release(m);
        FsSerialPrintf("Unloaded %s.kd\n",name);
        return 0;
    }
    if (action==EDOS_DRIVER_UNLOAD) return ENOENT;
    if (!slot) return ENOSPC;
    strcpy(slot->name,name);
    slot->state=EDOS_DRIVER_LOAD;
    FILE *file=fopen(path,"rb");
    int err=file ? loadImage(slot,file) : (errno ? errno : ENOENT);
    if (file) fclose(file);
    if (!err) {
        slot->api=(edos_driver_api_t){EDOS_DRIVER_ABI,slot,registerNode,unregisterNode,allocPages};
        int rc=slot->entry(&slot->api,EDOS_DRIVER_LOAD);
        if (rc) err=rc<0 && rc>=-4095 ? -rc : EIO;
    }
    if (err) release(slot);
    else {
        slot->state=0;
        FsSerialPrintf("Loaded %s.kd\n",name);
    }
    return err;
}

int DriverOpen(int node,int flags) {
    Node *d=&nodes[node-DEV_DRIVER];
    if (!d->owner || d->owner->state) return ENODEV;
    d->owner->opens++;
    int rc=d->ops.open ? d->ops.open(d->priv,flags) : 0;
    if (rc) d->owner->opens--;
    return rc<0 && rc>=-4095 ? -rc : rc ? EIO : 0;
}

int DriverClose(int node) {
    Node *d=&nodes[node-DEV_DRIVER];
    int rc=d->ops.close ? d->ops.close(d->priv) : 0;
    d->owner->opens--;
    return rc<0 && rc>=-4095 ? -rc : rc ? EIO : 0;
}

intptr_t DriverIO(int node,int writing,void *buf,size_t len,size_t offset) {
    Node *d=&nodes[node-DEV_DRIVER];
    if (writing && d->ops.write) return d->ops.write(d->priv,buf,len,offset);
    if (!writing && d->ops.read) return d->ops.read(d->priv,buf,len,offset);
    return -ENOTSUP;
}

int DriverPoll(int node,int events) {
    Node *d=&nodes[node-DEV_DRIVER];
    if (d->ops.poll) {
        int rc=d->ops.poll(d->priv,events);
        return rc<0 ? POLLERR : rc;
    }
    return events & ((d->ops.read ? POLLIN|POLLRDNORM : 0) |
                     (d->ops.write ? POLLOUT|POLLWRNORM : 0));
}

long DriverIoctl(uint64_t root,int node,unsigned request,uintptr_t arg) {
    Node *d=&nodes[node-DEV_DRIVER];
    if (!d->ops.ioctl) return -ENOTTY;
    unsigned dir=request>>30, size=(request>>16)&0x3fff;
    if ((!dir)!=(!size)) return -EINVAL;
    if (!size) return d->ops.ioctl(d->priv,request,NULL);
    if (!VmmUserRange(root,arg,size,dir&2)) return -EFAULT;
    void *buf=HeapTryAlloc(size);
    if (!buf) return -ENOMEM;
    if (dir&1) memcpy(buf,(void *)arg,size);
    else memset(buf,0,size);
    long rc=d->ops.ioctl(d->priv,request,buf);
    if (rc>=0 && (dir&2)) memcpy((void *)arg,buf,size);
    free(buf);
    return rc;
}

void *DriverMap(int node,size_t length,int prot,int64_t offset) {
    Node *d=&nodes[node-DEV_DRIVER];
    if (!d->ops.mmap) return NULL;
    uintptr_t ptr=(uintptr_t)d->ops.mmap(d->priv,length,prot,offset);
    if (!ptr || (ptr&4095)) return NULL;
    Module *m=d->owner;
    for (unsigned i=0;i<m->count;i++) {
        uintptr_t delta=ptr-(uintptr_t)m->buffers[i].base;
        size_t size=m->buffers[i].size;
        if (delta<size && length<=size-delta) return (void *)ptr;
    }
    return NULL;
}
