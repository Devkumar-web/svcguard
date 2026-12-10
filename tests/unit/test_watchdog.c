#include "../../src/core/watchdog.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MS UINT64_C(1000000)

static struct watchdog begin(enum health_mode mode, unsigned baseline)
{
    struct service_config c = {.health=mode, .timeout_ms=baseline};
    struct watchdog w;
    wd_begin(&w, &c, MS, 10*MS);
    return w;
}

static enum wd_result offer(struct watchdog *w, enum health_kind kind, uint64_t seq,
                            uint64_t sample, uint64_t now)
{
    struct health_packet p = {kind, seq, sample};
    return wd_accept(w, &p, now);
}

static void step(struct watchdog *w, uint64_t delta)
{
    uint64_t sample = w->last_ns + delta;
    assert(offer(w, HEALTH_PROGRESS, w->sequence+1, sample, sample) == WD_PROGRESS);
}

static void parser(void)
{
    struct health_packet p;
    const char *bad[] = {"", "V1 READY", "V1 READY  1", "V1 READY -1", "V1 READY 1 ",
        "V1 READY +1", "V1 READY 0\n", "V2 READY 1", "V1 PROGRESS 0 1",
        "V1 PROGRESS 1 2 3", "V1 PROGRESS 1 18446744073709551616",
        "V1 PROGRESS 18446744073709551616 0", "V1 READY \xff", "V1\tREADY 1"};
    for (size_t i=0; i < sizeof(bad)/sizeof(*bad); ++i)
        assert(!health_parse(bad[i], strlen(bad[i]), &p));
    const char nul[] = "V1 READY 1\0junk";
    assert(!health_parse(nul, sizeof(nul)-1, &p));
    char edge[HEALTH_FRAME+1] = "V1 READY ";
    memset(edge+9, '0', sizeof(edge)-9);
    assert(health_parse(edge, HEALTH_FRAME, &p) && p.sample_ns == 0);
    assert(!health_parse(edge, sizeof(edge), &p));
    const char max[] = "V1 PROGRESS 18446744073709551615 18446744073709551615";
    assert(health_parse(max, sizeof(max)-1, &p) && p.sequence == UINT64_MAX && p.sample_ns == UINT64_MAX);
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, fd) == 0);
    assert(health_receive(fd[1], &p) == HR_EMPTY);
    assert(health_send(fd[0], &p) == 1 && health_receive(fd[1], &p) == HR_PACKET);
    assert(p.kind == HEALTH_PROGRESS && p.sequence == UINT64_MAX);
    assert(send(fd[0], edge, sizeof(edge), 0) == sizeof(edge));
    assert(health_receive(fd[1], &p) == HR_INVALID);
    int rc;
    do { rc = health_send(fd[0], &p); } while (rc == 1);
    assert(rc == 0);
    close(fd[1]);
    assert(health_send(fd[0], &p) == -1);
    close(fd[0]);
}

static void timing(void)
{
    struct watchdog w = begin(HEALTH_FIXED, 10);
    assert(offer(&w, HEALTH_PROGRESS, 1, MS, MS) == WD_INVALID);
    assert(offer(&w, HEALTH_READY, 0, MS-1, MS) == WD_INVALID);
    assert(offer(&w, HEALTH_READY, 0, MS+1, MS) == WD_INVALID);
    assert(offer(&w, HEALTH_READY, 0, 10*MS+1, 11*MS) == WD_LATE);
    assert(offer(&w, HEALTH_READY, 0, 10*MS, 100*MS) == WD_READY);
    assert(w.deadline_ns == 20*MS);
    assert(offer(&w, HEALTH_READY, 0, 11*MS, 100*MS) == WD_IGNORE);
    assert(offer(&w, HEALTH_PROGRESS, 1, 10*MS, 100*MS) == WD_IGNORE);
    assert(offer(&w, HEALTH_PROGRESS, 4, 20*MS, 100*MS) == WD_PROGRESS);
    assert(w.missed == 3 && w.deadline_ns == 30*MS);
    assert(offer(&w, HEALTH_PROGRESS, 4, 29*MS, 100*MS) == WD_IGNORE);
    assert(offer(&w, HEALTH_PROGRESS, 3, 29*MS, 100*MS) == WD_IGNORE);
    assert(offer(&w, HEALTH_PROGRESS, 5, 19*MS, 100*MS) == WD_IGNORE);
    assert(offer(&w, HEALTH_PROGRESS, 5, 30*MS+1, 100*MS) == WD_LATE);
    assert(w.deadline_ns == 30*MS && w.last_ns == 20*MS && w.sequence == 4 && w.ignored == 5);
    for (int i=0; i<40; ++i) step(&w, MS);
    assert(w.interval_ms == 10 && w.count == 0);
    struct service_config c = {.health=HEALTH_ADAPTIVE, .timeout_ms=60000};
    wd_begin(&w, &c, UINT64_MAX-1, UINT64_MAX);
    assert(!w.ready && !w.sequence && !w.missed && !w.ignored && !w.count);
    assert(offer(&w, HEALTH_READY, 0, UINT64_MAX-1, UINT64_MAX) == WD_READY);
    assert(offer(&w, HEALTH_PROGRESS, UINT64_MAX, UINT64_MAX, UINT64_MAX) == WD_PROGRESS);
    assert(w.deadline_ns == UINT64_MAX && w.missed == UINT64_MAX-1);
}

static void adaptive(void)
{
    struct watchdog w = begin(HEALTH_ADAPTIVE, 101);
    assert(offer(&w, HEALTH_READY, 0, MS, MS) == WD_READY);
    step(&w, MS);
    for (int i=0; i<30; ++i) step(&w, MS);
    step(&w, 40*MS+1);
    assert(w.count == 31 && w.interval_ms == 101);
    uint64_t sample = w.last_ns+99*MS;
    assert(offer(&w, HEALTH_PROGRESS, w.sequence+3, sample, sample) == WD_PROGRESS);
    assert(w.count == 31 && w.missed == 2 && w.interval_ms == 101);
    step(&w, 50*MS);
    assert(w.count == 32 && w.interval_ms == 61); /* p95 = 40 ms + 1 ns. */
    for (int i=0; i<32; ++i) step(&w, MS);
    assert(w.interval_ms == 51); /* ceil(101/2), old outliers evicted. */
    for (unsigned i=0; i<100; ++i) step(&w, w.interval_ms*MS);
    assert(w.interval_ms == 202);
    assert(w.deadline_ns == w.last_ns + 202*MS);
}

int main(void)
{
    parser(); timing(); adaptive();
    puts("watchdog and health protocol boundary tests passed");
    return 0;
}
