// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { perror(#x); return 1; } } while (0)
static int terminals(void) {
    int m=posix_openpt(O_RDWR|O_NOCTTY);
    CHECK(m>=0 && !grantpt(m) && !unlockpt(m));
    char *name=ptsname(m);
    CHECK(name);
    int t=open(name,O_RDWR|O_NOCTTY);
    CHECK(t>=0);
    struct termios mode;
    CHECK(!tcgetattr(t,&mode));
    struct winsize win={32,99},readback={0};
    CHECK(!ioctl(m,TIOCSWINSZ,&win) && !ioctl(t,TIOCGWINSZ,&readback) && readback.ws_col==99);
    char buf[32];
    CHECK(write(m,"ok\r",3)==3 && read(t,buf,sizeof buf)==3 && !memcmp(buf,"ok\n",3));
    CHECK(read(m,buf,sizeof buf)==4 && !memcmp(buf,"ok\r\n",4));
    cfmakeraw(&mode);
    CHECK(!tcsetattr(t,TCSANOW,&mode) && write(m,"a",1)==1 && read(t,buf,1)==1 && *buf=='a');
    close(t); close(m);
    puts("PTY PASS");
    return 0;
}
static int sockets(void) {
    int pair[2]; char b;
    CHECK(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    CHECK(write(pair[0],"a",1)==1 && read(pair[1],&b,1)==1 && b=='a');
    close(pair[0]); CHECK(!read(pair[1],&b,1)); close(pair[1]);
    int s=socket(AF_UNIX,SOCK_STREAM,0),c=socket(AF_UNIX,SOCK_STREAM,0);
    struct sockaddr_un addr={.sun_family=AF_UNIX,.sun_path="\0socket"};
    CHECK(!bind(s,(void *)&addr,sizeof addr) && !listen(s,4));
    CHECK(!connect(c,(void *)&addr,sizeof addr));
    int a=accept(s,NULL,NULL);
    CHECK(a>=0 && send(c,"b",1,0)==1 && recv(a,&b,1,0)==1 && b=='b');
    close(s); close(a); close(c);
    for (int type=SOCK_DGRAM;type<=SOCK_SEQPACKET;type+=SOCK_SEQPACKET-SOCK_DGRAM) {
        CHECK(!socketpair(AF_UNIX,type,0,pair));
        CHECK(send(pair[0],"abc",3,0)==3 && send(pair[0],"d",1,0)==1);
        CHECK(recv(pair[1],&b,1,MSG_PEEK)==1 && b=='a');
        CHECK(read(pair[1],&b,1)==1 && b=='a');
        CHECK(read(pair[1],&b,1)==1 && b=='d');
        close(pair[0]); close(pair[1]);
    }
    puts("UNIX PASS");
    s=socket(AF_INET6,SOCK_DGRAM|SOCK_NONBLOCK,0);
    struct sockaddr_in6 ip={.sin6_family=AF_INET6,.sin6_addr=IN6ADDR_LOOPBACK_INIT};
    socklen_t len=sizeof ip;
    CHECK(s>=0 && !bind(s,(void *)&ip,len) && !getsockname(s,(void *)&ip,&len));
    CHECK(sendto(s,"x",1,0,(void *)&ip,len)==1);
    for (int i=0;i<100 && recv(s,&b,1,0)<0;i++) usleep(10000);
    CHECK(b=='x');
    close(s); puts("IPv6 PASS"); return 0;
}
static volatile sig_atomic_t caught;
static void handler(int n,siginfo_t *si,void *ctx) { caught=si->si_value.sival_int; }
static void *waiter(void *arg) {
    struct timespec limit={2,0};
    siginfo_t info;
    if (sigtimedwait(arg,&info,&limit)!=SIGRTMIN || info.si_value.sival_int!=123)
        return NULL;
    return arg;
}
static int signals(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGRTMIN);
    sigaddset(&mask, SIGRTMAX);
    CHECK(!sigprocmask(SIG_BLOCK,&mask,NULL));
    int pid=getpid();
    CHECK(!sigqueue(pid,SIGRTMAX,(union sigval){42}));
    for(int i=1;i<=2;i++) CHECK(!sigqueue(pid,SIGRTMIN,(union sigval){i}));
    siginfo_t info;
    struct timespec zero={0};
    for(int i=1;i<=2;i++) CHECK(sigtimedwait(&mask,&info,&zero)==SIGRTMIN && info.si_value.sival_int==i);
    struct sigaction act={.sa_sigaction=handler,.sa_flags=SA_SIGINFO};
    CHECK(!sigaction(SIGRTMAX,&act,NULL));
    sigset_t pending;
    CHECK(!sigpending(&pending) && sigismember(&pending,SIGRTMAX));
    CHECK(!sigprocmask(SIG_UNBLOCK,&mask,NULL) && caught==42);
    CHECK(sigtimedwait(&mask,&info,&zero)==-1 && errno==EAGAIN);
    for (int i=SIGRTMIN;i<=SIGRTMAX;i++) {
        CHECK(!sigaction(i,&act,NULL));
        CHECK(!sigqueue(pid,i,(union sigval){i}) && caught==i);
    }
    puts("RT PASS");
    CHECK(!pthread_sigmask(SIG_BLOCK,&mask,NULL));
    pthread_t tid;
    void *result=NULL;
    CHECK(!pthread_create(&tid,NULL,waiter,&mask));
    CHECK(!pthread_sigqueue(tid,SIGRTMIN,(union sigval){123}));
    CHECK(!pthread_join(tid,&result) && result==&mask);
    puts("thread RT PASS"); return 0;
}
int main(void) {
    setbuf(stdout,NULL);
    return terminals() | sockets() | signals();
}
