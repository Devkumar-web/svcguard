# Svcguard explained from the beginning

**M.Tech CSE project · Linux programming and system software**

Svcguard is a small Linux program that starts other programs, checks whether they are doing their jobs, and helps them recover from failures. Its most interesting feature is that it can detect a program that is **still alive but has stopped doing useful work**.

If you remember one example, remember this one. A reader should deliver four readings every second. Linux still shows the reader in the process list, yet the last reading is five seconds old. Would you trust the displayed value? Svcguard uses the time of the last successful reading to decide when to act.

## How to use this guide

- For a first understanding, read sections 1–4.
- To understand the code and your operating systems syllabus, read sections 5–10.
- For the experiment, results and limitations, read sections 11–13.
- For a practical demonstration and viva preparation, read sections 14–16.

## 1. What problem are we solving?

Imagine a small Linux computer in a factory. One program reads a temperature sensor. Another answers requests for stored information. At 2 a.m. the reader gets stuck waiting for input. Restarting the entire computer would also interrupt the working server.

Svcguard lets the computer deal with the reader separately. It can notice missing progress, request a clean stop, wait for the old reader to exit, and launch a replacement. If the problem keeps happening, it stops retrying and records the failure for an operator.

The factory is an example. **The actual project runs on Linux and on an emulated ARM computer.** Its example reader normally reads the first number from Linux’s `/proc/loadavg` file. This number represents recent system load. During experiments the reader uses controlled input so the test can deliberately delay a reading. No physical temperature sensor is required.

The second program is a separate key-value server. The reader and server are independent. The reader does not automatically save its samples into that server. The server gives us a way to answer a practical question during recovery — can another application still serve clients?

## 2. The words you need first

| Word | Plain meaning | Example here |
|---|---|---|
| Program | Instructions stored in a file | The sensor executable |
| Process | One running copy of a program | The current reader with PID 202 |
| PID | A number Linux assigns to a process | A replacement might get PID 240 |
| Service | A named job the operator wants available | The job stays named sensor when its PID changes |
| Daemon | A long-running program that provides a service | svcguardd supervises the workers |
| Worker | A program the supervisor starts and manages | The reader or server |
| Supervisor | A program responsible for the life of other processes | Svcguard |
| Watchdog | A timer that expects evidence of activity | It checks how long ago the reader finished useful work |
| Timeout | How long the supervisor is willing to wait | 1,000 milliseconds equals one second |
| Heartbeat | A message indicating activity | Here a progress message follows a successful reading |
| Recovery | Returning to useful service after a failure | An independently verified reading from the replacement |
| Embedded Linux | Linux running on a computer built for a particular task | The ARM gateway simulated in QEMU |

A **crash** means the process exits unexpectedly. A **hang** means the process remains present while work stops. A **healthy slowdown** means the work takes longer but would still finish. The hardest design decision is telling a hang apart from a healthy slowdown soon enough to be useful.

## 3. What runs where?

~~~text
Your development computer
  Python test runner and analysis
       |
       | boots an ARM machine and saves its console output
       v
  QEMU virtual machine, 2 CPUs and 256 MiB RAM
    Linux kernel
      BusyBox init and runsv
        svcguardd  <---- local requests from svcctl
           |
           +---- sensor-worker ----> completed readings
           |           |
           |           +-----------> READY and PROGRESS messages
           |
           +---- key-value server -> answers PING with PONG

    During tests, a separate observer checks readings and server replies.
~~~

| Component | Its job |
|---|---|
| **svcguardd** | Reads the configuration, starts workers, handles commands, tracks deadlines, collects exit status and decides what to restart. |
| **svcctl** | The operator’s command-line tool. It asks the daemon for status or requests a change. |
| **sensor-worker** | Reads a number periodically, checks it is valid, and reports progress. |
| **Key-value server** | Runs a separate C++ application that can answer real requests while the sensor recovers. |
| **sg-measure** | Runs inside the test guest. It introduces controlled failures, observes useful output, probes the server and measures resources. |
| **Python scripts** | Run on the development computer. They build images, boot QEMU, collect evidence, check results and generate the report. |

There are two levels of responsibility. BusyBox init starts the system and its boot scripts. Svcguard manages the application workers. If Svcguard itself dies unexpectedly, the reference image requires a fresh boot before starting another instance over a dirty runtime.

## 4. Follow one failure from beginning to end

This example uses a real recorded trial from the study. The reader was using a fixed one-second watchdog. Times below are measured from fault injection.

| Time | What happened |
|---|---|
| Before the fault | Reader PID 202 was completing readings. The observer had already seen useful output. |
| 0 ms | The test changed the input to a FIFO, a Linux file-like channel. The next read had to wait for data. |
| About 76 ms | The test restored the normal input path. The original reader was already holding the blocked channel open. A replacement would open the restored file. |
| About 821 ms | The supervisor detected missing progress and requested termination. |
| Between detection and recovery | Linux reported the old process’s exit. The supervisor collected it, waited through the retry delay and started generation 2. |
| About 1,199 ms | The observer received a valid reading from PID 240. Useful work had returned. |

**Why did a one-second watchdog detect this in 821 ms?** The timer started at the last successful reading. Some of that second had already passed when the test introduced the fault.

**Why did recovery take longer than detection?** The old process had to exit. The new one had to start and finish a reading. A PID by itself cannot demonstrate that the new reader works.

You can verify the numbers in [the raw trials](results/phase7-study-20261208T023611Z-2c0_lkws/trials.csv). Find batch 0, seed 1, profile blocked. The time columns ending in `_ns` use nanoseconds. Divide a difference by 1,000,000 to obtain milliseconds.

## 5. Technology stack and why each part is used

| Technology | What it does here | Subject connection |
|---|---|---|
| C17 | Implements the supervisor, command tool, reader and guest measurement program | Linux system programming, memory and resource management |
| C++17 | Implements the companion key-value workload | Data structures, server programming and concurrency |
| Linux kernel 6.12.117 | Provides processes, signals, timers, sockets, files and scheduling in the guest | Operating systems |
| POSIX and Linux system calls | Let C programs ask the kernel to perform operations | System software interfaces |
| Unix-domain sockets | Carry control and health messages inside the same machine | Inter-process communication, or IPC |
| TCP and RESP2 | Let the test send a real Redis-style request to the local server | Computer networks and application protocols |
| Python 3 | Automates builds, boots, fault experiments, analysis and evidence checks | Testing and experimental methods |
| Shell scripts, GCC and G++ | Compile the programs and start services | Toolchains, linking and startup |
| Buildroot 2025.02.20 | Builds a small Linux system containing the kernel, libraries, programs and boot files | Embedded Linux |
| Bootlin AArch64 toolchain, GCC 14.2.0 and glibc | Builds programs for 64-bit ARM from the development computer | Cross-compilation |
| BusyBox init, runsv and sv | Boot the guest and control the supervisor’s own lifetime | Boot sequence and service management |
| QEMU virt, Cortex-A53, TCG | Emulates an ARM computer using software on the host | Computer architecture and virtualization |
| SquashFS and tmpfs | Keep installed software read-only and temporary state in RAM | File systems |
| AddressSanitizer, UndefinedBehaviorSanitizer and strace | Help find memory errors, invalid C behaviour and system-call problems | Debugging and verification |

**Cross-compilation** means building a program on one kind of machine for another. The development computer can build an ARM executable. QEMU then provides a virtual ARM machine in which Linux can run that executable. Buildroot creates the system that boots inside that machine.

The companion server comes from the existing local C++ project, which extends James Smith’s [Build Your Own Redis with C/C++](https://build-your-own.org/redis/). The supervisor and watchdog evaluation are the focus of this project. Credit the companion’s origin when presenting it.

## 6. How Linux starts and tracks a worker

Suppose the configuration says to start the sensor automatically.

1. **Validate the whole configuration.** A bad final section must prevent an earlier, valid service from starting. Executable availability is checked separately during launch.
2. **Reserve a generation.** A generation is the run number for one service. Its first launch is generation 1. A replacement gets another number.
3. **Create communication channels.** An error pipe carries setup failures. A monitored worker also gets a private health socket.
4. **Call fork.** Linux creates a child process. The child waits at a small start gate while the parent finishes tracking it.
5. **Register the child.** The parent obtains a PID file descriptor, registers its channels and checks for shutdown. A file descriptor, or FD, is a small integer referring to an open kernel resource.
6. **Release the gate and execute the worker.** The child resets inherited settings, closes unrelated FDs and calls exec to load the chosen program. Arguments are passed as individual values.
7. **Wait for the required evidence.** A process-only service needs successful program launch. A monitored service must also report READY before its startup deadline.
8. **Collect exit status.** When the child exits, the parent uses waitpid to learn how it ended and release the remaining kernel record. This is called reaping.

A finished child whose status is still waiting for its parent is called a **zombie**. A single reaper owns this job. The supervisor waits for collection before allowing a replacement to overlap the same service slot.

Linux can reuse PID numbers. A **pidfd** is a handle to a specific process. Svcguard uses it to signal the worker it actually owns. A PID copied from an old log is unsafe as a control handle.

## 7. How one thread monitors many services

Imagine checking 32 doors continuously to see whether anyone has arrived. An event system lets you wait until a door needs attention. Linux provides that waiting mechanism through **epoll**.

| Interface | What wakes the supervisor or needs attention |
|---|---|
| epoll_wait | One or more registered descriptors are ready. |
| signalfd | A child changed state or the supervisor received a shutdown signal. |
| timerfd | The next startup, progress, stop or retry deadline arrived. |
| socketpair | A worker sent a private health message. |
| Unix control socket | An operator connected or sent a command. |
| Exec-error pipe | Child setup failed or the launch handshake finished. |
| waitpid with WNOHANG | Collects available child exits without waiting for a still-running child. |

One event-loop thread owns the state table. It processes signals and exits, handles bounded control work, checks worker messages and timers, launches pending jobs, and waits again. The workers are separate processes and can run concurrently. Having one owner for the table reduces conflicting updates.

The supervisor uses **CLOCK_MONOTONIC**, a clock suited to measuring elapsed time. Changing the calendar time should not make a worker appear late. Linux scheduling can still delay the supervisor. The status therefore records timer lag separately.

## 8. The six service states

| State | Meaning in everyday language |
|---|---|
| STOPPED | No worker is running and no automatic restart is pending. |
| STARTING | The supervisor is launching the program or waiting for readiness. |
| RUNNING | The worker has met the startup requirements of its monitoring mode. |
| STOPPING | The supervisor is waiting for the old worker to finish. |
| BACKOFF | The worker has exited. A short delay is running before the next attempt. |
| FAILED | Automatic retries have stopped. An operator needs to investigate. |

~~~text
Normal start       STOPPED -> STARTING -> RUNNING
Operator stop      RUNNING -> STOPPING -> STOPPED
Unexpected crash   RUNNING -> BACKOFF -> STARTING -> RUNNING
Stalled reader     RUNNING -> STOPPING -> BACKOFF -> STARTING -> RUNNING
Repeated failures  retry budget exhausted -> FAILED
~~~

**Desired state** is what the operator wants. **Observed state** is what Linux and the supervisor currently report. An operator can request DOWN while the process is still STOPPING. The command has been accepted even though the process has not yet exited.

### What prevents endless restart loops?

For retryable failures within a rolling 60-second window, the first four delays are 100, 200, 400 and 800 ms. The fifth failure in that window enters FAILED. Older failures expire. A permanent launch problem, such as a missing executable or denied permission, can enter FAILED immediately.

An operator can cancel a pending retry with STOP. After correcting a fault, an explicit START from FAILED gives the service a fresh attempt. This prevents a broken program from consuming resources through a rapid launch loop.

### What if a worker refuses to stop?

First the supervisor sends SIGTERM, which gives the worker a chance to clean up. If the configured grace period expires, it sends SIGKILL. It still waits for Linux to confirm exit. If collection takes too long, status reports an overdue reap. Starting a duplicate while the old process may still exist would be unsafe.

## 9. The watchdog and the research question

**Can a watchdog learn a useful timeout from recent work and recover faster without restarting too many healthy workers?**

### Three monitoring modes

| Mode | What the supervisor checks | Suitable example |
|---|---|---|
| process | The program launched and has not exited | A server that may legitimately receive no requests for hours |
| fixed | Each completed reading must arrive within a configured interval | A reader with predictable timing |
| adaptive | The deadline changes using recent valid progress intervals | A reader whose normal speed may vary |

A process-only server can become unresponsive while still appearing RUNNING. The experiment sends actual PING requests and expects PONG to check this separately. The deployed process-only policy does not automatically restart the server because a test PING failed.

### How progress is reported

A monitored worker receives a private channel on FD 3. It sends READY after initial setup. After completing work, it sends PROGRESS with a sequence number and sample time. A sequence number is a counter such as 1, 2, 3. Repeating an old number cannot legitimately buy another full timeout.

In the experiment, the reader first sends its PID, reading number and value to an independent observer. It then sends its progress message. This makes it possible to compare what the supervisor believes with what the application actually delivered.

### Fixed watchdog

With a timeout of 1,000 ms, a successful reading at 10.000 seconds sets the deadline to 11.000 seconds. A new valid reading at 10.250 seconds moves the deadline to 11.250 seconds. If progress stops, the deadline eventually expires.

### Adaptive watchdog

The algorithm uses a small rolling history. It requires no machine-learning model.

1. Start with the configured timeout T.
2. Collect 32 valid time gaps between consecutive progress readings. Skip gaps where sequence numbers are missing.
3. Sort a copy of the 32 intervals. Take the 31st smallest value, the nearest-rank 95th percentile.
4. Multiply that value by 1.5 and round upward to whole milliseconds.
5. Keep the result between half of T, rounded up, and twice T.
6. Update the history as new readings arrive. Start over for each replacement worker.

For T equal to 1,000 ms, the allowed range is 500–2,000 ms.

| Recent p95 gap | After multiplying by 1.5 | Final deadline interval |
|---:|---:|---:|
| 250 ms | 375 ms | 500 ms because of the lower bound |
| 400 ms | 600 ms | 600 ms |
| 1,500 ms | 2,250 ms | 2,000 ms because of the upper bound |

A short learned deadline detects a genuine stall quickly. It may also interrupt a healthy reader experiencing a rare slow operation. That trade-off is the central experimental result.

## 10. Configuration, commands and safety

The configuration file is called a **manifest**. Each section describes one service. This example represents the deployed fixed-policy image.

~~~ini
[service sensor]
exec=/usr/libexec/svcguard/sensor-worker
arg=--period-ms
arg=250
autostart=true
health=fixed
startup_ms=3000
timeout_ms=1000
stop_ms=2000

[service kv]
exec=/opt/redis-project/server
autostart=true
health=process
~~~

The sensor gets three seconds to become ready. It then gets one second between valid progress samples. If asked to stop, it gets two seconds before forced termination. The 250 ms setting is the normal sampling period. These four times serve different purposes.

The source [example manifest](config/svcguard.conf) leaves the optional server disabled. The image builder enables it for the two-service demonstration. The guest paths in this example must exist inside the image.

### Reading status

A shortened example might look like this.

~~~text
service=sensor desired=UP state=RUNNING generation=2 pid=240
health=fixed evidence=progress progress_sequence=4 cause=watchdog_timeout
~~~

This says the second run has delivered progress. The cause describes the previous failure. Query status again to see whether the sequence continues increasing.

Three identifiers answer different questions.

- **Instance** identifies one lifetime of the supervisor.
- **Generation** identifies one launch of a particular service.
- **Revision** identifies a version of the operator’s requested state. A stale command can be rejected if someone else changed that state first.

Commands travel over a local Unix-domain socket. Linux supplies the peer identity. The reference image uses service UID 410, a private directory with mode 0700 and a socket with mode 0600. Tests verify that a visitor using UID 411 cannot inspect or stop the sensor.

### Important files in the guest

| File | Why it exists |
|---|---|
| /etc/svcguard/svcguard.conf | Persistent configuration packaged in the image |
| /run/svcguard/instance.lock | Prevents a second supervisor from taking ownership of the same runtime |
| /run/svcguard/active | Marks a live or incompletely shut down instance |
| /run/svcguard/control.sock | Local connection point for svcctl |

The root file system is read-only. The runtime directory lives in temporary RAM storage. A clean shutdown removes the socket and active marker. The lock file can remain. After an unexpected supervisor death, preserve the evidence and reboot the guest. Deleting the marker manually can hide an unsafe previous run.

The design supports 32 configured services and 16 simultaneous control clients. It keeps the newest 256 lifecycle events in memory. If a collector falls behind, the interface reports overwritten events. Export records to the host when lasting evidence is needed.

## 11. How the experiment was conducted

The study uses the same supervisor implementation for both watchdog policies. It changes the policy and timeout while keeping the planned fault schedules paired.

| Profile | What the experiment does | What we want to learn |
|---|---|---|
| Steady | The reader works normally | Does it restart unnecessarily? |
| Burst | A healthy reading takes longer than usual | Does the watchdog mistake slowness for failure? |
| Crash | A controlled test worker exits abruptly | How quickly does the replacement deliver a reading? |
| Blocked | A reader waits indefinitely for input | Can the watchdog catch a living but stalled worker? |
| Forced | A blocked reader also ignores SIGTERM | What extra delay comes from the stop grace period? |

A **seed** is a number that produces a repeatable test schedule. Using the same seeds for both policies makes the comparison fairer. The pilot used separate seeds. The main study used 30 seeds, five profiles, three baseline timeouts and two policies.

**30 × 5 × 3 × 2 = 900 observations.** Of these, 540 involved real injected failures and 360 involved healthy operation. The observations ran in batches. Each full batch had 30 readers and one server. The separate CPU and memory test used eight readers.

The observer allowed up to 30 seconds for recovery. It checked that a different worker produced the expected sample. The server received independent read-only requests throughout the experiment.

### How to understand the measurements

- **Detection time** runs from fault injection until the supervisor records the failure.
- **Useful recovery time** runs from injection until a replacement produces a verified reading.
- **Median** is the middle of the sorted measurements. It describes a typical result.
- **p95** describes the slower end. With 30 observations, this study takes the 29th value after sorting from fastest to slowest.
- **False restart** means a watchdog interrupted work labelled healthy. One trial may contain more than one restart.
- **RSS** is the amount of memory currently resident in RAM for the measured process.
- **Soak test** means leaving the system running for an extended period while checking for failures and resource growth.
- **Paired bootstrap** means repeatedly resampling the matched differences to estimate uncertainty. The analysis uses 2,000 resamples. Shared batches limit how independently the observations can be interpreted.

## 12. What the results mean

At the main 1,000 ms setting, the following measurements came from the AArch64 guest.

| Measurement | Fixed | Adaptive |
|---|---:|---:|
| Crash recovery p95 | 406 ms | 423 ms |
| Blocked-reader recovery p95 | 1,381 ms | 898 ms |
| TERM-ignoring recovery p95 | 3,406 ms | 2,906 ms |
| Unnecessary restarts during healthy bursts | 3 | 29 |
| Unnecessary restarts during steady work | 0 | 0 |

**The practical decision is to keep the fixed one-second policy as the default for this workload.** It met the two-second blocked-reader target and caused far fewer unnecessary restarts during healthy slowdowns. Adaptive monitoring recovered a blocked reader faster. The better choice depends on how expensive an unnecessary restart is compared with waiting longer for recovery.

A crash is visible directly to Linux, so the supervisor does not have to wait for a missed heartbeat. A worker ignoring SIGTERM adds roughly the two-second stop grace period. These differences explain why the profiles have different recovery times.

### Reliability and resource results

| Check | Recorded outcome |
|---|---|
| Injected fault trials | 540 of 540 recovered within the observation horizon |
| Server requests during baseline and injection windows | 7,657 successful PINGs, zero failures |
| Host test suites | 69 integration tests passed in each of the native and sanitizer runs |
| Lifecycle model | 342,732 four-event traces explored |
| Host sequential launch and exit test | 1,000 measured cycles returned to the quiescent descriptor baseline |
| Idle supervisor | About 0.03% of one guest CPU |
| Eight-reader successful one-hour repeat | 0.99% average of one guest CPU, 1,500 KiB peak RSS, 28 open FDs, eight children and zero recorded event loss |
| Boot and rollback | Stable boot, candidate crash refusal, fresh candidate boot and stable rollback passed |

**An important failed test is part of the evidence.** During the first hour-long attempt, a five-second sampling interval stretched to about 7.71 seconds near minute 42. The observed child count fell to zero and returned to eight. The generation check rejected that run. The same image and thresholds passed a full repeat. The original delay remains unexplained. Both outcomes matter when judging reliability.

The measured CPU percentage covers the supervisor alone. It excludes the workers and test driver. The eight-reader resource workload aligns sampling times to reduce wakeups. The fault study uses independently timed readers. Measurements on a physical ARM board could differ.

See the [full results and plot](docs/results.md), [evaluation method](docs/evaluation.md) and [first failed soak log](results/phase7-soak-20261208T023514Z-1b59yvm4/1-stable-soak.log).

## 13. What the project can and cannot promise

Svcguard demonstrates user-space Linux supervision, recovery policies, local control and reproducible testing on an emulated embedded system. It makes no hard real-time guarantee. A delayed kernel or overloaded host can delay the supervisor too.

- Workers must be trusted foreground programs. They share an account. A hostile program under that account is outside the isolation model.
- A progress message proves what the application reports. A faulty application could report progress while producing wrong answers. Independent probes help reveal this.
- The guest server uses memory-only storage. Restarting it loses its data.
- Automatic worker recovery and recovery of the supervisor itself are separate problems. The latter needs platform support.
- Rollback here means selecting a verified older image and booting it. Physical flash updates, bootloader recovery, power interruption and hardware watchdog resets need their own tests.
- The experiment covers a particular workload. Thirty trials per setting and short healthy exposure cannot establish a universal failure rate.

## 14. How to run and demonstrate the project

Run the commands from the project directory on Linux. The quick demonstration assumes the existing release bundle and QEMU tools are available.

~~~sh
cd "/home/eager/NEW PROJECTS/svcguard"
python3 packaging/buildroot/verify.py
python3 packaging/buildroot/qemu.py demo
~~~

The first command after changing directories checks files inside both images. The demo boots a disposable ARM guest, runs the checks, shuts down and prints the result directory. Open the serial log there.

| Look for | What to explain |
|---|---|
| SG_BOOT | The ARM guest started with a fresh boot identity. |
| SG_ACCESS | The second account was denied access. |
| SG_PONG | The server answered a real request. |
| SG_READY | The supervisor and service checks succeeded. |
| SG_RESTART | A requested replacement reached a new generation. |
| SG_TRIAL and SG_EVENT | The observer’s measurements and the supervisor’s lifecycle decisions can be compared. |
| SG_PASS and Svcguard shutdown clean | The checks finished and the supervisor released its runtime cleanly. |

### Native development and testing

~~~sh
./build.sh
./build/svcguardd --check-config config/svcguard.conf
./build.sh test
./build.sh sanitize
~~~

The configuration checker validates the file without launching the guest programs. For an interactive host example, follow the [README](README.md), which uses host executable paths and a private runtime directory.

### Embedded build and deeper checks

~~~sh
python3 packaging/buildroot/build-image.py --jobs 6
python3 packaging/buildroot/qemu.py gate
python3 packaging/buildroot/qemu.py pilot
python3 packaging/buildroot/qemu.py study
python3 packaging/buildroot/qemu.py idle
python3 packaging/buildroot/qemu.py soak
~~~

Building requires the companion C++ source tree and host dependencies. The soak takes a full hour. Read the [embedded runbook](docs/embedded-runbook.md) before rebuilding. The standard guest has no interactive login prompt. On an authorized guest maintenance console the service account can use the following commands.

~~~sh
setuidgid svcguard svcctl status sensor
setuidgid svcguard svcctl status kv
setuidgid svcguard svcctl restart sensor
setuidgid svcguard svcctl events 0
~~~

After a restart request, check status again. Look for a higher generation and increasing progress sequence. A successful command reply means the request was accepted.

## 15. Where to read the code

Start with the reader and lifecycle logic. Leave the larger event loop until you understand what it coordinates.

| Reading order | File | Question it answers |
|---|---|---|
| 1 | [Example configuration](config/svcguard.conf) | What should run? |
| 2 | [Sensor worker](src/worker/sensor.c) | What counts as a completed reading? |
| 3 | [Watchdog](src/core/watchdog.c) | How is a deadline calculated? |
| 4 | [Lifecycle](src/core/lifecycle.c) | What should happen after a stop, exit or timeout? |
| 5 | [Daemon entry](src/daemon/main.c) and [configuration parser](src/config/config.c) | How does the program start and reject bad settings? |
| 6 | [Child management](src/linux/child.c) | How are programs launched and signalled? |
| 7 | [Runtime ownership](src/linux/runtime.c) | How are duplicate instances and unsafe files handled? |
| 8 | [Reactor](src/linux/reactor.c) | How do the Linux events and lifecycle decisions connect? |
| 9 | [Operator interface](src/linux/operator.c) and [CLI](src/ctl/main.c) | How does a command reach the daemon? |
| 10 | [Health messages](src/protocol/health.c), [control messages](src/protocol/control.c) and [events](src/core/events.c) | How is information transferred and retained? |
| 11 | [Guest measurements](bench/guest.c) and [study driver](bench/study.inc) | How are failures introduced and recovery checked? |
| 12 | [Analysis](bench/analyze.py) and [report generator](bench/report.py) | How do raw logs become results? |

The [architecture](docs/architecture.md) explains the design in more detail. The [failure matrix](docs/failure-matrix.md) describes the edge cases. The [interface reference](docs/interfaces-and-files.md) lists configuration and protocol rules.

## 16. How to explain it in a viva or interview

### A short introduction

> I built a Linux service supervisor in C for an embedded gateway. It manages worker processes and can detect a reader that is still alive but has stopped completing useful work. I compared a fixed watchdog with an adaptive one on an emulated ARM Linux system. I measured recovery using an independent reading from the replacement and checked that a second server kept answering requests. The adaptive policy recovered stalled readers faster, but it also restarted healthy slow readers more often.

### Questions worth practising

**Why build this when Linux already has service managers?**

Existing managers already support restart policies and watchdogs. This project exposes the underlying Linux mechanisms and lets us compare two deadline algorithms while keeping the rest of the supervisor the same. Its contribution is the implementation, controlled experiment and evidence.

**Why use C?**

C gives direct access to Linux process, file descriptor, signal and socket interfaces. It also makes ownership and cleanup explicit, which is central to this project.

**What is the difference between fork and exec?**

Fork creates a child process. Exec replaces the program running inside that process. The supervisor stays alive while the child becomes the worker.

**Why does the sensor need READY and PROGRESS?**

READY says initial setup succeeded. PROGRESS says another piece of work finished. A worker can finish setup and then immediately get stuck.

**How do you know a restart worked?**

Check the new generation, verify useful output from its PID, and confirm the independent server still answers. The experiment records all three forms of evidence.

**What was the most important trade-off?**

At the one-second baseline, adaptive monitoring reduced blocked-reader p95 recovery by about 483 ms. It also caused 29 unnecessary burst restarts compared with three for fixed monitoring. Recovery speed alone would have led to a misleading conclusion.

**What would you improve next?**

Investigate the unexplained long scheduling gap with host and guest tracing, repeat longer healthy workloads, and test on a physical ARM board. Separate service accounts and Linux control groups would be useful if the workers required stronger isolation.

### Final takeaway

The core skill demonstrated here is deciding what a Linux system should do when a program fails, proving that the old process is gone, and checking that useful work has actually returned.
