#define _GNU_SOURCE
#include "child.h"
#include "runtime.h"
#include "../config/config.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

void worker_init(struct worker *w)
{
    *w = (struct worker){ .pidfd = -1, .pipe_fd = -1, .start_fd = -1, .health_fd = -1, .health_epoll = -1 };
}

void worker_close_health(struct worker *w)
{
    /* An in-flight sibling fork may still hold a copy until close_range. */
    if (w->health_epoll >= 0)
        (void)epoll_ctl(w->health_epoll, EPOLL_CTL_DEL, w->health_fd, NULL);
    w->health_epoll = -1;
    if (w->health_fd >= 0) close(w->health_fd);
    w->health_fd = -1;
}

void worker_close(struct worker *w)
{
    worker_close_health(w);
    if (w->pidfd >= 0) close(w->pidfd);
    if (w->pipe_fd >= 0) close(w->pipe_fd);
    if (w->start_fd >= 0) close(w->start_fd);
    worker_init(w);
}

int worker_kernel_check(void)
{
    int fd = (int)syscall(SYS_pidfd_open, getpid(), 0);
    if (fd < 0)
        return -1;
    int rc = (int)syscall(SYS_pidfd_send_signal, fd, 0, NULL, 0);
    int error = errno;
    close(fd);
    if (rc < 0) { errno = error; return -1; }
    return (int)syscall(SYS_close_range, UINT_MAX, UINT_MAX, 0);
}

static _Noreturn void child_error(int fd, enum spawn_stage stage)
{
    const struct setup_error e = {stage, errno};
    ssize_t n;
    do { n = write(fd, &e, sizeof(e)); } while (n < 0 && errno == EINTR);
    _exit(127);
}

static _Noreturn void enter_worker(const char *path, char **args, int report, int gate, int health, pid_t parent)
{
    if (prctl(PR_SET_PDEATHSIG, (unsigned long)SIGKILL, 0UL, 0UL, 0UL) < 0)
        child_error(report, SPAWN_PARENT);
    if (getppid() != parent)
        _exit(127);
    if (setpgid(0, 0) < 0)
        child_error(report, SPAWN_GROUP);
    if (prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) < 0)
        child_error(report, SPAWN_PARENT);
    char permit;
    ssize_t n;
    do { n = read(gate, &permit, 1); } while (n < 0 && errno == EINTR);
    if (n < 0) child_error(report, SPAWN_PARENT);
    if (n != 1 || permit != 1) _exit(0);
    close(gate);
    struct sigaction def = { .sa_handler = SIG_DFL };
    sigemptyset(&def.sa_mask);
    for (int sig = 1; sig < NSIG; ++sig)
        if (sig != SIGKILL && sig != SIGSTOP && sigaction(sig, &def, NULL) < 0 &&
            errno != EINVAL)
            child_error(report, SPAWN_SIGNALS);
    if (sigprocmask(SIG_SETMASK, &def.sa_mask, NULL) < 0)
        child_error(report, SPAWN_SIGNALS);
    umask(0077);
    if (chdir("/") < 0)
        child_error(report, SPAWN_DIRECTORY);
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null < 0)
        child_error(report, SPAWN_STDIO);
    for (int i = 0; i < 3; ++i)
        if (dup2(null, i) < 0)
            child_error(report, SPAWN_STDIO);
    int error_fd = health >= 0 ? 4 : 3;
    /* Preserve a source before its number becomes the exec-error target. */
    if (health == error_fd) {
        health = fcntl(health, F_DUPFD_CLOEXEC, 5);
        if (health < 0) child_error(report, SPAWN_DESCRIPTORS);
    }
    if (report != error_fd && dup3(report, error_fd, O_CLOEXEC) < 0)
        child_error(report, SPAWN_DESCRIPTORS);
    if (health >= 0) {
        if ((health == 3 ? fcntl(3, F_SETFD, 0) : dup3(health, 3, 0)) < 0)
            child_error(error_fd, SPAWN_DESCRIPTORS);
    }
    if (syscall(SYS_close_range, (unsigned)error_fd + 1, UINT_MAX, 0) < 0)
        child_error(error_fd, SPAWN_DESCRIPTORS);
    /* Path traversal and executable I/O can stall on storage. Keep both in
     * the supervised child so sibling timers and shutdown stay responsive. */
    char resolved[PATH_MAX];
    if (runtime_executable(path, resolved, sizeof(resolved)) < 0)
        child_error(error_fd, SPAWN_PATH);
    char *env[] = {"LANG=C", "PATH=/usr/bin:/bin", health >= 0 ? "SVCGUARD_HEALTH_FD=3" : NULL, NULL};
    execve(resolved, args, env);
    child_error(error_fd, SPAWN_EXEC);
}

void worker_spawn(struct worker *w, const struct service_config *cfg, int epoll_fd)
{
    int pipe_fds[2];
    if (pipe2(pipe_fds, O_CLOEXEC | O_NONBLOCK) < 0) {
        w->error = (struct setup_error){SPAWN_PIPE, errno};
        return;
    }
    int gate[2];
    if (pipe2(gate, O_CLOEXEC) < 0) {
        w->error = (struct setup_error){SPAWN_GATE, errno};
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return;
    }
    int health[2] = {-1, -1};
    if (cfg->health != HEALTH_PROCESS &&
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, health) < 0) {
        w->error = (struct setup_error){SPAWN_HEALTH_PAIR, errno};
        close(gate[0]); close(gate[1]);
        close(pipe_fds[0]); close(pipe_fds[1]);
        return;
    }
    char *args[SG_ARGS + 2];
    args[0] = (char *)cfg->executable;
    for (size_t i = 0; i < cfg->arg_count; ++i)
        args[i + 1] = (char *)cfg->args[i];
    args[cfg->arg_count + 1] = NULL;
    pid_t parent = getpid();
    pid_t pid = fork();
    if (!pid) {
        close(gate[1]);
        close(pipe_fds[0]);
        if (health[0] >= 0) close(health[0]);
        enter_worker(cfg->executable, args, pipe_fds[1], gate[0], health[1], parent);
    }
    int error = errno;
    close(pipe_fds[1]);
    close(gate[0]);
    if (health[1] >= 0) close(health[1]);
    w->health_fd = health[0];
    if (pid < 0) {
        close(gate[1]);
        close(pipe_fds[0]);
        w->error = (struct setup_error){SPAWN_FORK, error};
        return;
    }
    w->start_fd = gate[1];
    w->pid = pid;
    w->pipe_fd = pipe_fds[0];
    w->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    struct epoll_event wake = { .events = EPOLLIN };
    if (w->pidfd < 0)
        w->error = (struct setup_error){SPAWN_PIDFD, errno};
    else if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, w->pipe_fd, &wake) < 0)
        w->error = (struct setup_error){SPAWN_REGISTER, errno};
    else if (w->health_fd >= 0 && epoll_ctl(epoll_fd, EPOLL_CTL_ADD, w->health_fd, &wake) < 0)
        w->error = (struct setup_error){SPAWN_HEALTH_REGISTER, errno};
    else {
        if (w->health_fd >= 0) w->health_epoll = epoll_fd;
        return;
    }
    worker_close_health(w);
    /* Ownership remains with the sole reaper until the rollback exit arrives. */
    w->rollback = true;
    close(w->start_fd);
    w->start_fd = -1;
    close(w->pipe_fd);
    w->pipe_fd = -1;
}

/* A worker cannot enter application code before parent bookkeeping commits. */
int worker_release(struct worker *w, bool start)
{
    int rc = 0;
    if (start) {
        const char permit = 1;
        ssize_t n;
        do { n = write(w->start_fd, &permit, 1); } while (n < 0 && errno == EINTR);
        if (n != 1 && !(n < 0 && errno == EPIPE)) rc = -1;
    }
    int error = errno;
    close(w->start_fd);
    w->start_fd = -1;
    errno = error;
    return rc;
}

int worker_signal(const struct worker *w, int sig)
{
    if (w->pidfd >= 0)
        return (int)syscall(SYS_pidfd_send_signal, w->pidfd, sig, NULL, 0);
    if (w->rollback && w->pid > 0)
        return kill(w->pid, sig);
    errno = EINVAL;
    return -1;
}

/* Return 1 on the first clean exec-pipe EOF, 0 while pending or on a
 * recorded child failure, and -1 only if the parent's read itself failed. */
int worker_handshake(struct worker *w)
{
    if (w->pipe_fd < 0)
        return 0;
    while (w->received < sizeof(w->incoming)) {
        ssize_t n = read(w->pipe_fd, (char *)&w->incoming + w->received,
                         sizeof(w->incoming) - w->received);
        if (n > 0) {
            w->received += (size_t)n;
            continue;
        }
        if (n == 0)
            break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN) return 0;
        return -1;
    }
    close(w->pipe_fd);
    w->pipe_fd = -1;
    if (!w->received)
        return 1;
    bool known = w->incoming.stage == SPAWN_PATH ||
                 (w->incoming.stage >= SPAWN_PARENT && w->incoming.stage <= SPAWN_EXEC);
    if (w->received == sizeof(w->incoming) && known && w->incoming.number > 0)
        w->error = w->incoming;
    else
        w->error = (struct setup_error){SPAWN_HANDSHAKE, EPROTO};
    return 0;
}

enum lc_setup worker_error_type(struct setup_error e)
{
    if (e.stage == SPAWN_OK)
        return LC_SETUP_OK;
    switch (e.number) {
    case EAGAIN: case ENOMEM: case EMFILE: case ENFILE: case ENOSPC: case ETXTBSY:
    case EINTR: case EIO: case ENOBUFS:
        return LC_TRANSIENT_ERROR;
    default:
        return LC_PERMANENT_ERROR;
    }
}

const char *worker_stage_name(enum spawn_stage stage)
{
    static const char *const names[] = {"none", "path", "pipe", "gate", "fork", "pidfd",
        "register", "parent", "group", "signals", "stdio", "directory", "descriptors", "exec", "handshake",
        "health_pair", "health_register"};
    return names[stage];
}
