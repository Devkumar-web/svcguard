#ifndef SVCGUARD_CHILD_H
#define SVCGUARD_CHILD_H
#include "../core/lifecycle.h"
#include <stddef.h>
#include <sys/types.h>

enum spawn_stage {
    SPAWN_OK, SPAWN_PATH, SPAWN_PIPE, SPAWN_GATE, SPAWN_FORK, SPAWN_PIDFD, SPAWN_REGISTER,
    SPAWN_PARENT, SPAWN_GROUP, SPAWN_SIGNALS, SPAWN_STDIO, SPAWN_DIRECTORY, SPAWN_DESCRIPTORS,
    SPAWN_EXEC, SPAWN_HANDSHAKE, SPAWN_HEALTH_PAIR, SPAWN_HEALTH_REGISTER
};
struct setup_error { enum spawn_stage stage; int number; };
struct worker {
    pid_t pid;
    int pidfd, pipe_fd, start_fd, health_fd, health_epoll;
    struct setup_error error, incoming;
    size_t received;
    bool rollback, collected;
};
void worker_init(struct worker *w);
void worker_close_health(struct worker *w);
void worker_close(struct worker *w);
int worker_kernel_check(void);
void worker_spawn(struct worker *w, const struct service_config *cfg, int epoll_fd);
int worker_release(struct worker *w, bool start);
int worker_signal(const struct worker *w, int sig);
int worker_handshake(struct worker *w);
enum lc_setup worker_error_type(struct setup_error failure);
const char *worker_stage_name(enum spawn_stage stage);
#endif
