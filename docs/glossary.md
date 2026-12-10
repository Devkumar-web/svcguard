# Terminology

Read the first column as the words you might hear in a design review or viva. The last column connects each term to work in this repository.

| Term | Meaning | Where it matters |
|---|---|---|
| Supervisor / worker | A supervisor owns the lifecycle of programs it starts. A worker performs the application workload. | `svcguardd` supervises the sensor reader and the optional key-value server. |
| Daemon / init / PID 1 | A daemon is a long-lived service. Init starts system services and has special process-reaping duties as PID 1. | Existing init runs our supervisor in the foreground. |
| User space / kernel space | Applications request protected OS operations through system calls. | Our C code runs in user space and asks the kernel to create, watch and signal processes. |
| Process / thread | A process owns resources such as its address space. Threads within it share much of that state. | Workers run in separate processes. One thread owns the supervisor's lifecycle state. |
| PID / pidfd | A PID is a reusable numeric identifier. A pidfd is a kernel handle to a particular process. | Display the PID. Use the current run's pidfd to send signals. |
| Parent, direct child, orphan, zombie | An orphan outlives its parent. A zombie is a terminated child whose exit status has yet to be collected. | Parent-death handling reduces orphan risk. Draining `waitpid` collects zombie children. |
| Fork / exec / reap | Fork creates a child, exec replaces its program image and a wait operation collects its status. | Three distinct stages with different failure paths. |
| File descriptor (FD) / close-on-exec | An FD is a process-local reference to a kernel object. The close-on-exec flag removes an FD across successful exec. | Control sockets and internal pipes must stay out of worker programs. |
| Signal / signal mask / signalfd | A signal notifies a process. A mask controls delivery. Linux can expose blocked signals through an FD. | The event loop receives shutdown and child-exit notifications. |
| Pipe / EOF | A pipe is a byte stream. The reader sees end-of-file after all writers close and buffered data is read. | An exec-error pipe carries setup failures. EOF is interpreted alongside child exit/readiness evidence. |
| IPC / Unix-domain socket | Interprocess communication on the same host. Unix-domain sockets can preserve packet boundaries and expose peer credentials. | A pathname socket serves the CLI. A private socketpair carries worker progress. |
| epoll / level-triggered / nonblocking | epoll waits for FD readiness. With level triggering, an unread source remains ready. A nonblocking call can return EAGAIN. | Bound work per source and return to unfinished sources on a later pass. |
| EINTR / EAGAIN | An operation was interrupted, or making progress would currently block. | Retry an interrupted operation when appropriate. Wait for readiness after EAGAIN. |
| Monotonic time / timerfd | Monotonic time measures elapsed time independently of wall-clock changes. A timerfd reports timer expirations through an FD. | Use absolute monotonic deadlines for startup, health, retries and shutdown. |
| State machine / invariant | A state machine defines allowed transitions. An invariant is a property that must hold after every transition. | The next generation may start only after its predecessor has been reaped. |
| Desired state / observed state | Desired state records operator intent. Observed state records what the supervisor has seen. | A service can be desired DOWN while it is still STOPPING. |
| Generation / revision / instance ID | A generation identifies one launch attempt. A revision orders operator intent. An instance ID changes on supervisor restart. | Reject an old timer, a repeat control command or a request aimed at a previous daemon. |
| Readiness / liveness / progress | Readiness means the worker can begin serving. Liveness means it is still present. Progress means it completed useful work. | The sensor sends READY after initialization, then a progress record after each completed sample. |
| Watchdog / heartbeat | A watchdog evaluates a deadline. A heartbeat supplies evidence for extending it. | A heartbeat from a separate timer thread could continue during a deadlock. The worker must tie it to progress. |
| Grace period / backoff / retry budget | Time for orderly shutdown, a delay before relaunch, and a limit on repeated retries. | Bound the damage from stubborn workers and crash loops. |
| Idempotence / race / backpressure | Repeating an idempotent request has the same effect. A race depends on event order. Backpressure occurs when a consumer falls behind. | STOP can repeat, an exit can race a restart, and an unread client response has a finite lifetime. |
| Atomic rename / advisory lock | Rename within one filesystem can replace a pathname atomically. An advisory lock coordinates cooperating processes. | Publish complete configuration updates and prevent competing supervisors in one runtime directory. |
| RSS / CPU time / FD baseline | Resident set size is memory currently resident in RAM. CPU time measures execution. A baseline is a quiescent reference count. | Measure footprint and compare owned FDs before and after restart storms. |
| Fault injection / ground truth | A test deliberately introduces a known failure. Ground truth is the independent record of when it happened and when useful work resumed. | Distinguish a real hang from a slow healthy sample. |
| False restart / p95 / downtime | A false restart interrupts a healthy worker. p95 is the 95th percentile. Downtime lasts until useful output returns. | Compare policies at similar false-restart rates and retain failed recoveries. |
| Cross-compilation / root filesystem / QEMU | Build code for a different CPU, package its runtime filesystem and boot it on an emulated machine. | Buildroot produces the AArch64 image. QEMU boots it for repeatable integration tests. |
| ASan / UBSan / GDB / strace | Memory and undefined-behavior instrumentation, a debugger and a system-call tracer. | Diagnose bad memory access, then trace a real lifecycle failure and add a regression test. |

A representative lifecycle is `fork → exec → READY → progress → missed deadline → TERM → reap → backoff → new generation`. An operator STOP cancels the pending recovery. A process-only worker skips READY and progress messages.
