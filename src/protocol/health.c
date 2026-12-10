#include "health.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

static bool decimal(const char *data, size_t length, uint64_t *value)
{
    uint64_t n = 0;
    if (!length) return false;
    for (size_t i = 0; i < length; ++i) {
        if (data[i] < '0' || data[i] > '9') return false;
        unsigned digit = (unsigned)(data[i] - '0');
        if (n > (UINT64_MAX - digit) / 10) return false;
        n = n * 10 + digit;
    }
    *value = n;
    return true;
}

bool health_parse(const char *data, size_t length, struct health_packet *packet)
{
    if (length > HEALTH_FRAME) return false;
    struct health_packet p = {0};
    size_t start;
    if (length >= 9 && memcmp(data, "V1 READY ", 9) == 0) {
        p.kind = HEALTH_READY;
        start = 9;
    } else if (length >= 12 && memcmp(data, "V1 PROGRESS ", 12) == 0) {
        p.kind = HEALTH_PROGRESS;
        const char *space = memchr(data+12, ' ', length-12);
        if (!space || !decimal(data+12, (size_t)(space-(data+12)), &p.sequence) ||
            !p.sequence) return false;
        start = (size_t)(space-data) + 1;
    } else return false;
    if (!decimal(data+start, length-start, &p.sample_ns)) return false;
    *packet = p;
    return true;
}

enum health_read health_receive(int fd, struct health_packet *packet)
{
    char data[HEALTH_FRAME];
    struct iovec iov = {.iov_base = data, .iov_len = sizeof(data)};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    ssize_t n;
    do { n = recvmsg(fd, &msg, MSG_DONTWAIT); } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return HR_EMPTY;
        if (errno == ECONNRESET) return HR_CLOSED;
        return HR_ERROR;
    }
    if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) return HR_INVALID;
    if (!n) return HR_CLOSED;
    return health_parse(data, (size_t)n, packet) ? HR_PACKET : HR_INVALID;
}

int health_send(int fd, const struct health_packet *p)
{
    char frame[HEALTH_FRAME + 1];
    int len = p->kind == HEALTH_READY ?
        snprintf(frame, sizeof(frame), "V1 READY %" PRIu64, p->sample_ns) :
        snprintf(frame, sizeof(frame), "V1 PROGRESS %" PRIu64 " %" PRIu64, p->sequence, p->sample_ns);
    if (len <= 0 || len > HEALTH_FRAME) { errno = EINVAL; return -1; }
    ssize_t n;
    do { n = send(fd, frame, (size_t)len, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    if (n == len) return 1;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return -1;
}
