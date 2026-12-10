# Svcguard

**Design and evaluation of a service supervisor for embedded Linux**

A gateway runs a periodic sensor reader and a key-value server. If the reader crashes or stops completing readings, the supervisor should diagnose the failure and recover the reader while the server continues answering clients. If an operator stops the reader, it should stay down for the remainder of that supervisor session.

The engineering question is how to supervise processes correctly under concurrent exits, timeouts, resource pressure and operator commands. The M.Tech question is how quickly a watchdog can recover a stalled service while keeping unnecessary restarts acceptably low.

## Try a live recovery

On Linux with GCC and Python 3.11+, run the following command. On GitHub, open **Code → Codespaces → Create codespace on main** and use the same command in the browser terminal.

```sh
python3 demo/live.py
```

The demo builds the supervisor, reads the value 42 from a sensor, terminates that worker, and checks for a new process delivering the same reading. The final status shows generation 2 and the cause of the first worker’s exit. For the ARM guest with both services, see the [recorded boot and recovery](results/phase6-demo-20261210T115530Z-fvjvspri/1-stable-demo.log).

## Start here

| To understand | Read |
|---|---|
| What must be built, who uses it and what counts as success | [Requirements and scope](docs/requirements.md) |
| The Linux, reliability and measurement vocabulary | [Glossary](docs/glossary.md) |
| How a worker starts, changes state, fails and shuts down | [Architecture and lifecycle](docs/architecture.md) |
| Every planned module, configuration field, protocol and runtime file | [Repository and interface contracts](docs/interfaces-and-files.md) |
| How individual failures will be handled and reproduced | [Failure and verification matrix](docs/failure-matrix.md) |
| Build order, release gates, tools and operator procedures | [Delivery plan](docs/delivery-plan.md) |
| How to compare policies and defend the results | [Evaluation protocol](docs/evaluation.md) |

## Embedded release

Follow the [AArch64 build, recovery and demo runbook](docs/embedded-runbook.md). The [measurement protocol](docs/evaluation.md) explains how to reproduce the [release report](docs/results.md).

```sh
python3 packaging/buildroot/verify.py
python3 packaging/buildroot/qemu.py demo
```

## What works today

The C17 daemon validates manifests and supervises up to 32 configured foreground services on Linux. It supports process-only, fixed-timeout and adaptive monitoring, retries eligible exits, waits for clean termination and escalates to KILL when necessary. SIGINT and SIGTERM shut down the supervisor. It stays available after an individual worker completes or exhausts its retry budget.

Run this example as an ordinary user, from the project directory on Linux 5.15+ with procfs mounted. The private runtime directory identifies this instance. Reuse it for subsequent launches on the same boot. The example uses a per-user login runtime directory. On an embedded image, init provisions the default deployment path `/run/svcguard` at boot.

```sh
./build.sh
runtime_dir="/run/user/$(id -u)/svcguard"
mkdir -p -m 700 "$runtime_dir"
./build/svcguardd --check-config config/process.conf
./build/svcguardd --run config/process.conf --runtime-dir "$runtime_dir"
```

The example starts `/usr/bin/sleep 300`. In a second terminal, run the operator commands from the project directory under the same account.

```sh
runtime_dir="/run/user/$(id -u)/svcguard"
./build/svcctl status sleeper --runtime-dir "$runtime_dir"
./build/svcctl restart sleeper --runtime-dir "$runtime_dir"
./build/svcctl events 0 --runtime-dir "$runtime_dir"
```

`start`, `stop` and `restart` acknowledge a change in intent. Query `status` to see when it completed. For example, after a restart the generation advances and the replacement eventually reports RUNNING. An ambiguous command outcome is reported with a fresh status query. The CLI sends each mutation once.

Press Ctrl+C in the daemon terminal to shut down and reap the worker. After a clean stop, the daemon removes `active` and leaves `instance.lock` in place. If the supervisor was killed, preserve the marker and follow the [dirty-instance recovery procedure](docs/delivery-plan.md). Workers share the service account and must remain in the foreground.

```sh
./build.sh test
./build.sh sanitize
./build.sh harden
```

The host suites use Python 3 and a C compiler. They check the manifest, 342,732 deterministic lifecycle traces, watchdog boundaries, Linux process behavior, operator commands and recovery. The sanitizer build instruments the supervisor and its fault adapter. The independent process fixture stays uninstrumented so it can report the signals and descriptors it inherited.

`./build.sh harden` adds 64 rounds of the 32-service mixed workload, checks the descriptor baseline after 1,000 worker exits and measures eight periodic sensors for 60 seconds. It writes raw samples and a summary to a fresh directory under `results/`. Use an ordinary Linux account with working procfs, pidfds and local Unix sockets. [Hardening evidence and root-cause note](docs/phase5-hardening.md)

`svcctl events` exports retained lifecycle records as JSON Lines. Save the final record's `sequence` and `instance` to resume with `svcctl events AFTER_SEQUENCE INSTANCE`. A gap record identifies overwritten history. Exit code 3 means the retained records were exported with a gap. Exit code 2 on a command means the outcome is uncertain. The [control protocol](docs/interfaces-and-files.md#control-protocol-v1) lists reply fields and limits. Best-effort stderr diagnostics remain available independently of event export.

## Run the progress watchdog

The supplied sensor reads the one-minute load average from Linux every 250 ms. It sends READY after initialization and reports progress only after a successful reading. To run the image's sensor configuration with the binary you just built, stop the previous daemon, then run these commands from the project directory.

```sh
runtime_dir="/run/user/$(id -u)/svcguard"
mkdir -p -m 700 "$runtime_dir"
awk -v sensor="$PWD/build/sensor-worker" '
    $0 == "exec=/usr/libexec/svcguard/sensor-worker" { print "exec=" sensor; next }
    { print }
' config/svcguard.conf > "$runtime_dir/sensor.conf"
chmod 600 "$runtime_dir/sensor.conf"
./build/svcguardd --run "$runtime_dir/sensor.conf" --runtime-dir "$runtime_dir"
```

In a second terminal, use `./build/svcctl status sensor --runtime-dir "/run/user/$(id -u)/svcguard"`. After the first reading, look for `evidence=progress`, an advancing `progress_sequence` and `deadline_kind=progress`. The example uses a fixed 1,000 ms timeout. To exercise the adaptive policy, set `health=adaptive` in the generated manifest and relaunch the daemon after a clean stop. Once `window=32`, `interval_ms` shows the learned timeout.

The host acceptance test blocks the sensor inside a FIFO read, verifies a different reading from its replacement, and sends requests to an independent echo worker throughout recovery. It runs once per policy. The worker interface, optional observation socket and overload limits are documented in the [health protocol](docs/interfaces-and-files.md#worker-health-protocol-v1).

## Working assumptions

One device, a Linux 5.15+ target, a foreground supervisor under the system's existing init, trusted foreground workers and one local operator account. Start on a Linux laptop and finish on an AArch64 Buildroot image under QEMU. C17 keeps the runtime small and exposes the kernel interfaces directly. Python is confined to host-side testing and measurements. No board purchase is needed for this scope.
