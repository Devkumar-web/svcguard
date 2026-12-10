#ifndef SVCGUARD_OPERATOR_H
#define SVCGUARD_OPERATOR_H
#include "../protocol/control.h"
struct runtime_dir;
struct ctl_client { int fd; uint64_t expires; char reply[CTL_FRAME+1]; };
struct ctl_server {
    int listener, reserve, epoll_fd;
    bool listening;
    uint64_t pause_until, pressure_count;
    size_t active, first;
    struct ctl_client clients[CTL_CLIENTS];
};
typedef int (*ctl_handler)(void *, const struct ctl_request *, char *, uint64_t);
void ctl_server_init(struct ctl_server *s);
int ctl_server_open(struct ctl_server *s, struct runtime_dir *r, int epoll_fd);
void ctl_server_close(struct ctl_server *s);
uint64_t ctl_server_deadline(const struct ctl_server *s);
int ctl_server_pass(struct ctl_server *s, uint64_t now, ctl_handler handler, void *context);
#endif
