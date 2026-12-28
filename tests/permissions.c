// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Run as root on a disposable EFS disk.
#include "os_api.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define CHECK(e) do { if (!(e)) { printf("FAIL line %d errno %d\n",__LINE__,errno); return 1; } } while (0)

int main(void) {
    const char *file="/tmp/perm-test";
    struct stat st;
    CHECK(getuid()==0 && geteuid()==0);
    int fd=open(file,O_CREAT|O_EXCL|O_WRONLY,0600);
    CHECK(fd>=0 && write(fd,"hello",5)==5 && !close(fd));
    CHECK(!stat(file,&st) && (st.st_mode&0777)==0600);
    CHECK(!chown(file,120,121) && !chmod(file,0640));
    CHECK(!stat(file,&st) && st.st_uid==120 && st.st_gid==121 && (st.st_mode&0777)==0640);
    for (int i=0;i<3;i++) {
        int status;
        pid_t child=fork();
        CHECK(child>=0);
        if (!child) {
            unsigned uid=i ? 123 : 120, gid=i==1 ? 121 : 125;
            CHECK(!setgid(gid) && !setuid(uid));
            CHECK(getuid()==uid && geteuid()==uid && getgid()==gid && getegid()==gid);
            CHECK(efi64dos_syscall(SYS_REBOOT,0,0,0)<0);
            CHECK(efi64dos_syscall(SYS_ERROR,0,0,0)==EPERM);
            CHECK(setuid(0)<0 && errno==EPERM);
            CHECK(setgid(0)<0 && errno==EPERM);
            CHECK(kill(getppid(),0)<0 && errno==EPERM);
            struct timespec ts={12345,0};
            CHECK(clock_settime(CLOCK_REALTIME,&ts)<0 && errno==EPERM);
            CHECK(chown(file,123,123)<0 && errno==EPERM);
            fd=open(file,O_RDONLY);
            if (i==2) CHECK(fd<0 && errno==EACCES);
            else CHECK(fd>=0 && !close(fd));
            fd=open(file,O_WRONLY);
            if (i) CHECK(fd<0 && errno==EACCES);
            else CHECK(fd>=0 && !close(fd));
            if (i) CHECK(chmod(file,0777)<0 && errno==EPERM);
            pid_t copy=fork();
            CHECK(copy>=0);
            if (!copy) _exit(getuid()!=uid || getgid()!=gid);
            CHECK(waitpid(copy,&status,0)==copy && status==0);
            _exit(0);
        }
        CHECK(waitpid(child,&status,0)==child && status==0);
    }
    CHECK(!unlink(file));
    puts("PERMISSION TEST PASS");
    return 0;
}
