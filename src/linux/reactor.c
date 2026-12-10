#define _GNU_SOURCE
#include "reactor.h"
#include "operator.h"
#include "../core/events.h"
#include "child.h"
#include "../core/watchdog.h"
#include "runtime.h"
#include "../config/config.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct service {
    struct lc_service model;
    struct worker worker;
    struct setup_error last_setup;
    struct watchdog watch;
    const char *health_fault;
    uint64_t retries, closed_due_ns;
    unsigned full_passes;
};
struct supervisor {
    const struct config *cfg;
    struct service services[SG_SERVICES];
    struct runtime_dir runtime;
    struct ctl_server control;
    struct event_ring events;
    int epoll_fd, signal_fd, timer_fd, log_fd;
    size_t first_health;
    uint64_t armed_due_ns, max_timer_lag_ns;
    bool stopping, ownership_uncertain;
};

static int now_ns(uint64_t *now)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return -1;
    *now = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
    return 0;
}

static int log_sink(void)
{
    struct stat st;
    if (fstat(2, &st) < 0 || (!S_ISFIFO(st.st_mode) && !isatty(2)))
        return -1;
    /* Opening an independent description avoids changing the caller's flags. */
    return open("/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
}

static const char *state_name(enum lc_state state)
{
    static const char *const names[] = {"STOPPED","STARTING","RUNNING","STOPPING","BACKOFF","FAILED"};
    return names[state];
}

static const char *cause_name(enum lc_cause cause)
{
    static const char *const names[] = {"none","completed","bad_exit","signal_exit","early_exit",
        "setup_transient","setup_permanent","startup_timeout","watchdog_timeout","protocol_error",
        "operator_stop","operator_restart","shutdown"};
    return names[cause];
}

static int record(struct supervisor *d, size_t i, const char *event, pid_t pid,
                  struct setup_error error, uint64_t gen, bool mirror)
{
    const struct lc_service *s = &d->services[i].model;
    enum lc_cause cause = s->stopping_cause != LC_NO_CAUSE ? s->stopping_cause : s->last_cause;
    char fields[EVENT_FIELDS];
    int n = snprintf(fields, sizeof(fields),
        "service=%s generation=%" PRIu64 " event=%s state=%s pid=%ld cause=%s "
        "stage=%s errno=%d exit=%d signal=%u revision=%" PRIu64 " desired=%s time_ns=%" PRIu64
        " state_generation=%" PRIu64 " health_fault=%s sample_ns=%" PRIu64,
        d->cfg->services[i].name, gen, event, state_name(s->state), (long)pid, cause_name(cause),
        worker_stage_name(error.stage), error.number,
        s->last_end.wait_kind == LC_EXIT_CODE ? (int)s->last_end.wait_value : -1,
        s->last_end.wait_kind == LC_EXIT_SIGNAL ? s->last_end.wait_value : 0,
        s->revision, s->desired_up ? "UP" : "DOWN", s->last_event_ns, s->generation,
        d->services[i].health_fault ? d->services[i].health_fault : "none", d->services[i].watch.last_ns);
    if (n < 0 || (size_t)n >= sizeof(fields) || !event_append(&d->events, fields)) {
        errno = EOVERFLOW;
        return -1;
    }
    if (mirror && d->log_fd >= 0) {
        char line[EVENT_FIELDS + 10];
        n = snprintf(line, sizeof(line), "svcguard %s\n", fields);
        /* The event is already in the ring. Keep the console mirror best-effort. */
        if (n > 0 && (size_t)n < sizeof(line)) {
            ssize_t written = write(d->log_fd, line, (size_t)n);
            if (written != n) return 0;
        }
    }
    return 0;
}

static int report(struct supervisor *d, size_t i, const char *event)
{
    const struct service *s = &d->services[i];
    return record(d, i, event, s->worker.pid, s->worker.error, s->model.generation, true);
}

static int transition(struct supervisor *d, size_t i, struct lc_event e, uint64_t now,
                      enum lc_decision *decision)
{
    struct service *s = &d->services[i];
    struct lc_result r = lc_step(&s->model, &e, now);
    if (decision) *decision = r.decision;
    if (r.decision != LC_APPLIED) {
        if (decision || r.decision == LC_UNCHANGED) return 0;
        errno = EPROTO; return -1;
    }
    if (e.kind == LC_FINISHED &&
        record(d, i, "finished", s->worker.pid, s->worker.error, e.generation, true) < 0)
        return -1;
    if (r.effect == LC_SPAWN) {
        wd_begin(&s->watch, &d->cfg->services[i], s->model.launch_ns, s->model.timer.due_ns);
        s->health_fault = NULL;
        s->full_passes = 0;
        s->closed_due_ns = 0;
    }
    const char *action = NULL;
    switch (e.kind) {
    case LC_START: action = "start"; break;
    case LC_STOP: action = "stop"; break;
    case LC_RESTART: action = "restart"; break;
    case LC_SHUTDOWN: action = "shutdown"; break;
    case LC_TIMER_FIRED:
        if (r.effect == LC_SPAWN) {
            action = "retry";
            ++s->retries;
        }
        break;
    default: break;
    }
    if (action && record(d, i, action, s->worker.pid, s->worker.error, s->model.generation, false) < 0)
        return -1;
    if (r.effect == LC_SEND_TERM || r.effect == LC_SEND_KILL) {
        int sig = r.effect == LC_SEND_TERM ? SIGTERM : SIGKILL;
        if (s->worker.collected) return 0;
        if (worker_signal(&s->worker, sig) < 0 && errno != ESRCH) return -1;
        worker_close_health(&s->worker);
        s->closed_due_ns = 0;
        return report(d, i, sig == SIGTERM ? "term" : "kill");
    }
    return 0;
}

static int apply(struct supervisor *d, size_t i, struct lc_event e, uint64_t now)
{
    return transition(d, i, e, now, NULL);
}

static int signals(struct supervisor *d)
{
    struct signalfd_siginfo info[8];
    bool stop = false;
    ssize_t n;
    do { n = read(d->signal_fd, info, sizeof(info)); } while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EAGAIN) return 0;
    if (n <= 0 || (size_t)n % sizeof(*info)) { if (n >= 0) errno = EIO; return -1; }
    for (size_t j = 0; j < (size_t)n / sizeof(*info); ++j)
        if (info[j].ssi_signo == SIGTERM || info[j].ssi_signo == SIGINT)
            stop = true;
    if (!stop || d->stopping) return 0;
    d->stopping = true;
    uint64_t now;
    if (now_ns(&now) < 0) return -1;
    for (size_t i = 0; i < d->cfg->count; ++i)
        if (apply(d, i, (struct lc_event){.kind = LC_SHUTDOWN}, now) < 0)
            return -1;
    return 0;
}

static int finish(struct supervisor *d, size_t i, enum lc_wait_kind kind, unsigned value)
{
    struct service *s = &d->services[i];
    struct setup_error error = s->worker.error;
    uint64_t now;
    if (now_ns(&now) < 0) return -1;
    struct lc_event e = {.kind = LC_FINISHED, .generation = s->model.generation,
        .data.end = {kind, value, worker_error_type(error), error.number}};
    int rc = apply(d, i, e, now);
    worker_close(&s->worker);
    s->closed_due_ns = 0;
    s->last_setup = error;
    return rc;
}

static bool any_children(const struct supervisor *d)
{
    for (size_t i = 0; i < d->cfg->count; ++i)
        if (d->services[i].worker.pid > 0) return true;
    return false;
}

static int evidence(struct supervisor *d, size_t i, enum lc_event_kind kind,
                    uint64_t sample, uint64_t now)
{
    struct service *s = &d->services[i];
    if (s->model.state != LC_STARTING) return 0;
    struct lc_event e = {.kind=kind, .generation=s->model.generation, .data.sampled_ns=sample};
    if (apply(d, i, e, now) < 0) return -1;
    return s->model.state == LC_RUNNING && !s->worker.collected ? report(d, i, "running") : 0;
}

/* READY can reach the receiver between checking the exec pipe and reading
 * the socket. execve already closed the writer before application code ran. */
static int mark_ready(struct supervisor *d, size_t i, uint64_t sample, uint64_t now)
{
    struct service *s = &d->services[i];
    if (!s->model.exec_ok) {
        if (worker_handshake(&s->worker) < 0) return -1;
        if (s->worker.pipe_fd >= 0 || s->worker.error.stage != SPAWN_OK) {
            errno = EPROTO;
            return -1;
        }
        if (evidence(d, i, LC_EXEC_OK, sample, now) < 0) return -1;
    }
    return evidence(d, i, LC_READY, sample, now);
}

static int health_pass(struct supervisor *d, size_t i, bool *backlog);

static int reap(struct supervisor *d)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid == 0) return 0;
        if (pid < 0) {
            if (errno == EINTR) continue;
            if (errno == ECHILD && !any_children(d)) return 0;
            d->ownership_uncertain = true;
            return -1;
        }
        size_t i = 0;
        while (i < d->cfg->count && d->services[i].worker.pid != pid) ++i;
        if (i == d->cfg->count) { d->ownership_uncertain = true; errno = ECHILD; return -1; }
        if (!WIFEXITED(status) && !WIFSIGNALED(status)) continue;
        struct worker *w = &d->services[i].worker;
        /* Child is collected. Its sole writer is closed, even if epoll
         * delivered SIGCHLD before the error-pipe notification. */
        if (worker_handshake(w) < 0 || w->pipe_fd >= 0) {
            worker_close(w); errno = EPROTO; return -1;
        }
        w->collected = true;
        if (WIFEXITED(status)) {
            /* A short-lived application can send READY and exit before its
             * first wake. Reconcile queued startup evidence before FINISHED.
             * A collected process needs neither a signal nor an EOF timer. */
            bool backlog = false;
            if (WEXITSTATUS(status) == 0 && d->services[i].model.state == LC_STARTING &&
                health_pass(d, i, &backlog) < 0) return -1;
            if (finish(d, i, LC_EXIT_CODE, (unsigned)WEXITSTATUS(status)) < 0) return -1;
        } else if (finish(d, i, LC_EXIT_SIGNAL, (unsigned)WTERMSIG(status)) < 0)
            return -1;
    }
}

static int spawn_pending(struct supervisor *d, size_t i)
{
    struct service *s = &d->services[i];
    if (s->model.slot != LC_SPAWN_PENDING || s->worker.pid) return 0;
    if (signals(d) < 0) return -1;
    if (s->model.state != LC_STARTING)
        return finish(d, i, LC_NO_WAIT_STATUS, 0);
    worker_spawn(&s->worker, &d->cfg->services[i], d->epoll_fd);
    if (!s->worker.pid)
        return finish(d, i, LC_NO_WAIT_STATUS, 0);
    if (s->worker.rollback) {
        if (worker_signal(&s->worker, SIGKILL) < 0 && errno != ESRCH)
            return -1;
        return 0;
    }
    /* Process shutdown queued during fork before delivering the attachment. */
    if (signals(d) < 0) return -1;
    uint64_t now;
    if (now_ns(&now) < 0) return -1;
    struct lc_event e = {.kind = LC_ATTACHED, .generation = s->model.generation};
    if (apply(d, i, e, now) < 0) return -1;
    if (worker_release(&s->worker, s->model.state == LC_STARTING) < 0) return -1;
    return report(d, i, "attached");
}

static int health_failure(struct supervisor *d, size_t i, const char *reason,
                          enum lc_event_kind kind, uint64_t now)
{
    struct service *s = &d->services[i];
    s->health_fault = reason;
    return apply(d, i, (struct lc_event){.kind=kind, .generation=s->model.generation}, now);
}

enum { HEALTH_BUDGET = 8, MAX_FULL_PASSES = 4 };

static int health_pass(struct supervisor *d, size_t i, bool *backlog)
{
    struct service *s = &d->services[i];
    if (s->worker.error.stage != SPAWN_OK) worker_close_health(&s->worker);
    if (s->worker.health_fd < 0) return 0;
    for (unsigned n = 0; n < HEALTH_BUDGET; ++n) {
        struct health_packet p;
        enum health_read result = health_receive(s->worker.health_fd, &p);
        if (result == HR_EMPTY) { s->full_passes = 0; return 0; }
        uint64_t now;
        if (result == HR_ERROR || now_ns(&now) < 0) return -1;
        if (result == HR_CLOSED) {
            if (s->worker.collected) return 0;
            /* Linux may close a task's files just before publishing wait
             * status. Give the sole reaper one bounded arbitration window. */
            worker_close_health(&s->worker);
            const uint64_t arbitration_ns = UINT64_C(20000000);
            s->closed_due_ns = now > UINT64_MAX-arbitration_ns ? UINT64_MAX : now+arbitration_ns;
            return 0;
        }
        if (result == HR_INVALID)
            return health_failure(d, i, "malformed", LC_BAD_PROTOCOL, now);
        enum wd_result accepted = wd_accept(&s->watch, &p, now);
        if (accepted == WD_INVALID)
            return health_failure(d, i, "invalid_sample", LC_BAD_PROTOCOL, now);
        if (accepted == WD_LATE) {
            if (p.kind == HEALTH_READY)
                return evidence(d, i, LC_READY, p.sample_ns, now);
            return health_failure(d, i, "late_sample", LC_HEALTH_EXPIRED, now);
        }
        if (accepted == WD_READY && mark_ready(d, i, p.sample_ns, now) < 0)
            return -1;
    }
    if (s->worker.collected) return 0;
    /* Peek one byte without consuming a ninth packet or any passed FDs. */
    char byte;
    ssize_t more;
    do { more = recv(s->worker.health_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT); }
    while (more < 0 && errno == EINTR);
    if (more > 0) {
        *backlog = true;
        if (++s->full_passes >= MAX_FULL_PASSES) {
            uint64_t now;
            if (now_ns(&now) < 0) return -1;
            return health_failure(d, i, "overrun", LC_BAD_PROTOCOL, now);
        }
    } else {
        if (more < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNRESET) return -1;
        s->full_passes = 0;
    }
    return 0;
}

static int timers_and_pipes(struct supervisor *d)
{
    uint64_t ticks;
    ssize_t n;
    do { n = read(d->timer_fd, &ticks, sizeof(ticks)); } while (n < 0 && errno == EINTR);
    if (n != sizeof(ticks) && !(n < 0 && errno == EAGAIN)) return -1;
    if (n == sizeof(ticks) && d->armed_due_ns) {
        uint64_t now;
        if (now_ns(&now) < 0) return -1;
        if (now > d->armed_due_ns && now - d->armed_due_ns > d->max_timer_lag_ns)
            d->max_timer_lag_ns = now - d->armed_due_ns;
    }
    size_t first = d->first_health;
    d->first_health = (first + 1) % d->cfg->count;
    for (size_t offset = 0; offset < d->cfg->count; ++offset) {
        size_t i = (first + offset) % d->cfg->count;
        struct service *s = &d->services[i];
        int eof = worker_handshake(&s->worker);
        bool backlog = false;
        uint64_t now;
        if (eof < 0 || health_pass(d, i, &backlog) < 0 || now_ns(&now) < 0) return -1;
        if (eof) {
            uint64_t by = s->model.ready ? s->model.ready_sample_ns : now;
            if (evidence(d, i, LC_EXEC_OK, by, now) < 0) return -1;
        }
        if (s->closed_due_ns) {
            if (now < s->closed_due_ns) continue;
            if (health_failure(d, i, "channel_closed", LC_BAD_PROTOCOL, now) < 0) return -1;
        } else if (!backlog && s->model.needs_ready &&
                   s->model.state == LC_RUNNING && now >= s->watch.deadline_ns) {
            if (health_failure(d, i, "no_progress", LC_HEALTH_EXPIRED, now) < 0) return -1;
        }
        if (s->model.timer.kind != LC_NO_TIMER && now >= s->model.timer.due_ns) {
            struct lc_event e = {.kind = LC_TIMER_FIRED, .generation = s->model.generation,
                                 .data.timer = s->model.timer};
            if (apply(d, i, e, now) < 0) return -1;
            if (s->model.reap_overdue && report(d, i, "reap_overdue") < 0) return -1;
        }
    }
    return 0;
}

struct deadline { const char *kind; uint64_t ns; };

static struct deadline next_deadline(const struct service *s)
{
    static const char *const names[] = {"none","startup","grace","reap","retry"};
    if (s->closed_due_ns) return (struct deadline){"channel_close", s->closed_due_ns};
    if (s->model.needs_ready && s->model.state == LC_RUNNING)
        return (struct deadline){"progress", s->watch.deadline_ns};
    return (struct deadline){names[s->model.timer.kind], s->model.timer.due_ns};
}

static int wait_events(struct supervisor *d)
{
    uint64_t first = ctl_server_deadline(&d->control);
    bool armed = first != UINT64_MAX;
    for (size_t i = 0; i < d->cfg->count; ++i) {
        const struct service *s = &d->services[i];
        /* Reaping after the spawn pass may have reserved a replacement. */
        if (s->model.slot == LC_SPAWN_PENDING && !s->worker.pid) return 0;
        struct deadline next = next_deadline(s);
        if (next.ns && (!armed || next.ns < first)) { first = next.ns; armed = true; }
    }
    struct itimerspec t = {0};
    if (armed) {
        t.it_value.tv_sec = (time_t)(first / 1000000000);
        t.it_value.tv_nsec = (long)(first % 1000000000);
    }
    if (timerfd_settime(d->timer_fd, TFD_TIMER_ABSTIME, &t, NULL) < 0) return -1;
    d->armed_due_ns = armed ? first : 0;
    /* Readiness only wakes the owner. The next pass inspects the bounded
     * current table, so a retired FD number can never address a new run. */
    struct epoll_event wake[8];
    int n;
    do { n = epoll_wait(d->epoll_fd, wake, 8, -1); } while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : 0;
}

static int capacity(const struct config *cfg)
{
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) < 0) return -1;
    DIR *fds = opendir("/proc/self/fd");
    if (!fds) return -1;
    size_t open_count = 0;
    errno = 0;
    struct dirent *entry;
    while ((entry = readdir(fds)))
        if (entry->d_name[0] != '.') ++open_count;
    int error = errno;
    closedir(fds);
    if (error) { errno = error; return -1; }
    size_t monitored = 0;
    for (size_t i = 0; i < cfg->count; ++i) monitored += cfg->services[i].health != HEALTH_PROCESS;
    if (limit.rlim_cur < open_count + 2*cfg->count + monitored + 8 + CTL_CLIENTS + 3 +
        (monitored ? 2u : 0u)) { errno = EMFILE; return -1; }
    return 0;
}

static int setup(struct supervisor *d, const char *path)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM); sigaddset(&mask, SIGINT); sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) return -1;
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0 ||
        sigaction(SIGINT, &action, NULL) < 0) return -1;
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL) < 0) return -1;
    for (size_t i = 0; i < d->cfg->count; ++i) {
        const struct service_config *cfg = &d->cfg->services[i];
        if (!lc_init(&d->services[i].model, cfg)) { errno = EINVAL; return -1; }
    }
    if (capacity(d->cfg) < 0 || worker_kernel_check() < 0 ||
        !runtime_acquire(&d->runtime, path)) return -1;
    d->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    d->signal_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    d->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct epoll_event wake = {.events = EPOLLIN};
    if (d->epoll_fd < 0 || d->signal_fd < 0 || d->timer_fd < 0 ||
        epoll_ctl(d->epoll_fd, EPOLL_CTL_ADD, d->signal_fd, &wake) < 0 ||
        epoll_ctl(d->epoll_fd, EPOLL_CTL_ADD, d->timer_fd, &wake) < 0)
        return -1;
    if (ctl_server_open(&d->control, &d->runtime, d->epoll_fd) < 0) return -1;
    d->log_fd = log_sink();
    return 0;
}

static int event_reply(const struct supervisor *d, const struct ctl_request *r, char *reply)
{
    const struct event_ring *ring = &d->events;
    const char *fields;
    enum event_position position = event_after(ring, r->number, &fields);
    uint64_t oldest = event_oldest(ring);
    const char *type = "OK EVENT";
    if (strcmp(r->instance, "-") && strcmp(r->instance, d->runtime.instance)) type = "ERR CONFLICT";
    else if (position == EVENT_FUTURE) type = "ERR BAD_CURSOR";
    else if (position == EVENT_END) type = "OK END";
    else if (position == EVENT_GAP) type = "OK GAP";
    int n = snprintf(reply, CTL_FRAME+1, "%s instance=%s oldest=%" PRIu64
                     " newest=%" PRIu64 " overwritten=%" PRIu64, type, d->runtime.instance,
                     oldest, ring->newest, oldest ? oldest - 1 : 0);
    if (n < 0 || n > CTL_FRAME) return -1;
    if (!strcmp(type, "OK EVENT")) {
        size_t space = CTL_FRAME+1 - (size_t)n;
        int extra = snprintf(reply+n, space, " sequence=%" PRIu64 " %s", r->number+1, fields);
        if (extra < 0 || (size_t)extra >= space) return -1;
    }
    return 0;
}

static int handle_request(void *context, const struct ctl_request *r, char *reply, uint64_t now)
{
    struct supervisor *d = context;
    if (r->verb == CTL_EVENT) return event_reply(d, r, reply);
    size_t i = 0;
    while (i < d->cfg->count && strcmp(d->cfg->services[i].name, r->name)) ++i;
    if (i == d->cfg->count) { strcpy(reply, "ERR NOT_FOUND"); return 0; }
    const struct service *service = &d->services[i];
    const struct lc_service *m = &service->model;
    const struct service_config *cfg = &d->cfg->services[i];
    const char *id = d->runtime.instance;
    int n;
    if (r->verb == CTL_STATUS) {
        static const char *const modes[] = {"process","fixed","adaptive"};
        const struct watchdog *w = &service->watch;
        bool monitoring = m->needs_ready && m->state == LC_RUNNING;
        char age[24] = "none";
        if (monitoring && w->sequence) snprintf(age, sizeof(age), "%" PRIu64, now-w->last_ns);
        const char *evidence = "none";
        if (m->exec_ok) evidence = m->needs_ready ? "exec" : "process_only";
        if (m->ready) evidence = w->sequence ? "progress" : "ready";
        struct deadline next = next_deadline(service);
        n = snprintf(reply, CTL_FRAME+1, "OK STATUS instance=%s service=%s revision=%" PRIu64
            " desired=%s state=%s generation=%" PRIu64 " pid=%ld health=%s evidence=%s"
            " cause=%s stopping_cause=%s last_generation=%" PRIu64 " stage=%s errno=%d exit=%d signal=%u"
            " retry_count=%" PRIu64 " failure_count=%u deadline_kind=%s deadline_ns=%" PRIu64
            " progress_age_ns=%s reap_overdue=%u progress_sequence=%" PRIu64 " sample_ns=%" PRIu64
            " missed=%" PRIu64 " ignored=%" PRIu64 " window=%u interval_ms=%u health_fault=%s"
            " control_pressure=%" PRIu64 " max_timer_lag_ns=%" PRIu64, id, cfg->name, m->revision,
            m->desired_up ? "UP" : "DOWN", state_name(m->state), m->generation,
            (long)service->worker.pid, modes[cfg->health], evidence,
            cause_name(m->last_cause), cause_name(m->stopping_cause), m->last_finished_generation,
            worker_stage_name(service->last_setup.stage), m->last_end.error_number,
            m->last_end.wait_kind == LC_EXIT_CODE ? (int)m->last_end.wait_value : -1,
            m->last_end.wait_kind == LC_EXIT_SIGNAL ? m->last_end.wait_value : 0,
            service->retries, m->failure_count, next.kind, next.ns, age, (unsigned)m->reap_overdue,
            w->sequence, w->last_ns, w->missed, w->ignored, w->count,
            m->needs_ready ? w->interval_ms : 0, service->health_fault ? service->health_fault : "none",
            d->control.pressure_count, d->max_timer_lag_ns);
    } else {
        const char *response;
        if (strcmp(r->instance, id) || r->number != m->revision) response = "ERR CONFLICT";
        else if (r->verb != CTL_STOP && d->stopping) response = "ERR SHUTTING_DOWN";
        else {
            enum lc_event_kind kind = LC_START;
            if (r->verb == CTL_STOP) kind = LC_STOP;
            if (r->verb == CTL_RESTART) kind = LC_RESTART;
            struct lc_event e = {.kind=kind, .data.expected_revision=r->number};
            enum lc_decision result;
            if (transition(d, i, e, now, &result) < 0) return -1;
            static const char *const decisions[] = {"OK ACCEPTED","OK UNCHANGED","ERR CONFLICT",
                "ERR BUSY","ERR INVALID_STATE","ERR SHUTTING_DOWN","ERR BAD_REQUEST","ERR LIMIT"};
            response = decisions[result];
        }
        n = snprintf(reply, CTL_FRAME+1, "%s instance=%s revision=%" PRIu64, response, id, m->revision);
    }
    if (n < 0 || n > CTL_FRAME) { errno = EOVERFLOW; return -1; }
    return 0;
}

static int run(struct supervisor *d)
{
    uint64_t now;
    if (now_ns(&now) < 0 || signals(d) < 0) return -1;
    for (size_t i = 0; !d->stopping && i < d->cfg->count; ++i)
        if (d->cfg->services[i].autostart &&
            apply(d, i, (struct lc_event){.kind = LC_START}, now) < 0) return -1;
    for (;;) {
        if (signals(d) < 0 || reap(d) < 0 || now_ns(&now) < 0 ||
            ctl_server_pass(&d->control, now, handle_request, d) < 0 ||
            timers_and_pipes(d) < 0) return -1;
        for (size_t i = 0; i < d->cfg->count; ++i)
            if (spawn_pending(d, i) < 0) return -1;
        /* Shutdown checks between forks may have consumed a coalesced SIGCHLD. */
        if (reap(d) < 0) return -1;
        if (d->stopping && !any_children(d)) return 0;
        if (wait_events(d) < 0) return -1;
    }
}

static void emergency_cleanup(struct supervisor *d)
{
    for (size_t i = 0; i < d->cfg->count; ++i) {
        struct worker *w = &d->services[i].worker;
        if (w->pid && (!d->ownership_uncertain || w->pidfd >= 0))
            (void)worker_signal(w, SIGKILL);
    }
    /* Keep the dirty marker if independent confirmation of collection fails. */
    for (unsigned tries = 0; tries < 100 && any_children(d); ++tries) {
        for (size_t i = 0; i < d->cfg->count; ++i) {
            struct worker *w = &d->services[i].worker;
            if (w->pid && waitpid(w->pid, NULL, WNOHANG) == w->pid)
                worker_close(w);
        }
        if (any_children(d))
            (void)nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
    }
}

int supervisor_run(const struct config *config, const char *path)
{
    struct supervisor *d = calloc(1, sizeof(*d));
    if (!d) { perror("supervisor allocation"); return 1; }
    d->cfg = config;
    d->runtime = (struct runtime_dir){.dir=-1, .lock=-1, .marker=-1, .socket_node=-1};
    d->epoll_fd = d->signal_fd = d->timer_fd = d->log_fd = -1;
    ctl_server_init(&d->control);
    for (size_t i = 0; i < config->count; ++i) worker_init(&d->services[i].worker);
    int rc = setup(d, path);
    if (rc < 0) perror("svcguard startup");
    else if ((rc = run(d)) < 0) {
        int error = errno;
        emergency_cleanup(d);
        errno = error;
        perror("svcguard reactor");
    }
    bool clean = !any_children(d) && !d->ownership_uncertain;
    for (size_t i = 0; i < config->count; ++i) worker_close(&d->services[i].worker);
    ctl_server_close(&d->control);
    if (d->epoll_fd >= 0) close(d->epoll_fd);
    if (d->signal_fd >= 0) close(d->signal_fd);
    if (d->timer_fd >= 0) close(d->timer_fd);
    if (d->log_fd >= 0) close(d->log_fd);
    if (!runtime_release(&d->runtime, clean)) { perror("svcguard runtime cleanup"); rc = -1; }
    free(d);
    return rc < 0 ? 1 : 0;
}
