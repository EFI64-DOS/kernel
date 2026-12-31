// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <stdio.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <arpa/inet.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
static volatile sig_atomic_t caught,onStack;
static unsigned char alt[16384];
static void trap(int sig,siginfo_t *info,void *context) {
    volatile unsigned char local;
    onStack=(uintptr_t)&local-(uintptr_t)alt<sizeof alt && info->si_signo==sig && context;
}
static _Thread_local volatile int tls=42;
static void handle(int s) { caught=s; }
static void *worker(void *arg) {
    if (tls!=42) return NULL;
    tls=7;
    return arg;
}
#define CHECK(c) do { if (!(c)) {perror(#c); return 1;} } while (0)
int main(void) {
    setbuf(stdout,NULL);
    puts("PT_INTERP PASS");
    CHECK(signal(SIGUSR1,handle)!=SIG_ERR);
    CHECK(!raise(SIGUSR1) && caught==SIGUSR1);
    stack_t ss={.ss_sp=alt,.ss_size=sizeof alt};
    CHECK(!sigaltstack(&ss,NULL));
    struct sigaction sa={.sa_sigaction=trap,.sa_flags=SA_SIGINFO|SA_ONSTACK};
    CHECK(!sigaction(SIGTRAP,&sa,NULL));
    __asm__ volatile("int3");
    CHECK(onStack);
    puts("signal PASS");
    pthread_t t;
    void *result=NULL;
    CHECK(!pthread_create(&t,NULL,worker,&t));
    CHECK(!pthread_join(t,&result) && result==&t && tls==42);
    puts("pthread PASS");
    int fd=socket(AF_INET,SOCK_DGRAM,0);
    CHECK(fd>=0);
    int flag=1;
    socklen_t optlen=sizeof flag;
    CHECK(!setsockopt(fd,SOL_SOCKET,SO_BROADCAST,&flag,optlen));
    flag=0;
    CHECK(!getsockopt(fd,SOL_SOCKET,SO_BROADCAST,&flag,&optlen) && flag==1);
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t n=sizeof addr;
    CHECK(!bind(fd,(void *)&addr,n));
    CHECK(!getsockname(fd,(void *)&addr,&n) && addr.sin_port);
    CHECK(sendto(fd,"hello",5,0,(void *)&addr,n)==5);
    char buf[5];
    CHECK(recv(fd,buf,5,0)==5 && !memcmp(buf,"hello",5));
    close(fd);
    puts("UDP PASS");
    fd=socket(AF_INET,SOCK_STREAM,0);
    addr.sin_port=0;
    CHECK(fd>=0 && !bind(fd,(void *)&addr,n) && !listen(fd,4));
    CHECK(!getsockname(fd,(void *)&addr,&n));
    int client=socket(AF_INET,SOCK_STREAM,0);
    CHECK(client>=0 && !connect(client,(void *)&addr,n));
    int peer=accept(fd,NULL,NULL);
    CHECK(peer>=0 && send(client,"world",5,0)==5);
    CHECK(recv(peer,buf,5,0)==5 && !memcmp(buf,"world",5));
    close(peer); close(client); close(fd);
    puts("TCP PASS");
    return 0;
}
