# Repository, files and interfaces

## Source tree and ownership

Phase labels identify when each component was introduced. Generated builds and result directories are local artifacts.

| Path relative to the repository | Responsibility | First delivered |
|---|---|---|
| `README.md`, `docs/*.md`, `.gitignore` | Design index, contracts and exclusions for generated output | Present |
| `build.sh` | Direct host build, integration tests, sanitizer and hardening gates. Select compiler with `CC`. | Present |
| `config/svcguard.conf` | Design example for an instrumented sensor and an optional process-only server | Present |
| `config/process.conf` | Runnable process-only host example | Present |
| `src/config/config.{c,h}` | Bounded parser and typed service definitions | Present |
| `src/daemon/main.c` | Checker and foreground supervisor entry point | Present |
| `tests/integration/test_config.py` | Public CLI tests for syntax, limits, file types and permissions | Present |
| `src/core/lifecycle.{c,h}`, `tests/unit/test_lifecycle.c` | Deterministic transitions, effects, retry rules, fake-clock tests | Present |
| `src/linux/{child,reactor,runtime}.{c,h}` | Spawn/reap and FDs, epoll loop, runtime lock and file ownership | Present |
| `tests/fixtures/worker.c`, `tests/integration/test_process.py` | Controlled child behaviors and process-level assertions | Present |
| `tests/fixtures/faults.c` | Link-time fault injection for the test build only | Present |
| `src/protocol/control.{c,h}`, `src/ctl/main.c`, `tests/integration/test_control.py` | Shared local request/response schema, operator CLI and race tests | Present |
| `src/linux/operator.{c,h}` | Credential checks, admission control, socket deadlines and nonblocking replies | Present |
| `src/core/events.{c,h}` | Bounded event ring, stable reason codes and loss accounting | Present |
| `src/protocol/health.{c,h}`, `src/core/watchdog.{c,h}` | Worker message validation, deadline calculation and detector state | Present |
| `src/worker/sensor.c`, `tests/unit/test_watchdog.c`, `tests/integration/test_health.py` | Periodic example worker and timing regressions | Present |
| `tests/integration/test_recovery.py`, `tests/integration/test_soak.py` | Crash recovery, saturation and resource accounting | Present |
| `packaging/buildroot/{external.desc,Config.in,external.mk}` | Register a project-owned external Buildroot tree | P6 |
| `packaging/buildroot/package/svcguard/{Config.in,svcguard.mk}` | Cross-build and install the target binaries | P6 |
| `packaging/buildroot/configs/svcguard_aarch64_defconfig`, `packaging/buildroot/board/virt/` | Image settings, init integration, users and boot instructions | P6 |
| `packaging/buildroot/{build-image.py,verify.py,qemu.py}` | Stage sources, verify deployed files and run isolated boots | P6 |
| `bench/{guest.c,study.inc,analyze.py,report.py}` | Seeded workloads, ground truth, per-trial records and summaries | P7 |
| `build/`, `results/<run-id>/` | Generated binaries and measured evidence. Preserve a chosen release bundle separately. | Generated |

Keep module-private definitions in their owning C file. Put a header beside the module only when another translation unit needs its contract. The core depends on value types, never on Linux FDs. Both CLI and daemon use the same protocol codec. Worker fixtures and fault switches stay outside the release supervisor. Additional threads, a database and external runtime libraries require a concrete need.

## Manifest v1

One file contains one or more `[service NAME]` sections. Use printable ASCII, LF or CRLF, and optionally a final line without a newline. Surrounding spaces and tabs are trimmed. Blank lines and lines whose first nonblank character is `#` are ignored. An inline `#` or a second equals sign in a value is literal. There is no quoting or shell expansion. Names match `[a-z][a-z0-9_-]{0,31}`. Reject unknown keys, duplicate names, duplicate scalar settings, non-ASCII/control bytes in values and incomplete sections. Limits are 64 KiB per file, 1,024 bytes per line excluding its ending and 32 sections.

| Key | Values and validation | Default |
|---|---|---|
| `exec` | Absolute executable path, 1–255 bytes. Deployment owns the path and its trusted parent directories. | Required |
| `arg` | One literal argv element, 1–255 bytes, in file order. Up to 16 occurrences. The daemon supplies argv[0]. | Empty list |
| `autostart` | `true` or `false` | `false` |
| `health` | `process`, `fixed` or `adaptive` | `process` |
| `startup_ms` | Whole decimal milliseconds in 10–60000. Covers setup and READY when enabled. | 3000 |
| `timeout_ms` | Whole decimal milliseconds in 10–60000. Explicit use requires fixed or adaptive health. | 1000 for monitored workers |
| `stop_ms` | Whole decimal milliseconds in 10–60000 before KILL | 2000 |

The current checker opens the final path with O_NOFOLLOW, accepts an ordinary file owned by root or the effective user, rejects group/world write bits and bounds the actual bytes read. Runtime deployment additionally requires trusted ancestors, a dedicated UID, an allowlisted environment, a fixed working directory and vetted executable paths. The checker does not test whether an executable is installed. Launch records the actual exec result. Publish configuration by writing a sibling temporary file with the right owner/mode, validating it, flushing it, renaming it on the same filesystem and flushing the directory if crash durability is required. Apply changes on a clean supervisor restart. [Linux rename semantics](https://man7.org/linux/man-pages/man2/rename.2.html)

## Runtime paths, ownership and cleanup

| Path | Owner, lifetime and failure behavior |
|---|---|
| `/usr/bin/svcguardd`, `/usr/bin/svcctl`, `/usr/libexec/svcguard/sensor-worker` | Installed in the image, root-owned, read-only to the service UID. |
| `/etc/svcguard/svcguard.conf` | Persistent image configuration, normally root-owned 0644. The development checker also accepts a safe user-owned file. |
| `/run/svcguard/` | Private 0700 directory on tmpfs, owned by the dedicated UID and provisioned once at boot. A host test uses its own private directory below its temporary workspace. The product always uses one canonical directory. |
| `instance.lock` below the runtime directory | Open an ordinary 0600 lock file without following symlinks. Verify owner/type and acquire exclusive nonblocking flock. Hold the FD for the session. Leave the inode in place to avoid a second process locking a replacement inode. [Linux flock](https://man7.org/linux/man-pages/man2/flock.2.html) |
| `active` below the runtime directory | Create exclusively before side effects. Store the instance ID for diagnostics. Presence when the lock is newly acquired means unclean exit and blocks launch. On clean shutdown remove it last while holding the lock. |
| `control.sock` below the runtime directory | Daemon-owned pathname socket, mode 0600 under umask 0077. Under the lock, unexpected pre-existing nodes cause a startup error. On shutdown unlink only the socket created by this instance after checking identity. |
| Lifecycle events | Keep the newest 256 fixed-size records in RAM. A host collector retrieves them through the CLI and writes JSONL under its own storage policy. Report oldest/newest sequence and overwritten count. A daemon crash loses the RAM ring. |
| Worker stdio | Map stdin, stdout and stderr to the appropriate ends of `/dev/null` in the reference deployment. Applications may own a separately bounded diagnostic sink. Lifecycle diagnosis comes from the supervisor. Test fixtures provide an independent observation endpoint. |
| `results/<run-id>/` on the host | Store manifest, image/toolchain identifiers, workload seed, raw samples, event export, summary and test logs. Keep benchmark writes off the guest's control loop. |

Resolve runtime entries relative to a verified directory FD. Check directory type, owner and permissions. Refuse an unexpected object without modifying it. Do not use a PID file as process ownership. On daemon death, parent-death signals reduce orphan lifetime and the dirty marker prevents unsafe relaunch. The supported device recovery is a fresh boot that clears the boot-scoped tmpfs and terminates old processes. Service runtime directories must survive automatic attempts to restart the daemon during the same boot.

**Worker execution settings.** Start in `/` with umask 0077. Construct the worker environment explicitly with `LANG=C`, `PATH=/usr/bin:/bin` and the optional health FD variable. Require trusted, foreground, unprivileged executables. Keep secrets out of argv, manifests and lifecycle events. Existing applications must pass a deployment smoke test under these settings.

## Control protocol v1

Use filesystem AF_UNIX/SOCK_SEQPACKET, one request and one reply per connection. Enforce local UID with SO_PEERCRED and the directory/socket modes. Maximum request or reply is 1024 bytes. Receive with truncation detection. Reject oversized frames, unknown verbs, ancillary descriptors, embedded newlines and trailing fields. Close any received FDs on rejection. Use MSG_NOSIGNAL and bound reply lifetime. [Linux Unix-domain sockets](https://man7.org/linux/man-pages/man7/unix.7.html)

```text
svcctl status sensor                 -> V1 STATUS sensor
svcctl stop sensor                   -> V1 STOP sensor INSTANCE REV
svcctl start sensor                  -> V1 START sensor INSTANCE REV
svcctl restart sensor                -> V1 RESTART sensor INSTANCE REV
svcctl events AFTER_SEQUENCE         -> V1 EVENT INSTANCE AFTER_SEQUENCE
```

The CLI obtains the instance and current revision using STATUS before a mutation. A new random instance identifier is generated at daemon startup. Compare revision and instance before accepting a command. Increment revision on each accepted change, including an explicit restart, and on automatic changes to desired state. START on an already-UP service and STOP on an already-DOWN service are idempotent. Return CONFLICT when the supplied revision is stale. A CLI that loses a response reads status and reports uncertainty. It must not silently retry a restart with a fresh revision.

Explicit START in FAILED clears the latch even when desired is already UP. START arriving during an intentional stop sets desired UP and queues one launch after reap. RESTART accepts RUNNING or STARTING. It returns BUSY for STOPPING/BACKOFF and INVALID_STATE for FAILED/STOPPED. STOP cancels pending launches and is accepted during daemon shutdown. In FAILED, STOP records desired DOWN and retains the failure latch and diagnostic until the next explicit START. Responses use bounded ASCII tokens such as `OK ACCEPTED`, `OK UNCHANGED`, `ERR CONFLICT`, `ERR BUSY`, `ERR BAD_REQUEST` and `ERR NOT_FOUND`. A reply carries instance and revision where applicable.

STATUS includes desired/observed state, generation, PID when present, health mode/evidence, last cause, exit code or terminating signal, retry count, next deadline and progress age. All tokens have fixed upper bounds. EVENT returns at most one record and a cursor. A cursor older than the ring gets GAP with the oldest retained sequence. Return END when current. The CLI can iterate to export JSONL. On its first EVENT query the client discovers the current instance using `INSTANCE=-`; a changed instance invalidates an existing cursor.

### Operator behavior and fields

| Operation | Result |
|---|---|
| `status NAME` | Returns `OK STATUS` plus the instance ID, service, revision, desired and observed states, current generation and PID. A zero PID means the worker has no recorded PID. `cause`, `last_generation`, `stage`, `errno`, `exit` and `signal` describe the last terminal result. `stopping_cause` describes current termination. Exit −1 and signal zero denote absent wait evidence. |
| `start/stop/restart NAME` | The CLI obtains the current revision, then sends one conditional request. A conflict returns nonzero. If the request was sent and the acknowledgement is lost, it queries status once and exits 2. A successful acknowledgement can precede the worker's actual start or exit. |
| `events [AFTER_SEQUENCE [INSTANCE]]` | Exports JSON Lines up to the newest sequence observed on the first reply. Records produced later are available on the next call. Passing the saved instance binds a resumed export to its original session. Empty history at cursor zero is valid. |
| GAP | A cursor below `oldest - 1` missed events. The CLI outputs a gap record, resumes at the oldest retained sequence and exits 3. The cursor `oldest - 1` can still retrieve every subsequently retained event. A future cursor returns `ERR BAD_CURSOR`. |

The wire accepts one ASCII frame per connection with exactly one space between tokens and no trailing newline. Replies start with `OK` or `ERR`, followed by a result token and optional `key=value` fields. An accepted mutation returns `instance` and the updated `revision`. Errors include `CONFLICT`, `BUSY`, `INVALID_STATE`, `SHUTTING_DOWN`, `NOT_FOUND`, `BAD_REQUEST` and `LIMIT`. Authorization is checked on accept, before any frame is processed.

STATUS reports cumulative automatic relaunches in `retry_count` and the failure history count maintained by the retry policy in `failure_count`. `deadline_kind` and `deadline_ns` identify the current absolute monotonic deadline. For a process-only worker, `evidence=process_only` records exec handoff and `progress_age_ns=none`. For monitored workers, `evidence` advances through exec, readiness and completed work. `progress_sequence` and `sample_ns` identify the latest accepted evidence. The sample time initially belongs to READY. `progress_age_ns` is available after the first completed sample while RUNNING. `missed` counts skipped sequence numbers and `ignored` counts duplicate or reordered packets. `window` is the number of adaptive training intervals, up to 32. `interval_ms` reports the effective timeout. These counters reset on each launch. `health_fault` identifies the failure detail in status and in the retained event for that generation.

Two further STATUS fields apply to the entire daemon instance. `control_pressure` counts pauses caused by unavailable control resources. `max_timer_lag_ns` records the largest observed lateness on reading the shared timerfd after its armed deadline. Both reset at daemon start.

Event queries return `instance`, `oldest`, `newest` and cumulative `overwritten`. Each event also contains its `sequence`, monotonic `time_ns`, service, revision, action, desired/observed state, PID and cause. On a finished event, `generation` identifies the reaped worker and `state_generation` identifies the generation owning the reported post-transition state. These can differ when a replacement was reserved immediately after collection.

## Worker health protocol v1

Only a monitored worker inherits a private sequenced-packet FD 3 with `SVCGUARD_HEALTH_FD=3`. One socketpair belongs to one generation. Use two simple ASCII packets, bounded to 96 bytes, with an exact token count and unsigned decimal integers. Time is CLOCK_MONOTONIC nanoseconds from the same host/guest kernel.

```text
V1 READY <sampled_monotonic_ns>
V1 PROGRESS <completed_work_sequence> <sampled_monotonic_ns>
```

Send READY once initialization is complete. The sensor emits PROGRESS after each completed sample. A periodic service must have a defined maximum healthy work interval. An idle request-driven server uses process-only mode unless it implements a meaningful application probe. Sequences start at one and may skip ahead when a nonblocking write encounters EAGAIN. Each skipped number is counted. The gap interval is excluded from adaptive training. Require strictly increasing sequences and sample times, valid bounds and a current generation. Reject future times, samples predating launch and malformed packets. Ignore duplicates without refreshing deadlines. A closed channel while the worker lives is a health failure. A known child exit takes precedence over simultaneous channel closure. A genuine process-only service has no FD 3 contract.


A valid sample exactly on its previous deadline is timely. The receiver evaluates queued packets before expiring the current deadline. It reads up to eight packets per worker per pass, rotates the first service, and records `overrun` when four successive batches each leave more queued data. On channel closure the receiver retires the FD and gives the reaper up to 20 ms to obtain an exit status. An unexplained closure records `channel_closed`. Invalid messages, including ancillary FDs and zero-length packets, fail the generation. Linux also returns zero on peer closure, so an empty packet uses the same closure handling. Health failures use the normal TERM, grace, reap and retry path.

The sample worker accepts `--period-ms N` (10–60000, default 250), `--input /absolute/path` (default `/proc/loadavg`) and optional `--observe /absolute/socket`. The optional `--phase aligned` schedules the first reading on the next monotonic period boundary so cooperating periodic readers can share wakeups. The default first reading is one period after readiness. The input is a regular file or FIFO whose first field is a finite number. A completed read can be verified independently by binding an AF_UNIX datagram receiver before launch. With observation enabled the worker sends one ASCII datagram containing `PID SEQUENCE VALUE`, then sends PROGRESS. An invalid reading or failed observer delivery ends the worker with a nonzero exit. A full health socket drops that progress packet while the sequence continues to advance.
