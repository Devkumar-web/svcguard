# Architecture and lifecycle

## Components and data flow

```text
 operator -> svcctl -> local control socket --+
                                               |
 init -> svcguardd -> epoll loop <--------------+---- signalfd (CHLD, TERM, INT)
                         |                     +---- timerfd (earliest deadline)
                         |                     +---- per-run exec pipe and health socket
                         v
                 lifecycle state machine --> spawn / signal / reap
                         |                       |
                         +--> bounded events     +--> sensor worker or existing server
                                                       |
                   independent test probe <------------+ useful output
```

One event-loop thread owns the service table. No lifecycle mutex is needed. Configuration becomes immutable after startup. The lifecycle core accepts an event, a monotonic timestamp and the current record, and returns a state update and ordered effects. Linux-specific code performs those effects and feeds failures back as events. Policy calculations have no I/O. Unit tests drive the same core with a fake clock.

## One service record

Store the configuration index, desired UP/DOWN, observed state, instance-scoped intent revision, generation, child PID/pidfd, startup evidence, last progress sequence/time, deadline kind/time, termination cause, last exit status, retry history and recent valid intervals. Each run owns its exec-error pipe and optional health socket. Bounded storage is sized from the manifest and protocol limits. Epoll notifications wake the reactor. Each pass inspects the currently owned descriptors in the service table and tags lifecycle notices with their generation. Closing a generation’s private socket retires its input, including any unread packets.

## Lifecycle

| Observed state | Entry and exit |
|---|---|
| STOPPED | No owned child or restart timer. START sets desired UP and begins STARTING. |
| STARTING | Allocate a new generation before attempting spawn. Await child setup and the applicable readiness evidence. Spawn failure or unexpected exit enters the failure path. A startup timeout stops the live child first. |
| RUNNING | Process-only means exec handoff was observed and the child has not been reaped. Its health evidence is `process_only`. Monitored workers additionally supplied READY. Only valid progress extends their deadlines. |
| STOPPING | A live child has been asked to exit. Record the initiating cause. TERM once, then KILL once at grace expiry. Continue reaping. Report an overdue reap and hold the slot if the child persists. |
| BACKOFF | No child is owned. A generation-tagged retry is scheduled. STOP cancels it. Recheck desired state, generation, budget and global shutdown before launching. |
| FAILED | No child remains and the failure budget is exhausted, or a per-service launch precondition requires repair. Explicit START clears the latch and history and attempts a new run. |

**Exit decisions.** A requested stop ends in STOPPED. An accepted restart requests exactly one replacement after reaping. A spontaneous exit with code zero completes the service and sets desired DOWN. A nonzero exit, fatal signal, failed exec, readiness failure or watchdog timeout counts as one failed generation. Preserve the initiating cause even if stopping a hung worker produces exit code zero. An operator STOP overrides a queued restart. A fresh explicit START after STOPPED begins a fresh retry history.

**Retry rule.** At failure time t, discard entries at or before t − 60 s, then insert the current failure. On the fifth failure in that window enter FAILED. For the first four use 100, 200, 400 and 800 ms delays respectively. With no failures remaining inside the window the next failure starts at 100 ms. Deterministic delays make this single-device experiment reproducible. Planned operator restarts do not count. Permanent setup errors such as missing executable or EACCES latch FAILED immediately with their specific cause. Transient resource errors use the bounded retry path.

## Startup transaction

1. Validate the entire manifest, verify required kernel facilities and provisioned capacity, and inspect trusted parent directories. Take the instance lock and establish the session marker before binding the socket or launching children. Runtime ownership and dirty-start rules are in [the file contract](interfaces-and-files.md).
2. Block the handled signals before forking. Create epoll, signalfd, timerfd, the listener and one reserved emergency FD with close-on-exec. Install the event registrations before enabling autostart.
3. For each spawn, create a close-on-exec error pipe and, if needed, a private Unix sequenced-packet socketpair. A single-threaded parent forks and records the child. The child sets a parent-death signal, rechecks its parent against the PID captured before fork, restores the worker signal mask/dispositions, maps stdio and its optional health FD, closes unrelated descriptors and calls `execve` on the configured absolute path. Use collision-safe descriptor mapping even when stdio was initially closed. On a setup or exec error write a small fixed stage/errno record to the pipe and use `_exit`. [Linux exec semantics](https://man7.org/linux/man-pages/man2/execve.2.html) · [Parent-death signal](https://man7.org/linux/man-pages/man2/PR_SET_PDEATHSIG.2const.html)
4. Open a pidfd while the parent still owns the unreaped child. Prevent automatic reaping and allow only the central reaper to collect it. If acquiring resources after fork fails, terminate the still-owned child and reap it before retry. Only this rollback path may use the numeric PID, and only before any wait can release that PID. [Linux pidfd creation](https://man7.org/linux/man-pages/man2/pidfd_open.2.html) · [Signalling through a pidfd](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html)
5. Accumulate partial error-pipe reads. A complete error record wins over EOF. EOF alone does not prove application readiness. Reconcile a simultaneous exit and buffered startup evidence before reporting status. A progress-aware worker must pass both the exec handoff and READY checks before entering RUNNING.

## Event ordering and fairness

- Block SIGCHLD and read it via signalfd. Standard signals can coalesce, so on notification drain `waitpid(-1, ..., WNOHANG)` until no more exits are ready. Handle EINTR. Record unknown PIDs as invariant violations and clean up their wait status. Decode normal exit versus terminating signal. [Linux wait semantics](https://man7.org/linux/man-pages/man2/waitpid.2.html) · [Linux signalfd](https://man7.org/linux/man-pages/man2/signalfd.2.html)
- Use level-triggered epoll and nonblocking I/O. Within each bounded batch, latch global shutdown first. Then capture terminal evidence and exit status, apply accepted control commands in processing order, consume available valid progress, and finally evaluate due deadlines and emit effects. Both exit status and exec error may arrive in either order. Keep a closing generation's diagnostics until the pipe is resolved. STOP accepted in the same batch suppresses a retry. A command waiting unread in the kernel takes effect when accepted. [Linux epoll](https://man7.org/linux/man-pages/man7/epoll.7.html)
- Use one absolute CLOCK_MONOTONIC timerfd set to the earliest deadline. With 32 services, scanning a fixed table is simpler than maintaining a heap. On wake, recompute due work from the current clock. Carry service identity and generation in timeout actions. A heartbeat sampled after its prior deadline cannot retroactively cure the miss. A queued timely beat extends only from its actual sample timestamp. [Linux timerfd](https://man7.org/linux/man-pages/man2/timerfd_create.2.html)
- Budget 16 control operations per loop pass and 8 health packets per ready worker. Rotate the first serviced slot. If a worker exceeds the negotiated cadence continuously, declare a protocol overrun and follow its failure policy. Cap clients and impose a 1 s request/reply deadline. Do not drain an unbounded client queue before checking timers.
- During shutdown reject new starts, cancel every retry, set every intent DOWN, and send TERM to all live workers before waiting on any one. On grace expiry send KILL. Remove the session marker only after every child is reaped and the owned listener is removed. Platform init owns any final system-wide shutdown deadline.

**Global errors.** If initialization fails, unwind acquired resources in reverse order and report the failing stage. Remove this instance’s marker only after proving it owns no surviving children or listener. If epoll, the timer source or the reaper becomes unusable after startup, stop accepting work and exit nonzero after best-effort child shutdown. Retain the marker whenever cleanup is uncertain. Count loop lag, capacity rejections, dropped progress and lost event records so overload can be distinguished from a worker failure.

## Invariants to test after each event

1. At most one unreaped child is owned per service.
2. A replacement requires both desired UP and a fully released previous generation.
3. Each generation records one terminal cause and charges at most one failure against its budget.
4. An old registration, deadline, progress report or CLI revision cannot alter a new run.
5. A stopped service has no child, no pending restart and no live per-run descriptors.
6. Acknowledging a command records accepted intent. Completion is observable separately in status.
7. Global shutdown prevents every subsequent spawn, including from an already-ready retry timer.

## Phase 1 model contract

The implemented entry points are [lc_init and lc_step](../src/core/lifecycle.h). One initialized record represents one service in one daemon instance. A single owner supplies events, absolute monotonic nanoseconds and the current record. Each call returns a decision plus at most one external effect. The updated record carries the current timer and status. The model allocates no heap memory, reads no clock and performs no I/O.

| Input or output | Contract for the Linux and control adapters |
|---|---|
| Initialization | Start STOPPED at revision and generation zero. After global boot checks, submit an ordinary START for each configured autostart service. |
| Operator request | The control layer checks instance identity and resolves the service, then supplies the expected intent revision. A stale revision loses even if a request happens to match the current desired state. A natural clean completion changes intent to DOWN and advances the revision. |
| SPAWN | The new generation reserves its slot immediately. Dispatch effects once, in order. Before a deferred fork, verify the generation is still STARTING and pending. If a stop or shutdown won before fork, confirm cancellation with FINISHED and an empty wait result. A pending launch must eventually resolve. |
| ATTACHED | An actual direct child now exists. If STOP arrived after the fork but before this observation, the model immediately emits one TERM. The adapter must keep ownership until it has collected the child's terminal status. |
| EXEC_OK and READY | Supply the evidence sample time separately from the time of event delivery. They can arrive in either order. A timely sample queued by the deadline can satisfy startup if processed before the timer; a sample after the deadline initiates a stop. The original READY sample remains available to the watchdog until the generation finishes. |
| FINISHED | Certify that the slot can be released. Combine the setup outcome, errno and actual exit code or signal in one observation. A pre-fork failure has no wait status. A rolled-back fork may report a wait result even before ATTACHED. After ATTACHED a real wait result is required. Receipt of a signal or a request to terminate is insufficient evidence of release. |
| Terminal cause | Preserve the event that initiated termination separately from the actual exit status. Exit code zero completes a process-only service; a monitored worker exiting cleanly before startup completes records an early exit. An explicit STOP suppresses recovery. An accepted explicit replacement takes precedence over automatic retry at reap. |
| Timer | Capture service identity, generation, kind and absolute expiry when arming. Recheck all four before a timeout. A grace expiry emits KILL once. A second grace interval without a reap marks the child overdue and retains its slot. A timer from a cancelled retry has no effect. |
| Retry accounting | Count eligible automatic failures at terminal confirmation and expire old entries on the next insertion. A stop or explicit replacement suppresses automatic retry accounting for that terminal event. Operator restarts retain prior history. A fresh START from STOPPED, FAILED or an intentional stop clears history. |
| Health failure | The watchdog validates sample times and sequences and maintains the configured deadline. A missed progress deadline yields watchdog_timeout. A malformed frame, unexplained EOF or sustained flood yields protocol_error. The lifecycle model handles termination and recovery. |
| Global shutdown | Latch shutdown before dispatching retries, then submit SHUTDOWN to every service. New START/RESTART requests are rejected. Committed forks are reconciled and terminated. A service cannot emit a new SPAWN after its shutdown latch is set. |
| Numeric limits | Reject a timestamp earlier than the last applied transition. Bound millisecond settings to the manifest limits and saturate deadlines at the largest representable nanosecond value. Generation IDs never wrap. At revision exhaustion, STOP and shutdown still work and new starts or restarts require a fresh session. |

For the stop/retry race, a service in BACKOFF has an empty slot. If STOP is processed first it disarms the timer and the old retry becomes stale. If the timer wins, SPAWN reserves a new generation. STOP then retains that reservation until cancellation or actual reaping is confirmed. Only then does the model report STOPPED.

## Phase 2 Linux adapter

The [reactor](../src/linux/reactor.c) connects the model to signalfd, timerfd, epoll and the single child reaper. Signal handling takes priority over launches. It drains child exits to quiescence, reconciles exec evidence, services due model timers, then processes reserved launches. It checks again for collected children before sleeping because a shutdown check between forks can also consume a coalesced SIGCHLD notification. Readiness wakes the owner. Each pass inspects the current table of at most 32 services, so an old epoll notification carries no authority to act on a recycled descriptor.

The [spawn adapter](../src/linux/child.c) creates an exec-error pipe and a separate, one-byte start gate. The child installs its parent-death signal and verifies the original parent before waiting on the gate. The parent obtains the pidfd, registers the exec pipe, checks for shutdown, and confirms attachment before releasing the worker. Closing the gate cancels a pending launch. After a post-fork failure the parent retains ownership until reaping. Only the single reaper's pre-pidfd rollback uses a numeric PID. Each worker uses its own process group so a terminal interrupt reaches the supervisor first. Executable path checks run inside the child so a storage delay cannot block sibling timers. The child restores its signal environment, remaps all three standard descriptors, closes unrelated FDs and enters the configured executable with literal arguments. [Linux parent-death signals](https://man7.org/linux/man-pages/man2/PR_SET_PDEATHSIG.2const.html) · [Linux descriptor cleanup](https://man7.org/linux/man-pages/man2/close_range.2.html)

A failed exec reports its stage and errno on a close-on-exec pipe. After waitpid confirms exit, the parent reconciles any remaining pipe bytes before publishing one terminal observation. A program that itself exits 127 is distinguishable from an unavailable interpreter. On graceful shutdown the owner sends TERM to all live children before waiting, escalates each at its own deadline, and retains ownership if a reap is overdue. A fatal reactor error triggers best-effort parallel termination with a bounded cleanup attempt. A dirty marker remains if ownership or collection is uncertain.

The [runtime module](../src/linux/runtime.c) opens the manifest relative to a validated directory, obtains the instance lock, and exclusively creates the active marker. Cleanup checks the original inodes while still holding the lock. Directory traversal allows trusted sticky temporary ancestors and requires a private final runtime directory. Program lookup checks each symlink hop and rejects writable-by-others, set-ID and file-capability executables. Workers use no-new-privileges. The deployment owner must keep executable and interpreter trees trusted and stable during launch. A clean daemon restart reloads the manifest. Process-only supervision observes exec handoff and process exit. Monitored services also supply READY and evidence of completed work.


## Phase 3 operator interface

The listener is bound relative to the verified runtime directory and the daemon retains an inode handle for cleanup. It removes its own socket before clearing the active marker. A replacement path is preserved and the marker stays dirty. Both ends verify SO_PEERCRED. Frames with passed FDs are rejected using a zero-length ancillary buffer and truncation detection. Linux closes descriptors for which the receiver supplied insufficient ancillary space. [Linux Unix-domain sockets](https://man7.org/linux/man-pages/man7/unix.7.html)

The single reactor owner processes shutdown and exits, then a bounded control pass, followed by due timers and reserved launches. Each accepted client gets one second for the complete request and reply. At most 16 slots are active. The first serviced slot rotates, and writable interest is enabled only while a reply is pending. Saturation pauses listener interest. The same monotonic timer that wakes service deadlines also wakes client expiry and descriptor-pressure recovery.

The 256-entry event ring is independent of stderr. Each record is copied at the transition; exporting history never adds events or extends an export's initial sequence boundary. Commands, terminations, retry reservations, successful exec handoffs and the final wait result share the same ordered sequence. A finish records the old generation even when the model has already reserved the next one.
