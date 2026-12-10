#define _GNU_SOURCE
#include "operator.h"
#include "runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

static uint64_t later(uint64_t now, uint64_t delta)
{
    return now > UINT64_MAX - delta ? UINT64_MAX : now + delta;
}

static int watch(struct ctl_server *s, int op, int fd, uint32_t flags)
{
    struct epoll_event event = {.events = flags};
    return epoll_ctl(s->epoll_fd, op, fd, &event);
}

static int listener_interest(struct ctl_server *s, bool enabled)
{
    if (s->listening == enabled) return 0;
    if (watch(s, enabled ? EPOLL_CTL_ADD : EPOLL_CTL_DEL, s->listener, EPOLLIN) < 0) return -1;
    s->listening = enabled;
    return 0;
}

void ctl_server_init(struct ctl_server *s)
{
    *s = (struct ctl_server){.listener = -1, .reserve = -1, .epoll_fd = -1};
    for (size_t i = 0; i < CTL_CLIENTS; ++i) s->clients[i].fd = -1;
}

int ctl_server_open(struct ctl_server *s, struct runtime_dir *r, int epoll_fd)
{
    s->epoll_fd = epoll_fd;
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) return -1;
    int reserve = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (reserve < 0 || !runtime_bind_control(r, listener) ||
        watch(s, EPOLL_CTL_ADD, listener, EPOLLIN) < 0) {
        int error = errno;
        if (reserve >= 0) close(reserve);
        close(listener);
        errno = error;
        return -1;
    }
    s->listener = listener;
    s->reserve = reserve;
    s->listening = true;
    return 0;
}

static void drop(struct ctl_server *s, struct ctl_client *c)
{
    close(c->fd);
    c->fd = -1;
    c->reply[0] = 0;
    --s->active;
}

void ctl_server_close(struct ctl_server *s)
{
    for (size_t i = 0; i < CTL_CLIENTS; ++i)
        if (s->clients[i].fd >= 0) drop(s, &s->clients[i]);
    if (s->listener >= 0) close(s->listener);
    if (s->reserve >= 0) close(s->reserve);
}

uint64_t ctl_server_deadline(const struct ctl_server *s)
{
    uint64_t when = s->pause_until ? s->pause_until : UINT64_MAX;
    for (size_t i = 0; i < CTL_CLIENTS; ++i)
        if (s->clients[i].fd >= 0 && s->clients[i].expires < when) when = s->clients[i].expires;
    return when;
}

static bool pressure(int error)
{
    return error == EMFILE || error == ENFILE || error == ENOMEM ||
           error == ENOBUFS || error == ENOSPC;
}

static void pause_accepts(struct ctl_server *s, uint64_t now)
{
    s->pause_until = later(now, CTL_TIMEOUT_NS / 10);
    if (s->pressure_count < UINT64_MAX) ++s->pressure_count;
}

static int accept_clients(struct ctl_server *s, uint64_t now)
{
    if (now < s->pause_until) return 0;
    s->pause_until = 0;
    if (s->reserve < 0) {
        s->reserve = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (s->reserve < 0) {
            if (!pressure(errno)) return -1;
            pause_accepts(s, now);
            return 0;
        }
    }
    for (size_t i = 0; i < CTL_CLIENTS; ++i) {
        struct ctl_client *c = &s->clients[i];
        if (c->fd >= 0) continue;
        int fd = accept4(s->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            int error = errno;
            if (error == EAGAIN || error == EINTR || error == ECONNABORTED) break;
            if (!pressure(error)) return -1;
            if (error == EMFILE || error == ENFILE) {
                close(s->reserve);
                s->reserve = -1;
                fd = accept4(s->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd >= 0) close(fd);
            }
            pause_accepts(s, now);
            break;
        }
        if (ctl_peer(fd) < 0) {
            (void)ctl_send(fd, "ERR DENIED");
            close(fd);
            continue;
        }
        if (watch(s, EPOLL_CTL_ADD, fd, EPOLLIN) < 0) {
            int error = errno;
            close(fd);
            if (!pressure(error)) { errno = error; return -1; }
            pause_accepts(s, now);
            break;
        }
        c->fd = fd;
        c->expires = later(now, CTL_TIMEOUT_NS);
        ++s->active;
    }
    return 0;
}

int ctl_server_pass(struct ctl_server *s, uint64_t now, ctl_handler handler, void *context)
{
    for (size_t i = 0; i < CTL_CLIENTS; ++i)
        if (s->clients[i].fd >= 0 && now >= s->clients[i].expires) drop(s, &s->clients[i]);
    if (accept_clients(s, now) < 0) return -1;
    for (size_t offset = 0; offset < CTL_CLIENTS; ++offset) {
        struct ctl_client *c = &s->clients[(s->first + offset) % CTL_CLIENTS];
        if (c->fd < 0) continue;
        if (!c->reply[0]) {
            char frame[CTL_FRAME+1];
            struct ctl_request request;
            if (ctl_receive(c->fd, frame) < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                if (errno != EBADMSG) { drop(s, c); continue; }
                strcpy(c->reply, "ERR BAD_REQUEST");
            } else if (!ctl_parse_request(frame, &request))
                strcpy(c->reply, "ERR BAD_REQUEST");
            else if (handler(context, &request, c->reply, now) < 0)
                return -1;
        }
        if (ctl_send(c->fd, c->reply) < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (watch(s, EPOLL_CTL_MOD, c->fd, EPOLLOUT) < 0) {
                if (!pressure(errno)) return -1;
                drop(s, c);
                pause_accepts(s, now);
            }
            continue;
        }
        drop(s, c);
    }
    s->first = (s->first + 1) % CTL_CLIENTS;
    bool enable = s->active < CTL_CLIENTS && !s->pause_until;
    if (listener_interest(s, enable) == 0) return 0;
    if (!enable || !pressure(errno)) return -1;
    /* The listener is still open. Retry its registration on the timer. */
    pause_accepts(s, now);
    return 0;
}
