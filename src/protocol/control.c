#define _GNU_SOURCE
#include "control.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *const verbs[] = {"STATUS", "START", "STOP", "RESTART", "EVENT"};

bool ctl_number(const char *text, uint64_t *value)
{
    if (!text || !*text) return false;
    uint64_t n = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return false;
        unsigned digit = (unsigned)(*text - '0');
        if (n > (UINT64_MAX - digit) / 10) return false;
        n = n * 10 + digit;
    }
    *value = n;
    return true;
}

bool ctl_instance(const char *text)
{
    return text && strlen(text) == CTL_INSTANCE &&
           strspn(text, "0123456789abcdef") == CTL_INSTANCE;
}

static size_t words(char *text, char **out, size_t cap)
{
    size_t n = 0;
    while (text) {
        if (!*text || *text == ' ' || n == cap) return 0;
        out[n++] = text;
        text = strchr(text, ' ');
        if (text) *text++ = 0;
    }
    return n;
}

bool ctl_parse_request(char *text, struct ctl_request *r)
{
    char *w[5];
    size_t n = words(text, w, 5);
    if (n < 3 || strcmp(w[0], "V1")) return false;
    *r = (struct ctl_request){0};
    size_t v = 0;
    while (v < sizeof(verbs)/sizeof(*verbs) && strcmp(w[1], verbs[v])) ++v;
    if (v == sizeof(verbs)/sizeof(*verbs)) return false;
    r->verb = (enum ctl_verb)v;
    if (r->verb == CTL_EVENT) {
        if (n != 4 || (!ctl_instance(w[2]) && strcmp(w[2], "-")) ||
            !ctl_number(w[3], &r->number)) return false;
        strcpy(r->instance, w[2]);
        return true;
    }
    if (!config_service_name(w[2])) return false;
    strcpy(r->name, w[2]);
    if (r->verb == CTL_STATUS) return n == 3;
    if (n != 5 || !ctl_instance(w[3]) || !ctl_number(w[4], &r->number)) return false;
    strcpy(r->instance, w[3]);
    return true;
}

bool ctl_encode_request(const struct ctl_request *r, char frame[CTL_FRAME+1])
{
    if (r->verb < CTL_STATUS || r->verb > CTL_EVENT) return false;
    int n;
    if (r->verb == CTL_EVENT)
        n = snprintf(frame, CTL_FRAME+1, "V1 EVENT %s %" PRIu64, r->instance, r->number);
    else if (r->verb == CTL_STATUS)
        n = snprintf(frame, CTL_FRAME+1, "V1 STATUS %s", r->name);
    else
        n = snprintf(frame, CTL_FRAME+1, "V1 %s %s %s %" PRIu64,
                     verbs[r->verb], r->name, r->instance, r->number);
    return n > 0 && n <= CTL_FRAME;
}

static bool token(const char *s)
{
    return *s && s[strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")] == 0;
}

bool ctl_parse_reply(char *text, struct ctl_reply *r)
{
    char *w[CTL_FIELDS+2];
    size_t n = words(text, w, CTL_FIELDS+2);
    if (n < 2 || (strcmp(w[0], "OK") && strcmp(w[0], "ERR")) || !token(w[1])) return false;
    *r = (struct ctl_reply){.ok = !strcmp(w[0],"OK"), .type = w[1]};
    for (size_t i = 2; i < n; ++i) {
        char *value = strchr(w[i], '=');
        if (!value) return false;
        *value++ = 0;
        if (!token(w[i]) || !token(value) || ctl_field(r,w[i])) return false;
        r->fields[r->count].key = w[i];
        r->fields[r->count++].value = value;
    }
    return true;
}

const char *ctl_field(const struct ctl_reply *r, const char *key)
{
    for (size_t i = 0; i < r->count; ++i)
        if (!strcmp(r->fields[i].key, key)) return r->fields[i].value;
    return NULL;
}

bool ctl_reply_number(const struct ctl_reply *r, const char *key, uint64_t *value)
{
    return ctl_number(ctl_field(r, key), value);
}

int ctl_address(int dir, struct sockaddr_un *address, socklen_t *length)
{
    *address = (struct sockaddr_un){.sun_family = AF_UNIX};
    int n = snprintf(address->sun_path, sizeof(address->sun_path), "/proc/self/fd/%d/control.sock", dir);
    if (n < 0 || (size_t)n >= sizeof(address->sun_path)) { errno = ENAMETOOLONG; return -1; }
    *length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1);
    return 0;
}

int ctl_peer(int fd)
{
    struct ucred cred;
    socklen_t size = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) < 0) return -1;
    if (size != sizeof(cred) || cred.uid != geteuid()) { errno = EACCES; return -1; }
    return 0;
}

int ctl_receive(int fd, char frame[CTL_FRAME+1])
{
    struct iovec io = {.iov_base = frame, .iov_len = CTL_FRAME};
    /* No ancillary buffer: Linux discards/closes passed FDs and sets CTRUNC. */
    struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1};
    ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0) return -1;
    if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) { errno = EBADMSG; return -1; }
    if (!n) { errno = EBADMSG; return -1; }
    for (ssize_t i = 0; i < n; ++i)
        if ((unsigned char)frame[i] < 32 || (unsigned char)frame[i] > 126) {
            errno = EBADMSG; return -1;
        }
    frame[n] = 0;
    return 0;
}

int ctl_send(int fd, const char *frame)
{
    size_t n = strlen(frame);
    if (!n || n > CTL_FRAME) { errno = EMSGSIZE; return -1; }
    ssize_t done = send(fd, frame, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (done < 0) return -1;
    if ((size_t)done != n) { errno = EIO; return -1; }
    return 0;
}
