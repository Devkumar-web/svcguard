#define _GNU_SOURCE
/* Linked only into the test daemon. All injections run once in its parent. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <sys/socket.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>

static bool take(const char *name)
{
    static bool used;
    const char *requested = getenv("SG_TEST_FAULT");
    if (used || !requested || strcmp(requested, name)) return false;
    used = true;
    return true;
}

int __real_socketpair(int, int, int, int[2]);
static int health_parent_fd = -1;
int __wrap_socketpair(int domain, int type, int protocol, int pair[2])
{
    if (take("health-pair")) { errno = ENOBUFS; return -1; }
    int rc = __real_socketpair(domain, type, protocol, pair);
    if (!rc) health_parent_fd = pair[0];
    return rc;
}

static int exec_reader = -1;
int __real_pipe2(int *, int);
int __wrap_pipe2(int *p, int flags)
{
    if (take((flags & O_NONBLOCK) ? "pipe" : "gate")) { errno = EMFILE; return -1; }
    int rc = __real_pipe2(p, flags);
    if (!rc && (flags & O_NONBLOCK)) exec_reader = p[0];
    return rc;
}

ssize_t __real_read(int, void *, size_t);
ssize_t __wrap_read(int fd, void *buf, size_t size)
{
    static bool interrupt_next;
    if (fd == exec_reader) {
        if (interrupt_next) { interrupt_next = false; errno = EINTR; return -1; }
        struct pollfd ready = {.fd=fd, .events=POLLIN};
        if (size > 1 && poll(&ready, 1, 0) > 0 && (ready.revents & POLLIN) &&
            take("short-exec-read")) {
            fputs("fixture shortened exec-error read\n", stderr);
            interrupt_next = true;
            size = 1;
        }
    }
    return __real_read(fd, buf, size);
}

pid_t __real_fork(void);
pid_t __wrap_fork(void)
{
    if (take("fork")) { errno = EAGAIN; return -1; }
    bool stop = take("stop-at-fork");
    bool stall = take("startup-timeout");
    pid_t p = __real_fork();
    if (p > 0 && take("die-at-fork")) {
        const char *path = getenv("SG_TEST_PID_PATH");
        FILE *file = path ? fopen(path, "wx") : NULL;
        if (!file) _exit(97);
        fprintf(file, "%ld\n", (long)p);
        fclose(file);
        _exit(86);
    }
    if ((stop || stall) && p == 0) raise(SIGSTOP);
    if (stop && p > 0) raise(SIGTERM);
    return p;
}

int __real_epoll_ctl(int, int, int, struct epoll_event *);
int __wrap_epoll_ctl(int ep, int op, int fd, struct epoll_event *ev)
{
    struct stat st;
    if (op == EPOLL_CTL_ADD && fd == health_parent_fd && take("health-register")) {
        errno = ENOSPC; return -1;
    }
    static int paused_listener = -1;
    const char *fault = getenv("SG_TEST_FAULT");
    if (op == EPOLL_CTL_DEL && fault && !strcmp(fault, "listener-resume")) {
        int accepting = 0;
        socklen_t length = sizeof(accepting);
        if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &length) == 0 && accepting) {
            paused_listener = fd;
            fputs("fixture pausing full listener\n", stderr);
        }
    }
    if (op == EPOLL_CTL_ADD && fd == paused_listener && take("listener-resume")) {
        errno = ENOSPC; return -1;
    }
    if (take("setup-register")) { errno = ENOMEM; return -1; }
    if (op == EPOLL_CTL_ADD && !fstat(fd, &st) && S_ISFIFO(st.st_mode) && take("register")) {
        errno = ENOSPC; return -1;
    }
    return __real_epoll_ctl(ep, op, fd, ev);
}

int __real_epoll_wait(int, struct epoll_event *, int, int);
int __wrap_epoll_wait(int fd, struct epoll_event *ev, int max, int timeout)
{
    if (take("reactor")) { errno = EIO; return -1; }
    return __real_epoll_wait(fd, ev, max, timeout);
}

static bool delay_wait;
pid_t __real_waitpid(pid_t, int *, int);
pid_t __wrap_waitpid(pid_t pid, int *status, int options)
{
    if (delay_wait && pid == -1 && options == WNOHANG) {
        const char *gate = getenv("SG_TEST_WAIT_GATE");
        if (gate && access(gate, F_OK) == 0) return 0;
        delay_wait = false;
    }
    return __real_waitpid(pid, status, options);
}

int __real_unlinkat(int, const char *, int);
int __wrap_unlinkat(int dir, const char *name, int flags)
{
    int rc = __real_unlinkat(dir, name, flags);
    if (!rc && !strcmp(name, "control.sock") && take("die-during-cleanup")) _exit(87);
    return rc;
}

long __real_syscall(long, ...);
long __wrap_syscall(long call, ...)
{
    va_list ap;
    va_start(ap, call);
    long rc;
    if (call == SYS_pidfd_open) {
        pid_t pid = va_arg(ap, int);
        int flags = va_arg(ap, int);
        if (pid != getpid() && take("pidfd")) { errno = EMFILE; rc = -1; }
        else rc = __real_syscall(call, pid, flags);
    } else if (call == SYS_pidfd_send_signal) {
        int fd = va_arg(ap, int);
        int sig = va_arg(ap, int);
        void *info = va_arg(ap, void *);
        int flags = va_arg(ap, int);
        rc = __real_syscall(call, fd, sig, info, flags);
        if (!rc && sig == SIGKILL && take("delay-wait")) delay_wait = true;
    } else if (call == SYS_close_range) {
        unsigned first = va_arg(ap, unsigned);
        unsigned last = va_arg(ap, unsigned);
        int flags = va_arg(ap, int);
        rc = __real_syscall(call, first, last, flags);
    } else {
        abort();
    }
    va_end(ap);
    return rc;
}

int __real_getsockopt(int, int, int, void *, socklen_t *);
int __wrap_getsockopt(int fd, int level, int opt, void *value, socklen_t *size)
{
    int rc = __real_getsockopt(fd, level, opt, value, size);
    if (!rc && level == SOL_SOCKET && opt == SO_PEERCRED && take("other-uid"))
        ((struct ucred *)value)->uid = geteuid() == 1 ? 2 : 1;
    return rc;
}

ssize_t __real_send(int, const void *, size_t, int);
ssize_t __wrap_send(int fd, const void *data, size_t n, int flags)
{
    if (n >= 11 && !memcmp(data, "OK ACCEPTED", 11) && take("lose-ack")) {
        errno = EPIPE; return -1;
    }
    if (take("reply-later")) { errno = EAGAIN; return -1; }
    return __real_send(fd, data, n, flags);
}

int __real_accept4(int, struct sockaddr *, socklen_t *, int);
int __wrap_accept4(int fd, struct sockaddr *addr, socklen_t *size, int flags)
{
    struct pollfd p = {.fd=fd, .events=POLLIN};
    if (poll(&p, 1, 0) > 0 && take("accept-limit")) { errno = EMFILE; return -1; }
    return __real_accept4(fd, addr, size, flags);
}
