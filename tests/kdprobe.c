// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <driver.h>
#include <os_api.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("KD FAIL line %d errno %d\n",__LINE__,errno); return 1; } } while (0)

static int manage(int action,const char *path) {
    if (efi64dos_syscall(SYS_DRIVER,action,(uintptr_t)path,0)<0)
        return efi64dos_syscall(SYS_ERROR,0,0,0);
    return 0;
}

int main(void) {
    struct stat st;
    CHECK(!stat("/dev/kdtest",&st) && S_ISCHR(st.st_mode));
    CHECK(manage(EDOS_DRIVER_LOAD,"/kdtest.kd")==EEXIST);
    CHECK(manage(EDOS_DRIVER_LOAD,"/bad.kd")==ENOEXEC);
    CHECK(manage(EDOS_DRIVER_LOAD,"/second.kd")==EEXIST);
    CHECK(manage(EDOS_DRIVER_UNLOAD,"second")==ENOENT);
    int fd=open("/dev/kdtest",O_RDWR),value=0;
    CHECK(fd>=0 && manage(EDOS_DRIVER_UNLOAD,"kdtest")==EBUSY);
    int other=dup(fd);
    CHECK(other>=0 && !close(fd));
    CHECK(!ioctl(other,_IOR('K',1,int),&value) && value==1);
    CHECK(ioctl(other,_IOR('K',1,int),NULL)==-1 && errno==EFAULT);
    CHECK(ioctl(other,_IO('K',2))==-1 && errno==ENOTTY);
    struct pollfd p={other,POLLIN|POLLOUT,0};
    CHECK(poll(&p,1,0)==1 && p.revents==p.events);
    CHECK(write(other,"kd",2)==2 && lseek(other,1,SEEK_SET)==1);
    char c;
    CHECK(read(other,&c,1)==1 && c=='d');
    CHECK(lseek(other,8192,SEEK_SET)==8192 && write(other,"x",1)<0 && errno==ENOSPC);
    char *map=mmap(NULL,8192,PROT_READ|PROT_WRITE,MAP_SHARED,other,0);
    CHECK(map!=MAP_FAILED && map[0]=='k');
    map[4096]='X';
    CHECK(lseek(other,4096,SEEK_SET)==4096 && read(other,&c,1)==1 && c=='X');
    CHECK(!close(other) && !munmap(map,4096));
    CHECK(manage(EDOS_DRIVER_UNLOAD,"kdtest")==EBUSY);
    int status;
    pid_t pid=fork();
    CHECK(pid>=0);
    if (!pid) {
        if (setgid(123) || setuid(123)) _exit(1);
        _exit(manage(EDOS_DRIVER_UNLOAD,"kdtest")!=EPERM);
    }
    CHECK(waitpid(pid,&status,0)==pid && !status);
    CHECK(!munmap(map+4096,4096));
    fd=open("/dev/kdtest",O_RDONLY);
    CHECK(fd>=0 && !ioctl(fd,_IOR('K',1,int),&value) && value==1 && !close(fd));
    puts("KD PASS");
    return 0;
}
