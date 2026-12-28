// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Install as /bin/PROC.EXE on a disposable volume.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "FAIL line %d errno %d\n", __LINE__, errno);                                     \
            _exit(99);                                                                                       \
        }                                                                                                    \
    } while (0)

static unsigned char data[10000];
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "replaced")) {
        CHECK(getenv("CHECK") && !strcmp(getenv("CHECK"), "ok"));
        CHECK(fcntl(8, F_GETFD) == -1 && errno == EBADF);
        CHECK(getpid() == atoi(getenv("PID")));
        char *args[] = {"PROC", "writer", NULL};
        execvp("PROC", args);
        CHECK(0);
    }
    if (argc == 2 && !strcmp(argv[1], "writer")) {
        CHECK(!isatty(1));
        printf("hello");
        return 42;
    }
    int f[2], status;
    pid_t me = getpid();
    // BusyBox is a user process. PID 1 handles boot commands and orphans.
    CHECK(me > 1 && getppid() > 0 && getppid() != me);
    if (argc == 2) CHECK(getppid() == atoi(argv[1]));
    CHECK(pipe(f) == 0);
    int copy = dup(f[0]);
    CHECK(copy >= 0 && dup2(copy, copy) == copy);
    CHECK(fcntl(copy, F_SETFL, O_NONBLOCK) == 0);
    CHECK(fcntl(f[0], F_GETFL) & O_NONBLOCK);
    CHECK(read(f[0], data, 1) == -1 && errno == EAGAIN);
    CHECK(fcntl(f[0], F_SETFL, 0) == 0 && close(copy) == 0);
    CHECK(fcntl(f[1], F_SETFL, O_NONBLOCK) == 0);
    CHECK(write(f[1], data, sizeof data) == 4096);
    CHECK(write(f[1], data, 1) == -1 && errno == EAGAIN);
    CHECK(read(f[0], data, 4096) == 4096);
    CHECK(fcntl(f[1], F_SETFL, 0) == 0);
    puts("pipe flags OK");
    int *heap = malloc(sizeof(int));
    CHECK(heap);
    *heap = 13;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(getppid() == me && getpid() != me && *heap == 13);
        *heap = 19;
        memset(data, 0x55, sizeof data);
        close(f[0]);
        CHECK(write(f[1], data, sizeof data) == sizeof data);
        _exit(17);
    }
    close(f[1]);
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    CHECK(*heap == 13 && data[0] == 0);
    int total = 0, n;
    while ((n = read(f[0], data, sizeof data)) > 0) {
        for (int j = 0; j < n; j++)
            CHECK(data[j] == 0x55);
        total += n;
    }
    CHECK(!n && total == sizeof data);
    close(f[0]);
    CHECK(waitpid(-1, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 17);
    CHECK(waitpid(pid, NULL, WNOHANG) == -1 && errno == ECHILD);
    puts("fork, wait and blocking pipe OK");
    CHECK(pipe(f) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(f[0]);
        CHECK(dup2(f[1], 1) == 1 && dup2(1, 8) == 8);
        close(f[1]);
        CHECK(fcntl(8, F_SETFD, FD_CLOEXEC) == 0);
        CHECK(fcntl(1, F_GETFD) == 0);
        char id[40];
        snprintf(id, sizeof id, "PID=%d", (int)getpid());
        char *env[] = {"PATH=C:/bin;C:/usr/bin", "CHECK=ok", id, NULL};
        char *args[] = {"PROC.EXE", "replaced", NULL};
        CHECK(execve("MISSING.EXE", args, env) == -1 && errno == ENOENT);
        CHECK(fcntl(8, F_GETFD) == FD_CLOEXEC);
        execve("/bin/PROC.EXE", args, env);
        CHECK(0);
    }
    close(f[1]);
    CHECK(read(f[0], data, 5) == 5 && !memcmp(data, "hello", 5));
    CHECK(read(f[0], data, 1) == 0);
    close(f[0]);
    CHECK(wait(&status) == pid && WEXITSTATUS(status) == 42);
    puts("execve, execvp and redirected stdio OK");
    CHECK(pipe(f) == 0);
    close(f[0]);
    CHECK(write(f[1], "x", 1) == -1 && errno == EPIPE);
    close(f[1]);
    int fd = open("/bin/PROC.EXE", O_RDONLY);
    CHECK(fd >= 0 && (copy = dup(fd)) >= 0);
    CHECK(read(fd, data, 2) == 2 && read(copy, data + 2, 2) == 2 && !memcmp(data, "EDOS", 4));
    close(fd);
    close(copy);
    CHECK(pipe(f) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(f[1]);
        CHECK(dup2(f[0], 0) == 0);
        close(f[0]);
        CHECK(read(0, data, 3) == 3 && !memcmp(data, "abc", 3));
        CHECK(read(0, data, 1) == 0);
        _exit(7);
    }
    close(f[0]);
    CHECK(write(f[1], "abc", 3) == 3);
    close(f[1]);
    CHECK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 7);
    CHECK(dup2(-1, 1) == -1 && errno == EBADF);
    CHECK(fcntl(1, F_GETFL) == O_WRONLY);
    for (int i = 3; i < 31; i++)
        CHECK(dup(1) == i);
    CHECK(pipe(f) == -1 && errno == EMFILE);
    CHECK(dup(1) == 31);
    for (int i = 3; i < 32; i++)
        CHECK(close(i) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (!pid)
        _exit(123);
    usleep(1000);
    CHECK(waitpid(pid, &status, WNOHANG) == pid && WEXITSTATUS(status) == 123);
    puts("stdin, descriptor limits and zombie reaping OK");
    for (int i = 0; i < 70; i++) {
        pid = fork();
        CHECK(pid >= 0);
        if (!pid)
            _exit(i);
        CHECK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == i);
    }
    puts("PROCESS TEST PASS");
    return 0;
}
