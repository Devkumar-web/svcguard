# Requirements and scope

## Users and operating envelope

The operator needs to see the last failure reason, request a state change and tell when it actually completed. The worker author needs a small progress-reporting interface. The platform integrator needs repeatable builds, predictable boot and shutdown, and files that work on a read-only root filesystem. The evaluator needs repeatable failures with an independent measure of service recovery.

The first release manages up to 32 configured services on one host. Each is a trusted direct child that remains in the foreground under the supervisor's UID. Workers may have threads. The worker contract excludes surviving helper processes, daemonization, privilege-changing executables and dependencies between services. Programs without a suitable cadence use process-only monitoring. The supervisor runs with ordinary user privileges. Init, boot ordering, user creation and power management belong to the image.

## Release requirements

| ID | Requirement | Observable acceptance condition |
|---|---|---|
| R01 | Validate the entire manifest before side effects. | A bad final section prevents all launches. The standalone checker reports failure and never executes the configured paths. |
| R02 | Launch a named worker with literal arguments and controlled descriptors. | The fixture sees exactly the intended argv, environment and FDs. Missing executable and permission errors are distinguishable in status. |
| R03 | Track operator intent independently of observed state. | A completed stop leaves zero live children for that service, including when a retry was pending. Another service continues serving. |
| R04 | Detect child exit and collect its kernel status. | Simultaneous exits are all reaped. Each run has exactly one recorded terminal outcome. |
| R05 | Implement process-only, fixed-timeout and bounded adaptive monitoring. | Process-only workers need no changes. A periodic worker must prove readiness and subsequent work progress. Stale progress cannot extend a new run. |
| R06 | Recover from eligible failures within a finite retry budget. | Backoff is bounded and interruptible. Repeated failures latch FAILED. Only an explicit start can clear that latch. |
| R07 | Offer a local status, start, stop, restart and event interface. | A stale command cannot undo a newer operator decision. Status distinguishes accepted intent, observed state and health evidence. |
| R08 | Bound shutdown and contain uncertainty. | Escalate a worker from TERM to KILL at the configured deadline. Report a worker still awaiting reaping. Block any overlapping replacement. |
| R09 | Control instance ownership and trust boundaries. | A second instance leaves the first intact. An unexpected owner, symlink or dirty previous run blocks unsafe takeover. |
| R10 | Keep memory, descriptors and event-loop work bounded. | At published service/client caps, deadlines and status still make progress. A slow client can be dropped and an overloaded collector cannot block workers. |
| R11 | Explain every lifecycle transition to an operator. | Status includes generation, last cause, exit code or signal, retry count and last progress age. Event loss has an explicit counter. |
| R12 | Run on a reproducible embedded image. | From a fresh boot on QEMU, the manifest validates, services launch under a dedicated UID and shutdown is clean. A previous known-good image can be booted. |
| R13 | Make reliability claims with evidence. | Unit, integration, soak, resource and recovery tests produce dated records tied to a build. Publish policy results alongside raw samples and failures. |

## Budgets to validate

These are proposed engineering targets for the release experiment. Record the measured value even when a target fails.

| Quantity | Proposed envelope or gate |
|---|---|
| Workload | Functional capacity test at 32 services and 16 control clients. Performance reference at 8 periodic workers, 4 updates per second each, on a 2-vCPU/256 MiB AArch64 guest. |
| Supervisor footprint | At reference load, release binary, supervisor RSS ≤ 8 MiB and idle/control-light CPU ≤ 2% of one guest CPU averaged over 60 seconds. Measure workers separately. |
| Recovery | With 1 s fixed timeout, cooperative shutdown, first retry and 250 ms periodic work, target p95 ≤ 2 s from injected stall to first verified useful response. Report forced-stop runs separately. |
| Correctness | Zero overlapping generations, zombies at quiescence or unintended restarts following an acknowledged and completed stop. |
| Soak | After warm-up, 1,000 sequential start/exit cycles return open FD count to the quiescent baseline. A one-hour run reports RSS trend, event loss, failures and live children. |

## Decisions and remaining risks

- This is user-space system software. Kernel scheduling, device-driver design, hardware watchdogs and real-time deadlines are outside the first release evidence.
- A trusted worker sharing a UID could alter files or signal peers. Independent UIDs, service containment and authenticated remote administration would change the deployment model.
- A process can survive KILL while waiting in uninterruptible kernel I/O. A parent cannot recover a machine-wide hang, kernel panic or power loss. Record which failures require platform recovery.
- The manifest is persistent. Manual desired state and event history are scoped to a supervisor session. A clean relaunch or fresh boot reapplies the manifest's autostart settings.
- Emulated timing is specific to the guest and host used. Claims about board latency, energy or hardware watchdog reset require board measurements.
