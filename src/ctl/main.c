#define _GNU_SOURCE
#include "../protocol/control.h"
#include "../linux/runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct answer {
    char wire[CTL_FRAME+1], parsed[CTL_FRAME+1];
    struct ctl_reply reply;
    bool sent;
};

static int clock_ns(uint64_t *value)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) return -1;
    *value = (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
    return 0;
}

static int wait_for(int fd, short events, uint64_t deadline)
{
    for (;;) {
        uint64_t now;
        if (clock_ns(&now) < 0) return -1;
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        int ms = (int)((deadline - now + 999999) / 1000000);
        struct pollfd p = {.fd=fd, .events=events};
        int n = poll(&p, 1, ms);
        if (n > 0) return 0;
        if (n < 0 && errno != EINTR) return -1;
    }
}

static int exchange(int dir, const struct ctl_request *r, struct answer *a)
{
    *a = (struct answer){0};
    char request[CTL_FRAME+1];
    if (!ctl_encode_request(r, request)) { errno = EINVAL; return -1; }
    struct stat st;
    if (fstatat(dir, "control.sock", &st, AT_SYMLINK_NOFOLLOW) < 0) return -1;
    if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0600 ||
        st.st_nlink != 1) { errno = EPERM; return -1; }
    struct sockaddr_un addr;
    socklen_t size;
    uint64_t now;
    if (ctl_address(dir, &addr, &size) < 0 || clock_ns(&now) < 0) return -1;
    uint64_t deadline = now + CTL_TIMEOUT_NS;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int rc = -1;
    if (connect(fd, (struct sockaddr *)&addr, size) < 0) {
        if (errno != EINPROGRESS || wait_for(fd, POLLOUT, deadline) < 0) goto out;
        int error = 0;
        socklen_t len = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) goto out;
        if (error) { errno = error; goto out; }
    }
    if (ctl_peer(fd) < 0) goto out;
    while (ctl_send(fd, request) < 0) {
        if ((errno != EAGAIN && errno != EINTR) || wait_for(fd, POLLOUT, deadline) < 0) goto out;
    }
    a->sent = true;
    while (ctl_receive(fd, a->wire) < 0) {
        if ((errno != EAGAIN && errno != EINTR) || wait_for(fd, POLLIN, deadline) < 0) goto out;
    }
    strcpy(a->parsed, a->wire);
    if (!ctl_parse_reply(a->parsed, &a->reply)) { errno = EPROTO; goto out; }
    rc = 0;
out: {
        int saved = errno;
        close(fd);
        errno = saved;
        return rc;
    }
}

static bool matches(const char *value, const char *expected)
{
    return value && !strcmp(value, expected);
}

static int status(int dir, const char *name, struct answer *a, struct ctl_request *next)
{
    struct ctl_request q = {.verb=CTL_STATUS};
    strcpy(q.name, name);
    if (exchange(dir, &q, a) < 0) { perror("svcctl status"); return -1; }
    if (!a->reply.ok) { fprintf(stderr, "%s\n", a->wire); return -1; }
    const char *id = ctl_field(&a->reply, "instance");
    if (strcmp(a->reply.type, "STATUS") || !ctl_instance(id) ||
        !matches(ctl_field(&a->reply, "service"), name) ||
        !ctl_reply_number(&a->reply, "revision", &next->number)) {
        fputs("invalid status reply\n", stderr); return -1;
    }
    strcpy(next->instance, id);
    return 0;
}

static int service_command(int dir, struct ctl_request *r)
{
    struct answer a;
    if (status(dir, r->name, &a, r) < 0) return 1;
    if (r->verb == CTL_STATUS) { puts(a.wire); return 0; }
    if (exchange(dir, r, &a) == 0) {
        if (!a.reply.ok) { fprintf(stderr, "%s\n", a.wire); return 1; }
        uint64_t revision;
        if ((!strcmp(a.reply.type,"ACCEPTED") || !strcmp(a.reply.type,"UNCHANGED")) &&
            matches(ctl_field(&a.reply, "instance"), r->instance) &&
            ctl_reply_number(&a.reply, "revision", &revision) &&
            revision == r->number + (!strcmp(a.reply.type, "ACCEPTED") && r->number < UINT64_MAX)) {
            puts(a.wire);
            return 0;
        }
    } else if (!a.sent) {
        perror("svcctl command"); return 1;
    }
    fputs("Command outcome uncertain. Reading current status.\n", stderr);
    if (status(dir, r->name, &a, r) == 0) fprintf(stderr, "%s\n", a.wire);
    return 2;
}

/* Reply parsing only admits JSON-safe ASCII tokens as keys and values. */
static int json_record(const struct ctl_reply *reply, const char *type)
{
    if (printf("{\"type\":\"%s\"", type) < 0) return -1;
    for (size_t i = 0; i < reply->count; ++i) {
        const char *key = reply->fields[i].key, *value = reply->fields[i].value;
        uint64_t n;
        int written;
        if (strcmp(key, "instance") && ctl_number(value, &n))
            written = printf(",\"%s\":%" PRIu64, key, n);
        else if (!strcmp(key, "exit") && !strcmp(value, "-1"))
            written = printf(",\"%s\":-1", key);
        else written = printf(",\"%s\":\"%s\"", key, value);
        if (written < 0) return -1;
    }
    if (puts("}") == EOF) return -1;
    return fflush(stdout);
}

static int events(int dir, struct ctl_request *r)
{
    uint64_t snapshot = 0;
    bool first = true, gap = false;
    for (;;) {
        struct answer a;
        if (exchange(dir, r, &a) < 0) { perror("svcctl events"); return 1; }
        if (!a.reply.ok) { fprintf(stderr, "%s\n", a.wire); return 1; }
        const char *id = ctl_field(&a.reply, "instance");
        uint64_t oldest, newest;
        if (!ctl_instance(id) || (strcmp(r->instance, "-") && strcmp(r->instance, id)) ||
            !ctl_reply_number(&a.reply, "oldest", &oldest) ||
            !ctl_reply_number(&a.reply, "newest", &newest) || oldest > newest)
            break;
        if (first) {
            strcpy(r->instance, id);
            snapshot = newest;
            first = false;
        }
        if (!strcmp(a.reply.type, "END") && newest == r->number) return gap ? 3 : 0;
        const char *type;
        if (!strcmp(a.reply.type, "GAP") && oldest && r->number < oldest-1) {
            type = "gap";
            gap = true;
            r->number = oldest-1;
        } else {
            uint64_t seq;
            if (strcmp(a.reply.type, "EVENT") || !ctl_reply_number(&a.reply, "sequence", &seq) ||
                seq <= r->number || seq-r->number != 1 || seq > newest || seq < oldest) break;
            type = "event";
            r->number = seq;
        }
        if (json_record(&a.reply, type) < 0) { perror("event export"); return 1; }
        if (r->number >= snapshot) return gap ? 3 : 0;
    }
    fputs("invalid event reply\n", stderr);
    return 1;
}

static int usage(void)
{
    fputs("usage: svcctl {status|start|stop|restart} NAME [--runtime-dir DIR]\n"
          "       svcctl events [AFTER_SEQUENCE [INSTANCE]] [--runtime-dir DIR]\n", stderr);
    return 1;
}

int main(int argc, char **argv)
{
    const char *path = "/run/svcguard";
    if (argc >= 4 && !strcmp(argv[argc-2], "--runtime-dir")) {
        path = argv[argc-1];
        argc -= 2;
    }
    if (argc < 2) return usage();
    struct ctl_request r = {0};
    if (!strcmp(argv[1],"events")) {
        r.verb = CTL_EVENT;
        if (argc > 4 || (argc >= 3 && !ctl_number(argv[2], &r.number)) ||
            (argc == 4 && !ctl_instance(argv[3]))) return usage();
        strcpy(r.instance, argc == 4 ? argv[3] : "-");
    } else {
        if (argc != 3 || !config_service_name(argv[2])) return usage();
        if (!strcmp(argv[1],"start")) r.verb = CTL_START;
        else if (!strcmp(argv[1],"stop")) r.verb = CTL_STOP;
        else if (!strcmp(argv[1],"restart")) r.verb = CTL_RESTART;
        else if (!strcmp(argv[1],"status")) r.verb = CTL_STATUS;
        else return usage();
        strcpy(r.name, argv[2]);
    }
    int dir = runtime_private_dir(path);
    if (dir < 0) { perror("svcctl runtime directory"); return 1; }
    int rc = r.verb == CTL_EVENT ? events(dir, &r) : service_command(dir, &r);
    close(dir);
    return rc;
}
