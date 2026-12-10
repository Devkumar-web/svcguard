#include "../protocol/health.h"
#include "../config/config.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

struct settings { const char *input, *observer; unsigned period_ms; bool aligned; };

static bool options(int argc, char **argv, struct settings *s)
{
    bool period_set = false;
    for (int i = 1; i < argc; i += 2) {
        if (i+1 >= argc) return false;
        const char *name = argv[i], *value = argv[i+1];
        if (!strcmp(name, "--period-ms") && !period_set) {
            if (!*value || value[strspn(value, "0123456789")]) return false;
            errno = 0;
            unsigned long n = strtoul(value, NULL, 10);
            if (errno || n < SG_MIN_MS || n > SG_MAX_MS) return false;
            s->period_ms = (unsigned)n;
            period_set = true;
        } else if (!strcmp(name, "--phase") && !s->aligned && !strcmp(value, "aligned")) {
            s->aligned = true;
        } else if (!strcmp(name, "--input") && !s->input && value[0] == '/') {
            s->input = value;
        } else if (!strcmp(name, "--observe") && !s->observer && value[0] == '/') {
            s->observer = value;
        } else return false;
    }
    if (!s->input) s->input = "/proc/loadavg";
    return true;
}

static int connect_observer(const char *path)
{
    struct sockaddr_un address = {.sun_family=AF_UNIX};
    if (strlen(path) >= sizeof(address.sun_path)) { errno = ENAMETOOLONG; return -1; }
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd >= 0 && connect(fd, (const struct sockaddr *)&address, sizeof(address)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool read_sample(const char *path, double *value)
{
    FILE *file = fopen(path, "r");
    if (!file) return false;
    /* Read just the first field. Bound the token, require its delimiter or
     * EOF, and reject embedded NUL and partial reads before reporting work. */
    char token[64];
    size_t used = 0;
    int c;
    while ((c = fgetc(file)) != EOF && c != ' ' && c != '\t' && c != '\n') {
        if (!c || used == sizeof(token)-1) { fclose(file); return false; }
        token[used++] = (char)c;
    }
    bool complete = used && !ferror(file);
    if (fclose(file) || !complete) return false;
    token[used] = '\0';
    char *end;
    errno = 0;
    *value = strtod(token, &end);
    return !errno && isfinite(*value) && end == token+used;
}

static bool publish(int fd, uint64_t sequence, double value)
{
    char message[96];
    int n = snprintf(message, sizeof(message), "%ld %" PRIu64 " %.17g",
                     (long)getpid(), sequence, value);
    if (n <= 0 || (size_t)n >= sizeof(message)) return false;
    ssize_t sent;
    do { sent = send(fd, message, (size_t)n, MSG_NOSIGNAL); } while (sent < 0 && errno == EINTR);
    return sent == n;
}

static bool monotonic(uint64_t *now)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) return false;
    *now = (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
    return true;
}

int main(int argc, char **argv)
{
    struct settings s = {.period_ms=250};
    if (!options(argc, argv, &s)) return 2;
    const char *env = getenv("SVCGUARD_HEALTH_FD");
    int type;
    socklen_t size = sizeof(type);
    struct stat st;
    if (!env || strcmp(env, "3") || getsockopt(3, SOL_SOCKET, SO_TYPE, &type, &size) < 0 ||
        type != SOCK_SEQPACKET || stat(s.input, &st) < 0 ||
        !(S_ISREG(st.st_mode) || S_ISFIFO(st.st_mode))) return 1;
    int observer = s.observer ? connect_observer(s.observer) : -1;
    if (s.observer && observer < 0) return 1;

    struct health_packet p = {.kind=HEALTH_READY};
    if (!monotonic(&p.sample_ns) || health_send(3, &p) != 1) return 1;
    uint64_t period = s.period_ms * UINT64_C(1000000), next = p.sample_ns;
    /* Let periodic readers share a wakeup boundary without sharing state.
     * The first reading is due on the next monotonic period boundary. */
    if (s.aligned) next -= next % period;
    p.kind = HEALTH_PROGRESS;
    while (p.sequence < UINT64_MAX) {
        if (next > UINT64_MAX-period) return 1;
        next += period;
        struct timespec at = {.tv_sec=(time_t)(next / UINT64_C(1000000000)),
                              .tv_nsec=(long)(next % UINT64_C(1000000000))};
        int rc;
        do { rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL); } while (rc == EINTR);
        double value;
        if (rc || !read_sample(s.input, &value)) return 1;
        ++p.sequence;
        if (observer >= 0 && !publish(observer, p.sequence, value)) return 1;
        if (!monotonic(&p.sample_ns) || health_send(3, &p) < 0) return 1;
        /* Skip whole missed periods instead of replaying overdue samples. */
        if (p.sample_ns > next) next += ((p.sample_ns-next)/period)*period;
    }
    return 1;
}
