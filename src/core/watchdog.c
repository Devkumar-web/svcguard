#include "watchdog.h"
#include <stdlib.h>
#include <string.h>

#define NS_PER_MS UINT64_C(1000000)

void wd_begin(struct watchdog *w, const struct service_config *cfg, uint64_t launch_ns,
              uint64_t startup_deadline_ns)
{
    *w = (struct watchdog){.launch_ns=launch_ns, .deadline_ns=startup_deadline_ns,
        .adaptive=cfg->health == HEALTH_ADAPTIVE, .baseline_ms=cfg->timeout_ms,
        .interval_ms=cfg->timeout_ms};
}

static int compare(const void *a, const void *b)
{
    uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
    return (left > right) - (left < right);
}

static void train(struct watchdog *w, uint64_t interval)
{
    w->intervals[w->next] = interval;
    w->next = (w->next + 1) % WD_WINDOW;
    if (w->count < WD_WINDOW) ++w->count;
    if (w->count < WD_WINDOW) return;
    uint64_t sorted[WD_WINDOW];
    memcpy(sorted, w->intervals, sizeof(sorted));
    qsort(sorted, WD_WINDOW, sizeof(sorted[0]), compare);
    uint64_t p95 = sorted[30];
    unsigned high = 2 * w->baseline_ms, low = (w->baseline_ms + 1) / 2;
    /* Clip first, so even the multiply and ceiling addition stay bounded. */
    if (p95 >= high * NS_PER_MS) { w->interval_ms = high; return; }
    uint64_t ms = (3*p95 + 2*NS_PER_MS-1) / (2*NS_PER_MS);
    w->interval_ms = ms < low ? low : ms > high ? high : (unsigned)ms;
}

enum wd_result wd_accept(struct watchdog *w, const struct health_packet *p, uint64_t now)
{
    if (p->sample_ns < w->launch_ns || p->sample_ns > now) return WD_INVALID;
    if (p->kind == HEALTH_PROGRESS && (!w->ready || !p->sequence)) return WD_INVALID;
    if ((p->kind == HEALTH_READY && w->ready) ||
        (w->ready && (p->sequence <= w->sequence || p->sample_ns <= w->last_ns))) {
        if (w->ignored < UINT64_MAX) ++w->ignored;
        return WD_IGNORE;
    }
    if (p->sample_ns > w->deadline_ns) return WD_LATE;
    if (p->kind == HEALTH_PROGRESS) {
        uint64_t skipped = p->sequence - w->sequence - 1;
        w->missed += skipped; /* Disjoint gaps bounded by the latest sequence. */
        if (w->adaptive && w->sequence && !skipped)
            train(w, p->sample_ns - w->last_ns);
        w->sequence = p->sequence;
    }
    w->ready = true;
    w->last_ns = p->sample_ns;
    uint64_t delay = w->interval_ms * NS_PER_MS;
    w->deadline_ns = w->last_ns > UINT64_MAX-delay ? UINT64_MAX : w->last_ns+delay;
    return p->kind == HEALTH_READY ? WD_READY : WD_PROGRESS;
}
