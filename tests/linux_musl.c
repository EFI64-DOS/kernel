// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Compile against stock Linux x86_64 musl, without the EDOS runtime.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static _Thread_local volatile int value=42;
#define CHECK(x) do { if (!(x)) { perror(#x); return 1; } } while (0)
int main(int argc,char **argv) {
    CHECK(argc && argv[0] && getauxval(AT_PAGESZ)==4096 && value==42);
    struct timespec real,mono;
    CHECK(!clock_gettime(CLOCK_REALTIME,&real));
    CHECK(!clock_gettime(CLOCK_MONOTONIC,&mono) && real.tv_sec>mono.tv_sec);
    CHECK(!nanosleep(&(struct timespec){0,1000000},NULL));
    unsigned char *buf=malloc(1024*1024);
    CHECK(buf);
    buf[1024*1024-1]=1;
    int fd=open("/bin/elfpie",O_RDONLY|O_CLOEXEC);
    CHECK(fd>=0);
    struct stat st;
    CHECK(!fstat(fd,&st) && st.st_size>128);
    CHECK(read(fd,buf,4)==4 && buf[0]==127 && buf[1]=='E');
    CHECK(!close(fd));
    free(buf);
    char *args[]={"invalid",NULL};
    CHECK(execve("/bin/wxelf",args,NULL)==-1 && errno==ENOEXEC);
    CHECK(execve("/bin/interpelf",args,NULL)==-1 && errno==ENOENT);
    printf("Linux musl PASS pid=%d bytes=%lld\n",getpid(),(long long)st.st_size);
    fflush(stdout);
    execl("/bin/ls.exe","ls","/etc",(char *)0);
    perror("native exec");
    return 1;
}
