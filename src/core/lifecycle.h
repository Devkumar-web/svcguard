#ifndef SVCGUARD_LIFECYCLE_H
#define SVCGUARD_LIFECYCLE_H

#include <stdbool.h>
#include <stdint.h>

struct service_config;

enum lc_state { LC_STOPPED, LC_STARTING, LC_RUNNING, LC_STOPPING, LC_BACKOFF, LC_FAILED };
enum lc_slot { LC_EMPTY, LC_SPAWN_PENDING, LC_OWNED };
enum lc_timer_kind { LC_NO_TIMER, LC_STARTUP_TIMER, LC_GRACE_TIMER, LC_REAP_TIMER, LC_RETRY_TIMER };

struct lc_timer {
    enum lc_timer_kind kind;
    uint64_t due_ns;
};

enum lc_cause {
    LC_NO_CAUSE, LC_COMPLETED, LC_BAD_EXIT, LC_SIGNAL_EXIT, LC_EARLY_EXIT,
    LC_SETUP_TRANSIENT, LC_SETUP_PERMANENT, LC_STARTUP_TIMEOUT, LC_WATCHDOG_TIMEOUT,
    LC_PROTOCOL_ERROR, LC_OPERATOR_STOP, LC_OPERATOR_RESTART, LC_DAEMON_SHUTDOWN
};

enum lc_wait_kind { LC_NO_WAIT_STATUS, LC_EXIT_CODE, LC_EXIT_SIGNAL };
enum lc_setup { LC_SETUP_OK, LC_TRANSIENT_ERROR, LC_PERMANENT_ERROR };

/* FINISHED certifies that no child remains to reap. Carry the reconciled
 * setup and wait evidence together, regardless of their OS delivery order. */
struct lc_end {
    enum lc_wait_kind wait_kind;
    unsigned wait_value;
    enum lc_setup setup;
    int error_number;
};

enum lc_event_kind {
    LC_START, LC_STOP, LC_RESTART, LC_SHUTDOWN, LC_ATTACHED, LC_EXEC_OK, LC_READY,
    LC_HEALTH_EXPIRED, LC_BAD_PROTOCOL, LC_FINISHED, LC_TIMER_FIRED
};

struct lc_event {
    enum lc_event_kind kind;
    uint64_t generation;            /* All notices and timers. */
    union {
        uint64_t expected_revision; /* START, STOP, RESTART. */
        uint64_t sampled_ns;        /* READY or EXEC_OK observation time. */
        struct lc_timer timer;      /* Exact snapshot taken when armed. */
        struct lc_end end;          /* FINISHED. */
    } data;
};

enum lc_decision {
    LC_APPLIED, LC_UNCHANGED, LC_STALE, LC_BUSY, LC_INVALID_STATE,
    LC_SHUTTING_DOWN, LC_INVALID_INPUT, LC_LIMIT
};
enum lc_effect { LC_NO_EFFECT, LC_SPAWN, LC_SEND_TERM, LC_SEND_KILL };
struct lc_result {
    enum lc_decision decision;
    enum lc_effect effect;
    uint64_t generation;            /* Target of effect, zero for NO_EFFECT. */
};

enum { LC_FAILURE_LIMIT = 5 };

struct lc_service {
    enum lc_state state;
    enum lc_slot slot;
    bool desired_up, shutting_down, needs_ready;
    uint64_t revision, generation, last_event_ns, launch_ns, ready_sample_ns;
    unsigned startup_ms, stop_ms;
    struct lc_timer timer;

    bool exec_ok, ready, replace_after_reap, kill_sent, reap_overdue;
    enum lc_cause stopping_cause;
    uint64_t failures_ns[LC_FAILURE_LIMIT];
    unsigned failure_count;

    uint64_t last_finished_generation;
    enum lc_cause last_cause;
    struct lc_end last_end;
};

/* Start in STOPPED. The caller submits START for autostart only after boot
 * checks. The event-loop owner alone mutates this initialized value via step.
 * Instance checks and service lookup precede this API in the control layer. */
bool lc_init(struct lc_service *service, const struct service_config *config);
struct lc_result lc_step(struct lc_service *service, const struct lc_event *event,
                         uint64_t now_ns);

#endif
