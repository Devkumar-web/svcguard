# Phase 5 host hardening

## Run the gate

From the repository root, run the two builds in sequence as an ordinary Linux user. The release run uses Python 3, procfs, a C compiler and GNU stdbuf for the unbuffered-output regression.

```sh
./build.sh sanitize
./build.sh harden
```

Both builds run the policy, process, control, watchdog and recovery suites. The release gate adds 64 rounds of the 32-service mixed launch test, 1,000 sequential start/exit cycles and a 60-second reference-load measurement. Each measurement run gets a new directory under `results/`. It contains the two manifests, kernel and compiler versions, source and binary hashes, raw resource samples, daemon lifecycle logs and a summary. A failed measurement leaves `complete` false.

### What the measurements establish

- **Sequential exits.** One long-lived daemon runs 96 warm-up generations to fill its event ring, followed by 1,000 measured generations. Every worker publishes its PID, parent and descriptor check to a fresh snapshot. After each exit the harness checks the terminal generation and exit code, verifies zero children via procfs and compares the daemon's descriptor count with its warm baseline. It also records RSS and CPU ticks. This workload deliberately wraps the event ring.
- **Reference load.** Eight fixed-policy workers read the sensor input every 250 ms. The harness verifies that all eight keep their PIDs, complete new readings and leave no surviving process groups on shutdown. Every two seconds it samples daemon RSS from `smaps_rollup` and CPU ticks from `/proc/PID/stat`. CPU percentage uses elapsed monotonic time and the host's clock-tick frequency. The sample table excludes worker and harness resource use.
- **Release boundaries.** The 8 MiB and 2% targets belong to the AArch64 guest reference profile. The host summary reports the same thresholds for comparison. P6 owns guest boot and recovery. P7 owns the one-hour soak and paired policy trials. After a release build, the measurement runner also accepts `--reference-seconds 3600`.

### Verified host run, 24 November 2026

Run `phase5-20261124T152237Z-43j2mry2` used x86-64 Linux. Both build variants passed 68 integration tests and both C unit suites. The release gate also ran 2,048 mixed launches before the sequential measurement.

| Measurement | Observed |
|---|---|
| 1,000 measured exits after 96 warm-up generations | 13 open FDs and zero children at every quiescent sample. Daemon RSS remained at 2,176 KiB. |
| Eight sensors, 250 ms period, 60.001 s | Each sensor advanced by 240 samples. No retries or overwritten lifecycle records. |
| Supervisor under reference load | 2,100 KiB peak sampled RSS and 0.217% of one CPU core. The daemon started and finished the interval with 29 FDs. |

The run directory contains `resources.csv`, `summary.json`, `environment.json`, both suite logs and the before/after exporter traces. The cycle workload overwrote 4,128 event-ring records over its full lifetime. Per-cycle worker observations and the raw sample file provide the complete cycle history.

## Root cause of a successful export to a full destination

A service had completed and its event history was readable. Sending `svcctl events` to Linux's simulated full device with unbuffered stdout produced zero output bytes, an empty diagnostic and exit status 0. Collectors using that status could mark an incomplete export as successful.

GDB caught the CLI's first output syscall on x86-64 Linux. Both traces used the same private supervisor fixture, GNU stdbuf and `/dev/full`. The trace below shows the syscall return and the resulting process exit.

| Observation | Before fix | After fix |
|---|---|---|
| Write to stdout | `write(fd=1, count=15), rax=-28` | `write(fd=1, count=15), rax=-28` |
| CLI exit status | 0 | 1 |
| CLI diagnostic | Empty | `event export: No space left on device` |

The kernel returned ENOSPC directly to the formatted write. The JSON emitter discarded that return value. With unbuffered stdout, the following flush had no pending bytes and succeeded. The emitter now checks each formatted write, the newline and the final flush. The host regression repeats the full-device case, checks the exit and diagnostic, confirms that the sensor advances and runs a successful export afterward. [Exporter](../src/ctl/main.c) · [Regression tests](../tests/integration/test_recovery.py)

## Recovery under resource pressure

The supervisor pauses new control connections for 100 ms on temporary resource errors. This applies to accepting clients, reopening the reserve descriptor, and restoring listener or reply notifications. A client whose reply cannot be monitored is released. A mutation whose acknowledgement was lost still uses the existing uncertain-outcome procedure. A regression fills all 16 legitimate client slots and injects one registration failure when admission resumes. Another lowers the running fixture's actual descriptor limit and observes a sensor timeout, bounded daemon CPU use and successful status access after the limit is restored.

STATUS exposes two instance-wide counters. `control_pressure` counts pressure pauses, including repeated attempts to reacquire the reserve descriptor. `max_timer_lag_ns` is the largest observed delay between an armed absolute timer deadline and the reactor reading its expiration. A zero maximum can also mean that timely worker updates kept rearming the timer before it expired. Worker sample age and application recovery latency have separate measurements.

## Failure matrix evidence

| Cases | Host evidence | Remaining environment-specific evidence |
|---|---|---|
| F01–F04 | Manifest checks, zero launches on invalid input, immutable running configuration, repeated atomic publication of paired worker settings, distinct executable errors | Deployment must use atomic publication |
| F05–F08 | Acquisition rollback, descriptor inheritance, interrupted split exec-error read, rapid exits and coalesced child notifications at capacity | Target kernel and image smoke test in P6 |
| F09–F13 | Retry and STOP ordering, conflicting revisions, ambiguous replies, old health endpoints, independent readiness and blocked-reader recovery | Target workload recovery in P6/P7 |
| F14 | Reference workers complete periodic reads throughout the host measurement | Labeled low/high load, false-restart exposure and paired policy comparison in P7 |
| F15–F18 | Malformed or stale progress, bounded health backlog, backoff, TERM/KILL and restart limits | Guest timing in P7 |
| F19–F22 | Delayed wait status blocks overlapping generations, shutdown spans mixed states, instance ownership survives contention, interrupted cleanup leaves a dirty marker | F19 real uninterruptible kernel I/O is platform-dependent. F22 fresh-boot recovery belongs to P6 |
| F23–F27 | Injected peer-UID mismatch, slow clients, bounded request turnover, real FD pressure, ring gaps, full output sink and delayed monotonic-timer processing | Actual second UID and guest clock/suspend behavior in P6 |
| F28 | Per-cycle procfs checks plus a measured 60-second host workload | One-hour release soak and guest resource targets in P7 |
| F29 | Host refusal on missing or unsafe runtime directory | Read-only image, interrupted boot and rollback in P6 |
| F30–F32 | Independent replacement reading, live sibling requests, foreground worker-group cleanup, process-only echo response after multiple idle sensor deadlines | Image's key-value executable and its own read-only probe in P6/P7 |

The [process](../tests/integration/test_process.py), [control](../tests/integration/test_control.py), [health](../tests/integration/test_health.py), [recovery](../tests/integration/test_recovery.py) and [resource](../tests/integration/test_soak.py) suites contain the assertions for these cases.
