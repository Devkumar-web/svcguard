#include "../../src/core/lifecycle.h"
#include "../../src/config/config.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>

#define MS(value) ((uint64_t)(value) * UINT64_C(1000000))

static unsigned edges[LC_FAILED + 1];

static struct lc_service fresh(enum health_mode mode)
{
    struct service_config cfg = { .health = mode, .startup_ms = 20, .stop_ms = 10 };
    struct lc_service s;
    assert(lc_init(&s, &cfg));
    return s;
}

static void invariants(const struct lc_service *s)
{
    assert(s->failure_count <= LC_FAILURE_LIMIT);
    for (unsigned i = 1; i < s->failure_count; ++i)
        assert(s->failures_ns[i] >= s->failures_ns[i - 1]);
    assert(!s->shutting_down || !s->desired_up);
    assert(!s->reap_overdue || s->kill_sent);
    assert(!s->replace_after_reap || (s->state == LC_STOPPING && s->desired_up));
    assert(s->last_finished_generation <= s->generation);
    if (s->slot == LC_EMPTY) {
        assert(s->state == LC_STOPPED || s->state == LC_FAILED || s->state == LC_BACKOFF);
        assert(s->last_finished_generation == s->generation);
        assert(!s->exec_ok && !s->ready && !s->kill_sent && !s->reap_overdue);
    } else {
        assert(s->last_finished_generation + 1 == s->generation);
    }
    assert((s->stopping_cause != LC_NO_CAUSE) == (s->state == LC_STOPPING));
    switch (s->state) {
    case LC_STOPPED:
        assert(!s->desired_up && s->slot == LC_EMPTY && s->timer.kind == LC_NO_TIMER);
        break;
    case LC_STARTING:
        assert(s->desired_up && s->slot != LC_EMPTY && s->timer.kind == LC_STARTUP_TIMER);
        break;
    case LC_RUNNING:
        assert(s->desired_up && s->slot == LC_OWNED && s->timer.kind == LC_NO_TIMER);
        assert(s->exec_ok && (!s->needs_ready || s->ready));
        break;
    case LC_STOPPING:
        assert(s->slot != LC_EMPTY);
        if (s->slot == LC_SPAWN_PENDING || s->reap_overdue)
            assert(s->timer.kind == LC_NO_TIMER);
        else
            assert(s->timer.kind == (s->kill_sent ? LC_REAP_TIMER : LC_GRACE_TIMER));
        break;
    case LC_BACKOFF:
        assert(s->desired_up && s->slot == LC_EMPTY && s->timer.kind == LC_RETRY_TIMER);
        assert(s->failure_count >= 1 && s->failure_count < LC_FAILURE_LIMIT);
        break;
    case LC_FAILED:
        assert(s->slot == LC_EMPTY && s->timer.kind == LC_NO_TIMER);
        break;
    }
}

static struct lc_result step(struct lc_service *s, struct lc_event e, uint64_t now_ns)
{
    enum lc_state before = s->state;
    struct lc_result r = lc_step(s, &e, now_ns);
    invariants(s);
    edges[before] |= 1u << s->state;
    assert((r.effect == LC_NO_EFFECT) == (r.generation == 0));
    if (r.effect != LC_NO_EFFECT) {
        assert(r.decision == LC_APPLIED);
        assert(r.generation == s->generation);
        if (r.effect == LC_SPAWN)
            assert(!s->shutting_down && s->slot == LC_SPAWN_PENDING);
        else
            assert(s->slot == LC_OWNED && s->state == LC_STOPPING);
    }
    return r;
}

static struct lc_event cmd(const struct lc_service *s, enum lc_event_kind kind)
{
    return (struct lc_event){ .kind = kind, .data.expected_revision = s->revision };
}

static struct lc_event notice(const struct lc_service *s, enum lc_event_kind kind)
{
    return (struct lc_event){ .kind = kind, .generation = s->generation };
}

static struct lc_event timer(const struct lc_service *s)
{
    return (struct lc_event){ .kind = LC_TIMER_FIRED, .generation = s->generation,
                              .data.timer = s->timer };
}

static struct lc_event terminal(const struct lc_service *s, struct lc_end end)
{
    return (struct lc_event){ .kind = LC_FINISHED, .generation = s->generation,
                              .data.end = end };
}

static struct lc_event exit_code(const struct lc_service *s, unsigned code)
{
    return terminal(s, (struct lc_end){ .wait_kind = LC_EXIT_CODE, .wait_value = code });
}

static struct lc_result evidence(struct lc_service *s, enum lc_event_kind kind,
                                 uint64_t sampled, uint64_t now)
{
    struct lc_event e = notice(s, kind);
    e.data.sampled_ns = sampled;
    return step(s, e, now);
}

static void attach_running(struct lc_service *s, uint64_t now)
{
    assert(step(s, notice(s, LC_ATTACHED), now).decision == LC_APPLIED);
    assert(evidence(s, LC_EXEC_OK, now, now).decision == LC_APPLIED);
    if (s->needs_ready)
        assert(evidence(s, LC_READY, now, now).decision == LC_APPLIED);
    assert(s->state == LC_RUNNING);
}

static struct lc_service seed(enum lc_state state, enum health_mode health)
{
    struct lc_service s = fresh(health);
    if (state == LC_STOPPED)
        return s;
    assert(step(&s, cmd(&s, LC_START), 0).effect == LC_SPAWN);
    if (state == LC_FAILED) {
        struct lc_end bad = { .setup = LC_PERMANENT_ERROR, .error_number = ENOENT };
        step(&s, terminal(&s, bad), 0);
    } else if (state != LC_STARTING) {
        attach_running(&s, 0);
        if (state == LC_STOPPING)
            step(&s, cmd(&s, LC_STOP), 0);
        else if (state == LC_BACKOFF)
            step(&s, exit_code(&s, 1), 0);
    }
    assert(s.state == state);
    return s;
}

static void test_controls(void)
{
    /* Rows are STOPPED, STARTING, RUNNING, STOPPING (stop requested), BACKOFF, FAILED. */
    static const enum lc_decision decisions[][3] = {
        {LC_APPLIED,   LC_UNCHANGED, LC_INVALID_STATE},
        {LC_UNCHANGED, LC_APPLIED,   LC_APPLIED},
        {LC_UNCHANGED, LC_APPLIED,   LC_APPLIED},
        {LC_APPLIED,   LC_UNCHANGED, LC_BUSY},
        {LC_UNCHANGED, LC_APPLIED,   LC_BUSY},
        {LC_APPLIED,   LC_APPLIED,   LC_INVALID_STATE}
    };
    static const enum lc_state states[][3] = {
        {LC_STARTING, LC_STOPPED, LC_STOPPED}, {LC_STARTING, LC_STOPPING, LC_STOPPING},
        {LC_RUNNING, LC_STOPPING, LC_STOPPING}, {LC_STOPPING, LC_STOPPING, LC_STOPPING},
        {LC_BACKOFF, LC_STOPPED, LC_BACKOFF}, {LC_STARTING, LC_FAILED, LC_FAILED}
    };
    for (enum lc_state state = LC_STOPPED; state <= LC_FAILED; ++state) {
        for (enum lc_event_kind op = LC_START; op <= LC_RESTART; ++op) {
            struct lc_service s = seed(state, HEALTH_PROCESS);
            struct lc_event request = cmd(&s, op);
            struct lc_event stale = request;
            ++stale.data.expected_revision;
            assert(step(&s, stale, 0).decision == LC_STALE);
            uint64_t rev = s.revision;
            struct lc_result r = step(&s, request, 0);
            assert(r.decision == decisions[state][op] && s.state == states[state][op]);
            assert(s.revision == rev + (r.decision == LC_APPLIED));
            if (r.decision == LC_APPLIED)
                assert(step(&s, request, 0).decision == LC_STALE);
        }
    }
}

static void test_stop_retry_race(void)
{
    struct lc_service before = seed(LC_BACKOFF, HEALTH_PROCESS);
    struct lc_service after = before;
    struct lc_event due = timer(&before);
    uint64_t t = due.data.timer.due_ns;
    assert(step(&before, due, t - 1).decision == LC_UNCHANGED);
    assert(step(&before, cmd(&before, LC_STOP), t).decision == LC_APPLIED);
    assert(step(&before, due, t).decision == LC_STALE);
    assert(step(&before, due, t + MS(200)).decision == LC_STALE);
    assert(before.state == LC_STOPPED && before.generation == 1);

    assert(step(&after, due, t).effect == LC_SPAWN);
    assert(step(&after, due, t).decision == LC_STALE);
    assert(step(&after, cmd(&after, LC_STOP), t).effect == LC_NO_EFFECT);
    assert(after.state == LC_STOPPING && after.slot == LC_SPAWN_PENDING);
    struct lc_service cancelled = after;
    step(&cancelled, terminal(&cancelled, (struct lc_end){0}), t);
    assert(cancelled.state == LC_STOPPED && cancelled.last_cause == LC_OPERATOR_STOP);

    assert(step(&after, notice(&after, LC_ATTACHED), t).effect == LC_SEND_TERM);
    assert(step(&after, notice(&after, LC_ATTACHED), t).effect == LC_NO_EFFECT);
    assert(step(&after, exit_code(&after, 0), t).effect == LC_NO_EFFECT);
    assert(after.state == LC_STOPPED && after.generation == 2);
    assert(step(&after, due, t + MS(200)).decision == LC_STALE);
}

static void test_replacement_and_shutdown(void)
{
    struct lc_service s = seed(LC_RUNNING, HEALTH_PROCESS);
    assert(step(&s, cmd(&s, LC_RESTART), 0).effect == LC_SEND_TERM);
    assert(step(&s, cmd(&s, LC_RESTART), 0).decision == LC_BUSY);
    assert(step(&s, cmd(&s, LC_STOP), 0).effect == LC_NO_EFFECT);
    assert(!s.replace_after_reap && !s.desired_up);
    struct lc_service stopped = s;
    step(&stopped, exit_code(&stopped, 0), 0);
    assert(stopped.state == LC_STOPPED && stopped.last_cause == LC_OPERATOR_RESTART);

    assert(step(&s, cmd(&s, LC_START), 0).effect == LC_NO_EFFECT);
    assert(s.replace_after_reap && s.desired_up);
    struct lc_event old_exit = exit_code(&s, 0);
    assert(step(&s, old_exit, MS(1)).effect == LC_SPAWN);
    assert(s.last_cause == LC_OPERATOR_RESTART && s.failure_count == 0 && s.generation == 2);
    assert(step(&s, old_exit, MS(1)).decision == LC_STALE);
    attach_running(&s, MS(1));

    for (enum lc_state st = LC_STOPPED; st <= LC_FAILED; ++st) {
        struct lc_service g = seed(st, HEALTH_FIXED);
        struct lc_event old_timer = timer(&g);
        step(&g, cmd(&g, LC_SHUTDOWN), 0);
        assert(g.shutting_down && !g.desired_up && !g.replace_after_reap);
        assert(step(&g, cmd(&g, LC_SHUTDOWN), 0).decision == LC_UNCHANGED);
        assert(step(&g, cmd(&g, LC_START), 0).decision == LC_SHUTTING_DOWN);
        assert(step(&g, cmd(&g, LC_RESTART), 0).decision == LC_SHUTTING_DOWN);
        assert(step(&g, old_timer, MS(100)).effect != LC_SPAWN);
        if (g.slot == LC_SPAWN_PENDING)
            assert(step(&g, notice(&g, LC_ATTACHED), MS(100)).effect == LC_SEND_TERM);
        if (g.slot == LC_OWNED) {
            assert(step(&g, exit_code(&g, 1), MS(101)).effect == LC_NO_EFFECT);
            assert(g.state == LC_STOPPED);
        }
    }
}

static void test_readiness_deadlines(void)
{
    for (enum health_mode mode = HEALTH_FIXED; mode <= HEALTH_ADAPTIVE; ++mode) {
        for (int ready_first = 0; ready_first <= 1; ++ready_first) {
            struct lc_service s = fresh(mode);
            step(&s, cmd(&s, LC_START), MS(4));
            struct lc_event deadline = timer(&s);
            step(&s, notice(&s, LC_ATTACHED), MS(5));
            enum lc_event_kind first = ready_first ? LC_READY : LC_EXEC_OK;
            enum lc_event_kind last = ready_first ? LC_EXEC_OK : LC_READY;
            assert(evidence(&s, first, MS(3), MS(5)).decision == LC_INVALID_INPUT);
            assert(evidence(&s, first, MS(6), MS(5)).decision == LC_INVALID_INPUT);
            assert(evidence(&s, first, MS(5), MS(5)).decision == LC_APPLIED);
            assert(s.state == LC_STARTING);
            assert(evidence(&s, first, MS(6), MS(6)).decision == LC_UNCHANGED);
            struct lc_service late = s;
            assert(evidence(&late, last, MS(24) + 1, MS(25)).effect == LC_SEND_TERM);
            assert(late.stopping_cause == LC_STARTUP_TIMEOUT);
            assert(evidence(&s, last, MS(24), MS(25)).decision == LC_APPLIED);
            assert(s.state == LC_RUNNING);
            assert(s.ready_sample_ns == (ready_first ? MS(5) : MS(24)));
            assert(step(&s, deadline, MS(25)).decision == LC_STALE);
        }
    }
    struct lc_service s = seed(LC_STARTING, HEALTH_PROCESS);
    step(&s, notice(&s, LC_ATTACHED), 0);
    assert(evidence(&s, LC_READY, 0, 0).decision == LC_INVALID_STATE);
    assert(step(&s, notice(&s, LC_HEALTH_EXPIRED), 0).decision == LC_INVALID_STATE);
    assert(step(&s, timer(&s), MS(20)).effect == LC_SEND_TERM);
    assert(evidence(&s, LC_EXEC_OK, MS(20), MS(20)).decision == LC_UNCHANGED);
    step(&s, exit_code(&s, 0), MS(20));
    assert(s.state == LC_BACKOFF && s.last_cause == LC_STARTUP_TIMEOUT);
}

static void test_signal_escalation(void)
{
    struct lc_service s = seed(LC_RUNNING, HEALTH_FIXED);
    assert(step(&s, notice(&s, LC_HEALTH_EXPIRED), 0).effect == LC_SEND_TERM);
    assert(s.stopping_cause == LC_WATCHDOG_TIMEOUT);
    assert(step(&s, notice(&s, LC_BAD_PROTOCOL), 0).decision == LC_UNCHANGED);
    struct lc_event grace = timer(&s);
    assert(step(&s, grace, MS(10) - 1).decision == LC_UNCHANGED);
    assert(step(&s, grace, MS(10)).effect == LC_SEND_KILL);
    assert(step(&s, grace, MS(10)).decision == LC_STALE);
    assert(step(&s, timer(&s), MS(20)).effect == LC_NO_EFFECT);
    assert(s.reap_overdue && s.slot == LC_OWNED && s.generation == 1);
    struct lc_end killed = { .wait_kind = LC_EXIT_SIGNAL, .wait_value = 9 };
    step(&s, terminal(&s, killed), MS(100));
    assert(s.last_cause == LC_WATCHDOG_TIMEOUT && s.last_end.wait_value == 9);
    assert(s.state == LC_BACKOFF && s.failure_count == 1);
    assert(step(&s, terminal(&s, killed), MS(100)).decision == LC_STALE);
    assert(s.failure_count == 1);
}

static void test_terminal_evidence(void)
{
    static const struct {
        enum lc_state state;
        enum health_mode health;
        struct lc_end end;
        enum lc_cause cause;
        enum lc_state after;
    } cases[] = {
        {LC_STARTING, HEALTH_PROCESS, {LC_EXIT_CODE, 0, LC_SETUP_OK, 0}, LC_COMPLETED, LC_STOPPED},
        {LC_STARTING, HEALTH_FIXED, {LC_EXIT_CODE, 0, LC_SETUP_OK, 0}, LC_EARLY_EXIT, LC_BACKOFF},
        {LC_STARTING, HEALTH_FIXED, {LC_EXIT_CODE, 127, LC_PERMANENT_ERROR, ENOENT}, LC_SETUP_PERMANENT, LC_FAILED},
        {LC_STARTING, HEALTH_FIXED, {LC_EXIT_CODE, 127, LC_TRANSIENT_ERROR, ENOMEM}, LC_SETUP_TRANSIENT, LC_BACKOFF},
        {LC_RUNNING, HEALTH_FIXED, {LC_EXIT_CODE, 0, LC_SETUP_OK, 0}, LC_COMPLETED, LC_STOPPED},
        {LC_RUNNING, HEALTH_PROCESS, {LC_EXIT_CODE, 127, LC_SETUP_OK, 0}, LC_BAD_EXIT, LC_BACKOFF},
        {LC_RUNNING, HEALTH_PROCESS, {LC_EXIT_SIGNAL, 15, LC_SETUP_OK, 0}, LC_SIGNAL_EXIT, LC_BACKOFF}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct lc_service s = seed(cases[i].state, cases[i].health);
        if (s.state == LC_STARTING)
            step(&s, notice(&s, LC_ATTACHED), 0);
        uint64_t rev = s.revision;
        struct lc_event end = terminal(&s, cases[i].end);
        assert(step(&s, end, MS(1)).decision == LC_APPLIED);
        assert(s.last_cause == cases[i].cause && s.state == cases[i].after);
        assert(s.last_end.wait_value == cases[i].end.wait_value);
        assert(s.last_end.error_number == cases[i].end.error_number);
        assert(s.revision == rev + (s.state == LC_STOPPED));
        assert(step(&s, end, MS(1)).decision == LC_STALE);
    }

    struct lc_service s = seed(LC_STARTING, HEALTH_PROCESS);
    assert(step(&s, exit_code(&s, 0), 0).decision == LC_INVALID_INPUT);
    const struct lc_end invalid[] = {
        {LC_NO_WAIT_STATUS, 1, LC_TRANSIENT_ERROR, EAGAIN},
        {LC_NO_WAIT_STATUS, 0, LC_TRANSIENT_ERROR, 0},
        {LC_NO_WAIT_STATUS, 0, LC_SETUP_OK, 0},
        {LC_EXIT_CODE, 1, (enum lc_setup)99, 0}
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        assert(step(&s, terminal(&s, invalid[i]), 0).decision == LC_INVALID_INPUT);
    struct lc_service rollback = s;
    struct lc_end rolled_back = {LC_EXIT_SIGNAL, 9, LC_TRANSIENT_ERROR, EMFILE};
    step(&rollback, terminal(&rollback, rolled_back), 0);
    assert(rollback.last_end.error_number == EMFILE && rollback.state == LC_BACKOFF);
    attach_running(&s, 0);
    const struct lc_end bad_owned[] = {
        {LC_NO_WAIT_STATUS, 0, LC_SETUP_OK, 0}, {LC_EXIT_CODE, 256, LC_SETUP_OK, 0},
        {LC_EXIT_SIGNAL, 0, LC_SETUP_OK, 0}, {LC_EXIT_CODE, 0, LC_SETUP_OK, EIO},
        {LC_EXIT_CODE, 1, LC_PERMANENT_ERROR, EACCES},
        {(enum lc_wait_kind)99, 0, LC_SETUP_OK, 0}
    };
    for (size_t i = 0; i < sizeof(bad_owned) / sizeof(bad_owned[0]); ++i)
        assert(step(&s, terminal(&s, bad_owned[i]), 0).decision == LC_INVALID_INPUT);
}

static void test_failure_window(void)
{
    struct lc_service s = seed(LC_RUNNING, HEALTH_FIXED);
    uint64_t now = 0;
    for (unsigned i = 0; i < LC_FAILURE_LIMIT - 1; ++i) {
        step(&s, exit_code(&s, 1), now);
        assert(s.state == LC_BACKOFF && s.failure_count == i + 1);
        assert(s.timer.due_ns == now + MS(100u << i));
        now = s.timer.due_ns;
        assert(step(&s, timer(&s), now).effect == LC_SPAWN);
        attach_running(&s, now);
    }
    struct lc_service edge = s, quiet = s, hung = s;
    step(&s, exit_code(&s, 1), MS(60000) - 1);
    assert(s.state == LC_FAILED && s.failure_count == 5 && s.desired_up);
    assert(step(&s, cmd(&s, LC_START), MS(60000)).effect == LC_SPAWN);
    assert(s.failure_count == 0);
    step(&edge, exit_code(&edge, 1), MS(60000));
    assert(edge.state == LC_BACKOFF && edge.failure_count == 4);
    assert(edge.timer.due_ns == MS(60800));
    step(&quiet, exit_code(&quiet, 1), MS(61000));
    assert(quiet.failure_count == 1 && quiet.timer.due_ns == MS(61100));
    step(&hung, notice(&hung, LC_BAD_PROTOCOL), now);
    step(&hung, exit_code(&hung, 0), now);
    assert(hung.state == LC_FAILED && hung.last_cause == LC_PROTOCOL_ERROR);
    step(&hung, cmd(&hung, LC_STOP), now);
    assert(hung.state == LC_FAILED && !hung.desired_up);
    assert(step(&hung, cmd(&hung, LC_START), now).effect == LC_SPAWN);
    assert(hung.failure_count == 0);
}

static void test_input_and_limits(void)
{
    struct lc_service s;
    struct service_config cfg = { .health = HEALTH_PROCESS, .startup_ms = 10, .stop_ms = 60000 };
    assert(!lc_init(NULL, &cfg) && !lc_init(&s, NULL) && lc_init(&s, &cfg));
    cfg.stop_ms = 9;
    assert(!lc_init(&s, &cfg));
    cfg.stop_ms = 10;
    cfg.startup_ms = 60001;
    assert(!lc_init(&s, &cfg));
    cfg.startup_ms = 10;
    cfg.health = (enum health_mode)42;
    assert(!lc_init(&s, &cfg));
    struct lc_event bogus = { .kind = (enum lc_event_kind)99 };
    assert(lc_step(NULL, &bogus, 0).decision == LC_INVALID_INPUT);
    assert(lc_step(&s, NULL, 0).decision == LC_INVALID_INPUT);
    assert(step(&s, bogus, 0).decision == LC_INVALID_INPUT);

    step(&s, cmd(&s, LC_START), MS(30));
    assert(step(&s, cmd(&s, LC_STOP), MS(30) - 1).decision == LC_INVALID_INPUT);
    assert(s.desired_up && s.revision == 1 && s.last_event_ns == MS(30));
    struct lc_event wrong = timer(&s);
    ++wrong.data.timer.due_ns;
    assert(step(&s, wrong, MS(60)).decision == LC_STALE);

    s = fresh(HEALTH_PROCESS);
    s.generation = s.last_finished_generation = UINT64_MAX - 1;
    step(&s, cmd(&s, LC_START), UINT64_MAX - 1);
    assert(s.generation == UINT64_MAX && s.timer.due_ns == UINT64_MAX);
    attach_running(&s, UINT64_MAX);
    assert(step(&s, cmd(&s, LC_RESTART), UINT64_MAX).decision == LC_LIMIT);
    step(&s, exit_code(&s, 1), UINT64_MAX);
    assert(s.state == LC_FAILED);
    assert(step(&s, cmd(&s, LC_START), UINT64_MAX).decision == LC_LIMIT);
    assert(step(&s, cmd(&s, LC_STOP), UINT64_MAX).decision == LC_APPLIED);

    s = fresh(HEALTH_PROCESS);
    s.revision = UINT64_MAX - 1;
    assert(step(&s, cmd(&s, LC_START), 0).effect == LC_SPAWN);
    assert(s.revision == UINT64_MAX);
    assert(step(&s, cmd(&s, LC_RESTART), 0).decision == LC_LIMIT);
    assert(step(&s, cmd(&s, LC_STOP), 0).decision == LC_APPLIED);
    assert(step(&s, cmd(&s, LC_START), 0).decision == LC_LIMIT);
    assert(step(&s, cmd(&s, LC_SHUTDOWN), 0).decision == LC_APPLIED);
}

/* Explore all orderings of four inputs from each observable state in both
 * health modes. Track the adapter's outstanding reservation independently:
 * only a SPAWN effect acquires it and only FINISHED confirms its release. */
static uint64_t trace_count;
enum trace_input {
    T_START, T_STOP, T_RESTART, T_SHUTDOWN, T_ATTACH, T_EXEC, T_READY, T_EXIT,
    T_CRASH, T_SETUP_FAIL, T_DUE, T_FAULT, T_OLD_EXIT, TRACE_INPUTS
};

static void explore(struct lc_service base, uint64_t outstanding, unsigned depth)
{
    if (!depth) {
        ++trace_count;
        return;
    }
    for (enum trace_input input = T_START; input < TRACE_INPUTS; ++input) {
        struct lc_service s = base;
        struct lc_event e = {0};
        uint64_t now = s.last_event_ns;
        switch (input) {
        case T_START:      e = cmd(&s, LC_START); break;
        case T_STOP:       e = cmd(&s, LC_STOP); break;
        case T_RESTART:    e = cmd(&s, LC_RESTART); break;
        case T_SHUTDOWN:   e = cmd(&s, LC_SHUTDOWN); break;
        case T_ATTACH:     e = notice(&s, LC_ATTACHED); break;
        case T_EXEC:       e = notice(&s, LC_EXEC_OK); e.data.sampled_ns = now; break;
        case T_READY:      e = notice(&s, LC_READY); e.data.sampled_ns = now; break;
        case T_EXIT:       e = exit_code(&s, 0); break;
        case T_CRASH:      e = exit_code(&s, 1); break;
        case T_SETUP_FAIL: e = terminal(&s, (struct lc_end){ .setup = LC_TRANSIENT_ERROR,
                                                            .error_number = EAGAIN }); break;
        case T_DUE:
            e = timer(&s);
            if (s.timer.due_ns > now)
                now = s.timer.due_ns;
            break;
        case T_FAULT:      e = notice(&s, LC_BAD_PROTOCOL); break;
        case T_OLD_EXIT:   e = exit_code(&s, 0); e.generation = 0; break;
        default:           assert(0); break;
        }
        struct lc_result r = step(&s, e, now);
        uint64_t next = outstanding;
        if (e.kind == LC_FINISHED && r.decision == LC_APPLIED) {
            assert(outstanding && outstanding == e.generation);
            next = 0;
        }
        if (r.effect == LC_SPAWN) {
            assert(!next && r.generation == base.generation + 1);
            next = r.generation;
        } else if (r.effect == LC_SEND_TERM || r.effect == LC_SEND_KILL) {
            assert(next && r.generation == next);
        }
        assert(next == (s.slot == LC_EMPTY ? 0 : s.generation));
        if (base.shutting_down)
            assert(r.effect != LC_SPAWN);
        if (r.decision != LC_APPLIED) {
            assert(base.state == s.state && base.revision == s.revision);
            assert(base.generation == s.generation && base.desired_up == s.desired_up);
            assert(base.last_event_ns == s.last_event_ns);
        }
        explore(s, next, depth - 1);
    }
}

static void test_state_graph(void)
{
    /* Include self transitions for ignored, rejected and idempotent events. */
#define EDGE(state) (1u << (state))
    static const unsigned allowed[] = {
        EDGE(LC_STOPPED) | EDGE(LC_STARTING),
        EDGE(LC_STOPPED) | EDGE(LC_STARTING) | EDGE(LC_RUNNING) | EDGE(LC_STOPPING) |
            EDGE(LC_BACKOFF) | EDGE(LC_FAILED),
        EDGE(LC_STOPPED) | EDGE(LC_RUNNING) | EDGE(LC_STOPPING) | EDGE(LC_BACKOFF) | EDGE(LC_FAILED),
        EDGE(LC_STOPPED) | EDGE(LC_STARTING) | EDGE(LC_STOPPING) | EDGE(LC_BACKOFF) | EDGE(LC_FAILED),
        EDGE(LC_STOPPED) | EDGE(LC_STARTING) | EDGE(LC_BACKOFF),
        EDGE(LC_STARTING) | EDGE(LC_FAILED)
    };
#undef EDGE
    for (enum lc_state st = LC_STOPPED; st <= LC_FAILED; ++st) {
        for (enum health_mode mode = HEALTH_PROCESS; mode <= HEALTH_FIXED; ++mode) {
            struct lc_service s = seed(st, mode);
            explore(s, s.slot == LC_EMPTY ? 0 : s.generation, 4);
        }
    }
    for (enum lc_state st = LC_STOPPED; st <= LC_FAILED; ++st)
        assert(edges[st] == allowed[st]);
    assert(trace_count == 12u * TRACE_INPUTS * TRACE_INPUTS * TRACE_INPUTS * TRACE_INPUTS);
}

int main(void)
{
    test_controls();
    test_stop_retry_race();
    test_replacement_and_shutdown();
    test_readiness_deadlines();
    test_signal_escalation();
    test_terminal_evidence();
    test_failure_window();
    test_input_and_limits();
    test_state_graph();
    printf("Lifecycle tests passed: all six states, command matrix, boundary cases, "
           "%" PRIu64 " four-event traces.\n", trace_count);
    return 0;
}
