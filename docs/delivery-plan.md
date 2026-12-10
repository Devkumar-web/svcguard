# Implementation and delivery plan

The order below is the dependency order. The week ranges are a suggested 12-week semester schedule for one developer with access to a Linux machine. Advance on the exit evidence, even if the calendar changes. P0 through P5 cover host Linux. See the [P6 runbook](embedded-runbook.md) and [P7 results](results.md) for the AArch64 release and remaining limitations.

| Phase | Build and decision | Exit evidence |
|---|---|---|
| **P0 · Specification and manifest** · week 1 | Establish the trust boundary, glossary, states, file layout and budgets. Implement the manifest checker and one documented example. | Native and sanitizer builds pass the CLI manifest suite. The example validates and no executable runs during checking. |
| **P1 · Lifecycle model** · week 2 | Write a small pure-C transition function and fake clock. Implement desired/observed state, generation/revision, failure windows and cancellation. | Table-driven tests cover every allowed state transition and illegal action. Enumerate short traces of STOP, EXIT, TIMEOUT and RETRY; check invariants after each event. |
| **P2 · Linux process supervisor** · weeks 3–4 | Add the single-instance directory, dirty marker, controlled spawn, pidfd, exec-error pipe, signalfd and central reaper. Start with one configured foreground worker. Extend to concurrent workers. | Real fixture covers quick exit, bad executable, simultaneous exits and TERM/KILL shutdown. FD and child counts return to baseline. A second daemon cannot disturb the first. |
| **P3 · Operator interface and events** · week 5 | Add svcctl, peer validation, bounded requests and event ring. Make status sufficient to diagnose a failed run. | Two clients issue conflicting mutations; one wins the revision check. A lost response cannot create a second restart. Event export reports an overrun. |
| **P4 · Progress watchdog** · weeks 6–7 | Add the sensor worker, READY/progress protocol, monotonic fixed watchdog, then adaptive policy. Keep policy functions testable with a fake clock. | Detect a live but stalled reader; recover it while an independent sibling answers. Demonstrate duplicate/stale heartbeat rejection and pass all policy boundary tests. |
| **P5 · Hardening and debugging** · week 8 | Exercise acquisition rollback, exhaustion, client flood, shutdown race, unclean restart and resource caps. Use sanitizers and syscall traces to diagnose failures. | Pass applicable F01–F32 tests, documenting platform-only cases for P6. Retain a root-cause note with trigger, trace, fix and regression test. Complete the 1,000-cycle test. |
| **P6 · Embedded integration** · weeks 9–10 | Pin a Buildroot release/toolchain and kernel config. Add a BR2_EXTERNAL package, dedicated UID, read-only root, /run tmpfs and a boot hook under existing init. Target QEMU AArch64 virt. | Fresh build and boot transcript, host and guest version metadata, on-boot status, two-UID tests, shutdown, dirty-run reboot recovery and rollback to a known-good image. |
| **P7 · Evaluation and handoff** · weeks 11–12 | Freeze the binary and evaluation protocol, run the paired study and soak, analyze results and document limits. | Raw dataset, reproducible analyses, recovery/false-restart plot, resource table, operator runbook and a short demonstration from boot to useful recovery. |

**Completed P1 gate.** The [lifecycle tests](../tests/unit/test_lifecycle.c) exercise all six states and every specified state-to-state edge. They check the complete command matrix, opposite race orderings and the retry-window boundary down to one nanosecond. The bounded exploration uses 13 possible inputs at each of four steps, starting in six states and two monitoring modes.

**Completed P2 gate.** The [host process suite](../tests/integration/test_process.py) verifies exec handoff, wait status, simultaneous exits at the 32-service limit, stop during fork, forced shutdown, crash recovery boundaries, and descriptor counts after acquisition failures. A start gate prevents workers from entering application code during a rolled-back launch. The 64-round stress profile exercises 2,048 rapid launches, half ending in an exec error.

**Completed P3 gate.** The [operator tests](../tests/integration/test_control.py) exercise conditional mutations, restart with a lost reply, terminal-generation reporting, event loss and resume, socket replacement, and worker recovery with 16 occupied client slots. Both ends check the kernel-supplied peer UID. The host suite uses fault injection for the mismatched-UID branch. The disposable guest still owns the actual two-account deployment test in P6.

**Completed P4 gate.** Both policies recovered a sensor blocked reading a FIFO. The host test observes the first replacement sample through a separate datagram socket and checks sibling requests across the restart. Protocol tests cover stale endpoints, timestamp replay, queue delay, flood isolation and acquisition rollback. Deterministic tests cover the adaptive window, rounding and bounds. [Health integration suite](../tests/integration/test_health.py) · [Policy tests](../tests/unit/test_watchdog.c)

**Completed P5 host gate.** Linux integration tests exercise resource exhaustion, client readmission, delayed child collection, atomic manifest publication and a crash during cleanup. The release runner checks every one of 1,000 sequential exits against the descriptor baseline and measures the daemon under an eight-sensor load. A retained syscall trace explains the full-destination export fix. [Hardening results and verification boundaries](phase5-hardening.md)

## Development and review

| Tool or activity | Purpose and evidence |
|---|---|
| GCC/Clang and C17, warnings as errors | Build the deployed C program from a clean checkout. CI should compile with both compilers when available. The embedded build uses the target compiler; Python runs on the host. |
| Python standard library integration harness | Start each test in a private directory. Use explicit readiness barriers, deadlines and independent probes. Capture child output and clean up only processes created by that test. |
| ASan, UBSan and leak diagnostics | Run the host suite with instrumentation. Also verify kernel resources with /proc because a memory sanitizer cannot establish that children and FDs were released. |
| GDB, strace, ps and /proc | Diagnose signal handling, descriptor inheritance and exit races. Trace the fixture and supervisor together when reproducing a failure. Capture useful traces without benchmarking under a tracer. |
| Change review and CI | Keep changes scoped by phase. Every behavior change supplies a failing-before/passing-after test, or a documented reason a platform test is required. Run native tests on each change, image smoke tests at integration, and soak/benchmarks for release candidates. |
| Buildroot and QEMU | Pin source versions and checksums. Preserve defconfig, external tree, compiler version and a reproducible boot command. Record the machine model, CPU, vCPUs, memory and host. [Buildroot manual](https://buildroot.org/downloads/manual/manual.html) · [QEMU Arm virt](https://www.qemu.org/docs/master/system/arm/virt.html) |

## Operator procedures to ship at P6

1. **Install and boot.** Provision the dedicated user and boot-scoped runtime directory. Check manifest ownership, run the checker, then start the foreground daemon under init. Surface a nonzero startup exit and its reason on the boot console.
2. **Inspect a failure.** Read service status and event history. Distinguish bad exec, normal completion, crash, missed startup, missed progress and delayed reap. Use the independent application probe before declaring recovery.
3. **Repair a service.** For a transient application problem, fix the cause and explicitly start a FAILED service. For a manifest change, validate and atomically publish the file, then cleanly restart the daemon in a maintenance window. Autostart reapplies and transient stop requests are lost.
4. **Recover a dirty instance.** Leave the active marker and unexpected filesystem objects intact. Record the error, inspect the previous instance and reboot the managed guest/device through the platform. Preserve evidence externally first when available. Never signal a PID copied from old status.
5. **Roll back a release.** Keep the previous image and matching manifest. Stop the new system cleanly where possible, boot the known-good pair and verify service readiness and a real application operation. Test this in QEMU before release.

## Release evidence checklist

Record the source revision, compiler, dependency versions, image hash, exact commands, configuration, test outcomes and remaining unsupported cases. Publish only measurements from the frozen build. Keep a one-page architecture diagram, one fault-to-fix trace, one raw benchmark run and a three-minute demo alongside the final report. A production deployment on physical hardware would also need validation on that hardware and an owner for rollout, observation and recovery.
