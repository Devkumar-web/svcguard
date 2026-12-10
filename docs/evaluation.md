# M.Tech evaluation protocol

**Research question.** On a resource-limited Linux gateway, when does adapting a progress deadline reduce unnecessary restarts, and what recovery delay does it introduce? A valid outcome is that a fixed timeout wins for a stable workload.

## Implemented algorithms

Both policies receive the same completed-work messages, use the same reactor and share startup, stop, retry and readiness rules. Readiness has its own startup deadline. After READY, monitor a deadline measured from READY or the latest valid progress sample. Run each trial with fresh detector history. Set `T` to the configured timeout in milliseconds.

| Policy | Rule |
|---|---|
| Fixed baseline | Each valid progress sample sets the next deadline to its sample time plus T. Fixed service watchdogs and restart-on-failure already exist in systemd. This is a comparison of two deadline policies inside one supervisor. [systemd service watchdog](https://www.freedesktop.org/software/systemd/man/258/systemd.service.html) |
| Bounded adaptive | Begin at T. Record the last 32 intervals between consecutive valid PROGRESS samples in the current generation. Skip intervals with sequence gaps. After collecting 32 valid intervals, sort a copy of the window, take the 31st value in ascending order (nearest-rank p95), and multiply it by 1.5. Round the scaled nanoseconds up to whole milliseconds and clamp the deadline interval to [ceil(T/2), 2T]. Use integer time arithmetic with checked bounds. Reset history on a new run. |

For example, with T = 1000 ms and a recent p95 of 400 ms, adaptive waits 600 ms. At a p95 of 1100 ms it waits 1650 ms. A stall can change detection time, while a worker that ignores TERM can independently extend recovery through its shutdown grace period.

## Trial design

1. Pin the build, image, 2-vCPU/256 MiB guest, periodic sensor interval (250 ms in the reference profile), worker count and background load. Record host architecture, host load, QEMU acceleration or emulation mode and tool versions. Use one monotonic clock domain inside the guest for fault and recovery timestamps.
2. Use a test-only workload driver with a saved seed. Include steady work, bursty but healthy slowdowns, a crashed process, a blocked work loop, a TERM-ignoring hang and a sibling under load. Label slow-but-healthy intervals explicitly. Keep the worker's fault schedule outside its address space so a restart cannot erase or reschedule the planned trial.
3. Calibrate T on separate pilot seeds. Freeze a primary T and a small sweep, for example 500, 1000 and 2000 ms. Use identical held-out schedules and independent clean initial states across policies. Alternate execution order, warm up for at least 32 valid intervals and evaluate cold starts separately.
4. For each fault-bearing profile and policy setting, plan at least 30 paired trials with different seeds. For healthy-only runs report total worker-hours observed. Use a declared observation horizon, initially 30 s after each injection. Record a trial that fails to recover within this horizon as unrecovered.
5. Probe the sensor's completed sample and the sibling server independently of heartbeats and STATUS. The sensor fixture sends completed sample IDs to a test observer before emitting its health packet. Verify a sample from the replacement generation. For a Redis-style workload use its actual client protocol and a read-only operation or a round-trip on a disposable key; restart may clear its in-memory data.

## Measurements

| Measurement | Definition and reporting |
|---|---|
| Detection latency | Detection time minus fault onset. Record injected fault, observed failure type and event-loop lag. |
| Useful recovery time | First verified useful response from replacement minus fault onset. Report median, p95, sample count, recovery fraction and number of timed-out trials. Label quantiles calculated on recovered trials. |
| False restarts | Watchdog-triggered restarts during labeled healthy operation divided by healthy worker-hours. Show numerator and exposure, including when the numerator is zero. |
| Sibling impact | Count failed operations and report latency distribution for the independent server during sensor failure and recovery. Include its healthy baseline. |
| Footprint and overhead | Record supervisor-only RSS, open FDs and user+system CPU seconds. Normalize CPU by elapsed time for percentage of one guest CPU. Use a release build, exclude harness/workers, and collect at idle and reference load. |
| Statistical uncertainty | Keep paired per-seed differences, report sample sizes and approximate intervals using a paired bootstrap over trials. State the sensitivity of a tail percentile to small sample sizes. Compare recovery at similar observed false-restart rates when possible. |

## Files produced by the experiment

```text
results/<run-id>/
  environment.json     image/build IDs, host, guest, tools, policy, seed and profile
  manifest.conf        exact configuration used for this run
  ground-truth.jsonl   fault injections, healthy slowdowns and independent responses
  events.jsonl         lifecycle events, reasons, sequence gaps and collector errors
  resources.csv        monotonic sample time, RSS, CPU time, FDs and child count
  trials.csv           times, recovery outcome, false restarts and sibling impact
  summary.json         parameters, counts, percentiles and uncertainty
```

Reserve unique run IDs and write each run in a fresh directory. Mark incomplete exports. Exclude corrupt measurement runs only under a predeclared instrumentation rule and publish the exclusion count. A failed recovery is an experimental result. Keep raw evidence alongside the generation script. Report emulation results as guest measurements and document where scheduler contention, QEMU timing and the sample cadence affect interpretation.

## Executed protocol and reproduction

Run the [image checks](embedded-runbook.md) first. From the project directory run the following commands. The host runner creates a unique result directory for each boot and prints its path.

```sh
python3 packaging/buildroot/qemu.py pilot
python3 packaging/buildroot/qemu.py study
python3 packaging/buildroot/qemu.py idle
python3 packaging/buildroot/qemu.py soak
python3 tests/integration/test_image.py
```

Use `python3 bench/analyze.py RUN_DIRECTORY` to replay a measurement. Use `python3 bench/report.py SOAK_DIRECTORY` to regenerate the report and plot from matching complete runs. A failed guest or truncated export retains INCOMPLETE. The boot manifest is manifest.conf. The actual measurement configurations are workload.conf or numbered files under manifests. Each serial transcript is retained.

Pilot seeds 101 and 102 exercise the preselected 1,000 ms baseline separately. The study uses seeds 1–30, five profiles, three deadlines and two policies. Each fresh supervisor runs six seeds across five profiles plus one real server. Policy order alternates by batch and threshold. The observer waits for 35 readings and checks the adaptive window. The harness varies the injection offset and the duration of a healthy input delay by seed. It sends a crash signal through a pidfd, blocks reads on a FIFO, or combines a blocked read with ignored TERM. Atomic replacement restores input for the next worker. A distinct PID and independently received sample with the expected value establish useful recovery. A batch runs through at least five seconds after injection and extends to 30 seconds for missing fault recoveries. Sibling PINGs run about every 50 ms. The injection window begins at scheduling and includes the short interval after recovery. Resource sampling uses procfs every five seconds, before opening a control connection. Progress and unchanged generations are checked every minute.

The first hour-long attempt failed near minute 42. Two successive resource samples were 7.71 seconds apart instead of five. The child count fell to zero and then returned to eight, with 40 additional lifecycle events. The generation check correctly rejected this run. The evidence does not identify the source of the scheduling gap. The retry keeps the original image, duration and thresholds. Its result must be interpreted alongside the failed attempt.
