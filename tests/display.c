// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <drm/drm.h>
#include <linux/fb.h>
#include <errno.h>
#include <fcntl.h>
#include <os_api.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d errno %d\n",__LINE__,errno); return 1; } } while (0)

static int listed(const char *path,const char *name) {
    static char slots[32][256];
    int n=efi64dos_syscall(SYS_LIST_NAMES,(uintptr_t)path,(uintptr_t)slots,32);
    for (int i=0;i<n;i++) if (!strcmp(slots[i],name)) return 1;
    return 0;
}

int main(void) {
    struct stat st;
    CHECK(listed("/dev","fb0") && listed("/dev","dri") && listed("/dev/dri","card0"));
    CHECK(!stat("/dev/dri",&st) && S_ISDIR(st.st_mode));
    CHECK(open("/dev/fb1",O_RDONLY)==-1 && errno==ENOENT);
    CHECK(open("/dev/dri/card1",O_RDONLY)==-1 && errno==ENOENT);
    int fd=open("/dev/fb0",O_RDWR), card=open("/dev/dri/card0",O_RDWR);
    CHECK(fd>=0 && card>=0);
    CHECK(!fstat(fd,&st) && S_ISCHR(st.st_mode) && !isatty(fd));
    CHECK(!fstat(card,&st) && S_ISCHR(st.st_mode) && !isatty(card));
    struct drm_version v={0};
    CHECK(!ioctl(card,DRM_IOCTL_VERSION,&v) && v.name_len==8);
    char name[9]={0};
    v.name=name;
    CHECK(!ioctl(card,DRM_IOCTL_VERSION,&v) && !strcmp(name,"efi64dos"));
    struct drm_get_cap cap={DRM_CAP_DUMB_BUFFER,1};
    CHECK(!ioctl(card,DRM_IOCTL_GET_CAP,&cap) && !cap.value);
    CHECK(ioctl(fd,DRM_IOCTL_VERSION,&v)==-1 && errno==ENOTTY);
    CHECK(ioctl(fd,FBIOGET_FSCREENINFO,NULL)==-1 && errno==EFAULT);
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    CHECK(!ioctl(fd,FBIOGET_FSCREENINFO,&fix) && !ioctl(fd,FBIOGET_VSCREENINFO,&var));
    CHECK(var.xres && var.yres && var.bits_per_pixel==32 && fix.line_length>=var.xres*4);
    CHECK(fix.smem_len==fix.line_length*var.yres && !fix.smem_start && !fix.mmio_start);
    CHECK(!ioctl(card,FBIOGET_VSCREENINFO,&var) && !close(card));
    printf("%s %ux%u pitch %u\n",name,var.xres,var.yres,fix.line_length);
    uint32_t *map=mmap(NULL,fix.smem_len,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    CHECK(map!=MAP_FAILED);
    uint32_t orig=map[0],pixel=orig^0xffffff,seen;
    int other=dup(fd);
    CHECK(write(fd,&pixel,4)==4 && map[0]==pixel && lseek(other,0,SEEK_CUR)==4);
    map[0]=orig;
    CHECK(!lseek(fd,0,SEEK_SET) && read(other,&seen,4)==4 && seen==orig);
    CHECK(lseek(fd,-1,SEEK_END)==fix.smem_len-1 && read(fd,&seen,4)==1 && !read(fd,&seen,4));
    CHECK(!close(other) && !close(fd) && map[0]==orig);
    int status;
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        map[0]=pixel;
        _exit(munmap(map,fix.smem_len)!=0);
    }
    CHECK(waitpid(child,&status,0)==child && !status && map[0]==pixel);
    map[0]=orig;
    CHECK(!munmap(map,fix.smem_len));
    fd=open("/dev/fb0",O_RDONLY);
    CHECK(mmap(NULL,4096,PROT_WRITE,MAP_SHARED,fd,0)==MAP_FAILED && errno==EACCES);
    CHECK(mmap(NULL,4096,PROT_READ,MAP_SHARED,fd,fix.smem_len)==MAP_FAILED);
    map=mmap(NULL,4096,PROT_READ,MAP_SHARED,fd,4096);
    CHECK(map!=MAP_FAILED);
    CHECK(mprotect(map,4096,PROT_WRITE)==-1 && errno==EACCES);
    CHECK(mprotect(map,4096,PROT_EXEC)==-1 && errno==EACCES);
    CHECK(!munmap(map,4096) && !close(fd));
    puts("DISPLAY PASS");
    return 0;
}
