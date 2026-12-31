// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "dev.h"
#include "kdriver.h"
#include "vmm.h"
#include <linux/fb.h>
#include <drm/drm.h>
#include "fs.h"
#include "tty.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#ifdef EDOS_NTFS
#include "ntfs_volume.h"
_Static_assert(DEV_FUSE<DEV_NTFS && DEV_NTFS+NTFS_SLOTS<=DEV_DRIVER,"device range");
#endif
static const char *const names[]={"null","zero","random","urandom","tty"};

int DevLookup(const char *path) {
    char full[256];
    if (!FsResolvePath(path,full)) return DEV_NONE;
    if (!strcasecmp(full,"C:/mnt")) return MNT_DIR;
    if (!strcasecmp(full,"C:/dev")) return DEV_DIR;
    if (strncasecmp(full,"C:/dev/",7)) return DEV_NONE;
    const char *s=full+7;
#ifdef EDOS_FUSE
    if (!strcasecmp(s,"fuse")) return DEV_FUSE;
#endif
#ifdef EDOS_NTFS
    if (!strncasecmp(s,"ntfs",4)) {
        char name[16];
        for (unsigned i=0;i<NTFS_SLOTS;i++) if (NtfsSize(i)) {
            snprintf(name,sizeof name,"ntfs%u",i);
            if (!strcasecmp(name,s)) return DEV_NTFS+i;
        }
    }
#endif
    if (!strcmp(s,"ptmx")) return DEV_PTMX;
    if (!strcmp(s,"pts")) return PTS_DIR;
    if (!strncmp(s,"pts/",4)) return PtyLookup(s+4,NULL)?DEV_PTS:DEV_MISSING;
    if (!strcasecmp(s,"dri")) return DRI_DIR;
    if (ConsoleHasFramebuffer()) {
        if (!strcasecmp(s,"fb0")) return DEV_FB;
        if (!strcasecmp(s,"dri/card0")) return DEV_CARD;
    }
    for (int i=0;i<4;i++)
        if (!strcasecmp(s,names[i])) return DEV_NULL+i;
    if (!strcasecmp(s,"tty")) return TtyCurrent()+1;
    if (!strncasecmp(s,"tty",3) && s[3]>='1' && s[3]<='9') {
        unsigned num=s[3]-'0';
        if (!s[4]) return num;
        if (s[4]>='0' && s[4]<='9' && !s[5]) {
            num=num*10+s[4]-'0';
            if (num<=TTY_COUNT || num==TtyCurrent()+1) return num;
        }
    }
    return DriverLookup(s);
}

int DevList(int node,char *out,unsigned capacity) {
    unsigned n=0;
    if (node==PTS_DIR) return PtyList(out,capacity);
    if (node==MNT_DIR) {
        for (unsigned i=3;i<FsDriveCount() && i<26 && n<capacity;i++)
            if (FsPresent(i)) snprintf(out+256*n++,256,"%c",'A'+i);
    } else if (node==DRI_DIR) {
        if (ConsoleHasFramebuffer() && capacity) strcpy(out+256*n++,"card0");
    } else if (node==DEV_DIR) {
#ifdef EDOS_FUSE
        if (n<capacity) strcpy(out+256*n++,"fuse");
#endif
#ifdef EDOS_NTFS
        for (unsigned i=0;i<NTFS_SLOTS && n<capacity;i++)
            if (NtfsSize(i)) snprintf(out+256*n++,256,"ntfs%u",i);
#endif
        if (n<capacity) strcpy(out+256*n++,"ptmx");
        if (n<capacity) strcpy(out+256*n++,"pts");
        if (n<capacity) strcpy(out+256*n++,"dri");
        if (ConsoleHasFramebuffer() && n<capacity) strcpy(out+256*n++,"fb0");
        for (unsigned i=0;i<sizeof names/sizeof *names && n<capacity;i++)
            strcpy(out+256*n++,names[i]);
        for (unsigned i=1;i<=TTY_COUNT && n<capacity;i++)
            snprintf(out+256*n++,256,"tty%u",i);
        n=DriverList(out,n,capacity);
    } else {
        errno=node==DEV_MISSING ? ENOENT : ENOTDIR;
        return -1;
    }
    return n;
}

int DevStat(int node,struct stat *st) {
    if (!node || node==DEV_MISSING) { errno=ENOENT; return -1; }
    memset(st,0,sizeof *st);
    st->st_ino=node;
    st->st_nlink=1;
#ifdef EDOS_NTFS
    if (NtfsNode(node)) {
        st->st_mode=S_IFCHR|0600;
        st->st_rdev=node;
        return 0;
    }
#endif
    if (node==DEV_DIR || node==MNT_DIR || node==DRI_DIR || node==PTS_DIR) st->st_mode=S_IFDIR|0555;
    else {
        st->st_mode=S_IFCHR|0666;
        st->st_rdev=node==DEV_FUSE ? (10<<8)|229 : node;
    }
    return 0;
}

// The display belongs to the calling virtual terminal. No hardware addresses
// or kernel pointers are returned, even for a read-only query.
_Static_assert(sizeof(struct fb_var_screeninfo)==160 && sizeof(struct fb_fix_screeninfo)==80,"fb ABI");
_Static_assert(sizeof(struct drm_version)==64,"DRM version ABI");

static int versionString(uint64_t root, char *dst, size_t *capacity, const char *text) {
    size_t len=strlen(text), n=*capacity<len ? *capacity : len;
    *capacity=len;
    if (dst && n) {
        if (!VmmUserRange(root,(uintptr_t)dst,n,1)) return EFAULT;
        memcpy(dst,text,n);
    }
    return 0;
}

int DevIoctl(uint64_t root, const OsFramebuffer *fb, int node, unsigned request, uintptr_t arg) {
    if (node<0) return EBADF;
    if (node!=DEV_FB && node!=DEV_CARD) return ENOTTY;
    if (!fb->pixels) return ENODEV;
    switch (request) {
    case FBIOGET_FSCREENINFO: {
        struct fb_fix_screeninfo info;
        if (!VmmUserRange(root,arg,sizeof info,1)) return EFAULT;
        memset(&info,0,sizeof info);
        strcpy(info.id,"efi64dos");
        info.type=FB_TYPE_PACKED_PIXELS;
        info.visual=FB_VISUAL_TRUECOLOR;
        info.line_length=fb->stride*4;
        info.smem_len=info.line_length*fb->height;
        memcpy((void *)arg,&info,sizeof info);
        return 0;
    }
    case FBIOGET_VSCREENINFO: {
        struct fb_var_screeninfo info={
            .xres=fb->width,.yres=fb->height,.xres_virtual=fb->width,.yres_virtual=fb->height,
            .bits_per_pixel=32,.width=UINT32_MAX,.height=UINT32_MAX,
            .red={fb->redFirst?0:16,8,0},.green={8,8,0},.blue={fb->redFirst?16:0,8,0}
        };
        if (!VmmUserRange(root,arg,sizeof info,1)) return EFAULT;
        memcpy((void *)arg,&info,sizeof info);
        return 0;
    }
    case DRM_IOCTL_VERSION: {
        if (node!=DEV_CARD) return ENOTTY;
        struct drm_version v;
        if (!VmmUserRange(root,arg,sizeof v,1)) return EFAULT;
        memcpy(&v,(void *)arg,sizeof v);
        v.version_major=1;
        v.version_minor=v.version_patchlevel=0;
        if (versionString(root,v.name,&v.name_len,"efi64dos") ||
            versionString(root,v.date,&v.date_len,"") ||
            versionString(root,v.desc,&v.desc_len,"EFI64-DOS linear framebuffer")) return EFAULT;
        memcpy((void *)arg,&v,sizeof v);
        return 0;
    }
    case DRM_IOCTL_GET_CAP: {
        if (node!=DEV_CARD) return ENOTTY;
        struct drm_get_cap cap;
        if (!VmmUserRange(root,arg,sizeof cap,1)) return EFAULT;
        memcpy(&cap,(void *)arg,sizeof cap);
        if (cap.capability!=DRM_CAP_DUMB_BUFFER) return EINVAL;
        cap.value=0;
        memcpy((void *)arg,&cap,sizeof cap);
        return 0;
    }
    default: return ENOTTY;
    }
}
