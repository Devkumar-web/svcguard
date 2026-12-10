#include "lifecycle.h"
#include "../config/config.h"

#define NS_PER_MS UINT64_C(1000000)
#define WINDOW_NS (UINT64_C(60000) * NS_PER_MS)

static struct lc_result decision(enum lc_decision value)
{
    return (struct lc_result){ .decision = value };
}

static struct lc_result emit(const struct lc_service *s, enum lc_effect effect)
{
    return (struct lc_result){ LC_APPLIED, effect, s->generation };
}

static void arm(struct lc_service *s, enum lc_timer_kind kind, uint64_t now, unsigned ms)
{
    uint64_t delay = ms * NS_PER_MS;
    s->timer = (struct lc_timer){ kind, now > UINT64_MAX - delay ? UINT64_MAX : now + delay };
}

static void disarm(struct lc_service *s)
{
    s->timer = (struct lc_timer){0};
}

bool lc_init(struct lc_service *s, const struct service_config *cfg)
{
    if (!s || !cfg || cfg->health < HEALTH_PROCESS || cfg->health > HEALTH_ADAPTIVE ||
        cfg->startup_ms < SG_MIN_MS || cfg->startup_ms > SG_MAX_MS ||
        cfg->stop_ms < SG_MIN_MS || cfg->stop_ms > SG_MAX_MS)
        return false;
    *s = (struct lc_service){
        .state = LC_STOPPED, .needs_ready = cfg->health != HEALTH_PROCESS,
        .startup_ms = cfg->startup_ms, .stop_ms = cfg->stop_ms
    };
    return true;
}

static struct lc_result launch(struct lc_service *s, uint64_t now)
{
    disarm(s);
    ++s->generation;
    s->state = LC_STARTING;
    s->slot = LC_SPAWN_PENDING;
    s->launch_ns = now;
    arm(s, LC_STARTUP_TIMER, now, s->startup_ms);
    return emit(s, LC_SPAWN);
}

static struct lc_result terminate(struct lc_service *s, enum lc_cause cause, uint64_t now)
{
    if (s->state == LC_STOPPING)
        return decision(LC_UNCHANGED);
    s->state = LC_STOPPING;
    s->stopping_cause = cause;
    if (s->slot == LC_SPAWN_PENDING) {
        /* A delayed spawn result still owes ATTACHED or a terminal rollback. */
        disarm(s);
        return decision(LC_APPLIED);
    }
    arm(s, LC_GRACE_TIMER, now, s->stop_ms);
    return emit(s, LC_SEND_TERM);
}

static struct lc_result request_down(struct lc_service *s, enum lc_cause cause, uint64_t now)
{
    s->desired_up = false;
    s->replace_after_reap = false;
    if (s->slot != LC_EMPTY && s->state != LC_STOPPING)
        return terminate(s, cause, now);
    if (s->state == LC_BACKOFF) {
        disarm(s);
        s->state = LC_STOPPED;
    }
    return decision(LC_APPLIED);
}

static void advance_revision(struct lc_service *s)
{
    if (s->revision < UINT64_MAX)
        ++s->revision;
}

static struct lc_result command(struct lc_service *s, const struct lc_event *e, uint64_t now)
{
    if (e->data.expected_revision != s->revision)
        return decision(LC_STALE);
    if (e->kind == LC_STOP) {
        if (!s->desired_up)
            return decision(LC_UNCHANGED);
        advance_revision(s);
        return request_down(s, LC_OPERATOR_STOP, now);
    }
    if (s->shutting_down)
        return decision(LC_SHUTTING_DOWN);
    if (e->kind == LC_START && s->desired_up && s->state != LC_FAILED)
        return decision(LC_UNCHANGED);
    if (e->kind == LC_RESTART) {
        if (s->state == LC_STOPPING || s->state == LC_BACKOFF)
            return decision(LC_BUSY);
        if (s->state != LC_STARTING && s->state != LC_RUNNING)
            return decision(LC_INVALID_STATE);
    }
    if (s->revision == UINT64_MAX || s->generation == UINT64_MAX)
        return decision(LC_LIMIT);
    advance_revision(s);
    s->desired_up = true;
    if (e->kind == LC_RESTART) {
        s->replace_after_reap = true;
        return terminate(s, LC_OPERATOR_RESTART, now);
    }
    s->failure_count = 0;
    if (s->state == LC_STOPPING) {
        s->replace_after_reap = true;
        return decision(LC_APPLIED);
    }
    return launch(s, now);
}

static struct lc_result attach(struct lc_service *s, uint64_t now)
{
    if (s->slot != LC_SPAWN_PENDING)
        return decision(LC_UNCHANGED);
    s->slot = LC_OWNED;
    if (s->state == LC_STOPPING) {
        arm(s, LC_GRACE_TIMER, now, s->stop_ms);
        return emit(s, LC_SEND_TERM);
    }
    return decision(LC_APPLIED);
}

static struct lc_result startup_evidence(struct lc_service *s, const struct lc_event *e,
                                         uint64_t now)
{
    if (s->state != LC_STARTING || s->slot != LC_OWNED)
        return decision(LC_UNCHANGED);
    if (e->kind == LC_READY && !s->needs_ready)
        return decision(LC_INVALID_STATE);
    bool *seen = e->kind == LC_READY ? &s->ready : &s->exec_ok;
    if (*seen)
        return decision(LC_UNCHANGED);
    if (e->data.sampled_ns < s->launch_ns || e->data.sampled_ns > now)
        return decision(LC_INVALID_INPUT);
    if (e->data.sampled_ns > s->timer.due_ns)
        return terminate(s, LC_STARTUP_TIMEOUT, now);
    *seen = true;
    if (e->kind == LC_READY)
        s->ready_sample_ns = e->data.sampled_ns;
    if (s->exec_ok && (!s->needs_ready || s->ready)) {
        s->state = LC_RUNNING;
        disarm(s);
    }
    return decision(LC_APPLIED);
}

static bool valid_end(const struct lc_service *s, const struct lc_end *end)
{
    if (end->setup < LC_SETUP_OK || end->setup > LC_PERMANENT_ERROR)
        return false;
    if (end->setup == LC_SETUP_OK) {
        if (end->error_number != 0)
            return false;
        if (s->slot == LC_SPAWN_PENDING)
            return s->state == LC_STOPPING && end->wait_kind == LC_NO_WAIT_STATUS &&
                   end->wait_value == 0;
    } else if (end->error_number <= 0 || s->exec_ok) {
        return false;
    }
    switch (end->wait_kind) {
    case LC_NO_WAIT_STATUS:
        return s->slot == LC_SPAWN_PENDING && end->wait_value == 0;
    case LC_EXIT_CODE:
        return end->wait_value <= 255;
    case LC_EXIT_SIGNAL:
        return end->wait_value > 0 && end->wait_value <= 127;
    }
    return false;
}

static enum lc_cause terminal_cause(const struct lc_service *s, const struct lc_end *end)
{
    if (s->stopping_cause != LC_NO_CAUSE)
        return s->stopping_cause;
    if (end->setup == LC_TRANSIENT_ERROR)
        return LC_SETUP_TRANSIENT;
    if (end->setup == LC_PERMANENT_ERROR)
        return LC_SETUP_PERMANENT;
    if (end->wait_kind == LC_EXIT_SIGNAL)
        return LC_SIGNAL_EXIT;
    if (end->wait_value != 0)
        return LC_BAD_EXIT;
    if (s->state == LC_STARTING && s->needs_ready)
        return LC_EARLY_EXIT;
    return LC_COMPLETED;
}

static void record_failure(struct lc_service *s, uint64_t now)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < s->failure_count; ++i)
        if (now - s->failures_ns[i] < WINDOW_NS)
            s->failures_ns[kept++] = s->failures_ns[i];
    s->failures_ns[kept++] = now;
    s->failure_count = kept;
}

static struct lc_result finish(struct lc_service *s, const struct lc_end *end, uint64_t now)
{
    if (!valid_end(s, end))
        return decision(LC_INVALID_INPUT);
    enum lc_cause cause = terminal_cause(s, end);
    bool replace = s->replace_after_reap;
    s->last_finished_generation = s->generation;
    s->last_cause = cause;
    s->last_end = *end;
    s->slot = LC_EMPTY;
    s->state = LC_STOPPED;
    s->exec_ok = s->ready = s->replace_after_reap = false;
    s->ready_sample_ns = 0;
    s->kill_sent = s->reap_overdue = false;
    s->stopping_cause = LC_NO_CAUSE;
    disarm(s);

    if (!s->desired_up)
        return decision(LC_APPLIED);
    if (replace)
        return launch(s, now);
    if (cause == LC_COMPLETED) {
        s->desired_up = false;
        advance_revision(s);
        return decision(LC_APPLIED);
    }
    record_failure(s, now);
    if (end->setup == LC_PERMANENT_ERROR || s->failure_count == LC_FAILURE_LIMIT ||
        s->generation == UINT64_MAX) {
        s->state = LC_FAILED;
        return decision(LC_APPLIED);
    }
    s->state = LC_BACKOFF;
    arm(s, LC_RETRY_TIMER, now, 100u << (s->failure_count - 1));
    return decision(LC_APPLIED);
}

static struct lc_result timer_fired(struct lc_service *s, struct lc_timer timer, uint64_t now)
{
    if (timer.kind == LC_NO_TIMER || timer.kind != s->timer.kind ||
        timer.due_ns != s->timer.due_ns)
        return decision(LC_STALE);
    if (now < timer.due_ns)
        return decision(LC_UNCHANGED);
    switch (timer.kind) {
    case LC_STARTUP_TIMER:
        return terminate(s, LC_STARTUP_TIMEOUT, now);
    case LC_GRACE_TIMER:
        s->kill_sent = true;
        arm(s, LC_REAP_TIMER, now, s->stop_ms);
        return emit(s, LC_SEND_KILL);
    case LC_REAP_TIMER:
        s->reap_overdue = true;
        disarm(s);
        return decision(LC_APPLIED);
    case LC_RETRY_TIMER:
        return launch(s, now);
    default:
        return decision(LC_INVALID_INPUT);
    }
}

static struct lc_result apply(struct lc_service *s, const struct lc_event *e, uint64_t now)
{
    /* Every asynchronous event must address its original generation. */
    if (e->kind >= LC_ATTACHED && e->kind <= LC_TIMER_FIRED) {
        if (!s->generation || e->generation != s->generation)
            return decision(LC_STALE);
        if (s->slot == LC_EMPTY && e->kind != LC_TIMER_FIRED)
            return decision(LC_STALE);
    }
    switch (e->kind) {
    case LC_START:
    case LC_STOP:
    case LC_RESTART:
        return command(s, e, now);
    case LC_SHUTDOWN:
        if (s->shutting_down)
            return decision(LC_UNCHANGED);
        s->shutting_down = true;
        if (s->desired_up)
            advance_revision(s);
        return request_down(s, LC_DAEMON_SHUTDOWN, now);
    case LC_TIMER_FIRED:
        return timer_fired(s, e->data.timer, now);
    case LC_ATTACHED:
        return attach(s, now);
    case LC_EXEC_OK:
    case LC_READY:
        return startup_evidence(s, e, now);
    case LC_FINISHED:
        return finish(s, &e->data.end, now);
    case LC_HEALTH_EXPIRED:
    case LC_BAD_PROTOCOL:
        if (!s->needs_ready || s->slot != LC_OWNED ||
            (e->kind == LC_HEALTH_EXPIRED && s->state == LC_STARTING))
            return decision(LC_INVALID_STATE);
        return terminate(s, e->kind == LC_BAD_PROTOCOL ? LC_PROTOCOL_ERROR :
                         LC_WATCHDOG_TIMEOUT, now);
    default:
        return decision(LC_INVALID_INPUT);
    }
}

struct lc_result lc_step(struct lc_service *s, const struct lc_event *event, uint64_t now)
{
    if (!s || !event || now < s->last_event_ns)
        return decision(LC_INVALID_INPUT);
    struct lc_result result = apply(s, event, now);
    if (result.decision == LC_APPLIED)
        s->last_event_ns = now;
    return result;
}
