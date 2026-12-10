#ifndef SVCGUARD_WATCHDOG_H
#define SVCGUARD_WATCHDOG_H
#include "../config/config.h"
#include "../protocol/health.h"

enum { WD_WINDOW = 32 };
struct watchdog {
    uint64_t launch_ns, deadline_ns, last_ns, sequence, missed, ignored;
    uint64_t intervals[WD_WINDOW];
    unsigned count, next, baseline_ms, interval_ms;
    bool ready, adaptive;
};
enum wd_result { WD_READY, WD_PROGRESS, WD_IGNORE, WD_INVALID, WD_LATE };
void wd_begin(struct watchdog *w, const struct service_config *cfg, uint64_t launch_ns,
              uint64_t startup_deadline_ns);
enum wd_result wd_accept(struct watchdog *w, const struct health_packet *p, uint64_t now_ns);
#endif
