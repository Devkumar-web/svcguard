"""Measure the release daemon across 1,000 sequential exits and a reference workload."""
import argparse
import csv
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import socket
import subprocess
import sys
import tempfile
import time

from process_support import Daemon, eventually, fd_count, fields, proc_children, section

ROOT = Path(__file__).resolve().parents[2]
TICKS = os.sysconf("SC_CLK_TCK")
MEASURED_CYCLES = 1000
WARMUP_CYCLES = 96  # Fill the 256-record event ring before measuring RSS and FDs.


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def write_json(path, value):
    pending = path.with_suffix(".tmp")
    pending.write_text(json.dumps(value, indent=2) + "\n")
    pending.replace(path)


def request(runtime, message):
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as client:
        client.settimeout(2)
        client.connect(str(runtime/"control.sock"))
        client.sendall(message.encode("ascii"))
        return client.recv(1025).decode("ascii")


def status(runtime, name):
    reply = request(runtime, f"V1 STATUS {name}")
    require(reply.startswith("OK STATUS "), reply)
    return fields(reply)


def sample(pid):
    entries = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    rollup = Path(f"/proc/{pid}/smaps_rollup").read_text().splitlines()
    rss = next(int(line.split()[1]) for line in rollup if line.startswith("Rss:"))
    return dict(monotonic_ns=time.monotonic_ns(), cpu_ticks=int(entries[11])+int(entries[12]),
                rss_kib=rss, fds=fd_count(pid), children=len(proc_children(pid)))


def settle(pid, baseline):
    return eventually(lambda: not proc_children(pid) and fd_count(pid) == baseline,
                      f"PID {pid} did not return to {baseline} FDs and zero children")


def quiet_fd_count(pid, sockets):
    # Each status connection closes immediately after replying. Exclude that
    # transient FD from the baseline independently of the daemon's report.
    def count():
        try:
            targets = [os.readlink(fd) for fd in Path(f"/proc/{pid}/fd").iterdir()]
        except FileNotFoundError:
            return None
        return len(targets) if sum(t.startswith("socket:") for t in targets) == sockets else None
    return eventually(count, "could not observe quiescent socket count")


def cycles(d, rt, manifest_dir, writer):
    state = status(rt, "job")
    pid = d.p.pid
    counts = []
    until_generation = WARMUP_CYCLES + MEASURED_CYCLES
    for generation in range(1, until_generation+1):
        (manifest_dir/"snapshot").unlink(missing_ok=True)
        response = request(rt, f"V1 START job {state['instance']} {state['revision']}")
        require(response.startswith("OK ACCEPTED "), response)

        def completed():
            current = status(rt, "job")
            if current["state"] == "FAILED":
                raise AssertionError(current)
            if current["state"] == "STOPPED" and int(current["generation"]) == generation:
                return current
            return None
        state = eventually(completed, d.log)
        require((state["cause"], state["exit"], state["retry_count"], state["last_generation"]) ==
                ("completed", "0", "0", str(generation)), state)
        # This file is atomically published by the actual worker program.
        snapshot = dict(line.split("=",1) for line in (manifest_dir/"snapshot").read_text().splitlines())
        require(snapshot["ppid"] == str(pid) and snapshot["extra"] == "0", snapshot)
        require(not Path("/proc", snapshot["pid"]).exists(), f"uncollected worker {snapshot['pid']}")
        if generation < WARMUP_CYCLES:
            continue
        if generation == WARMUP_CYCLES:
            baseline = quiet_fd_count(pid, 1)
        settle(pid, baseline)
        row = sample(pid)
        index = generation - WARMUP_CYCLES
        writer.writerow(dict(profile="cycles", step=index, **row))
        require(row["fds"] == baseline and row["children"] == 0, row)
        counts.append(row["rss_kib"])
    history = fields(request(rt, "V1 EVENT - 0"))
    return dict(completed_cycles=MEASURED_CYCLES, warmup_cycles=WARMUP_CYCLES,
                fd_baseline=baseline, final_fds=row["fds"], final_children=row["children"],
                warm_rss_kib=counts[0], peak_sampled_rss_kib=max(counts), final_rss_kib=counts[-1],
                overwritten_events=int(history["overwritten"]), retries=int(state["retry_count"]))


def reference(d, rt, seconds, writer):
    pid = d.p.pid
    names = [f"sensor{i}" for i in range(8)]
    def warmed():
        states = [status(rt, name) for name in names]
        return states if all(int(s["progress_sequence"]) >= 4 for s in states) else None
    initial = eventually(warmed, d.log)
    pids = {s["pid"] for s in initial}
    require(len(pids) == len(names) and pids == set(proc_children(pid)), initial)
    quiet_fd_count(pid, 1+len(names))
    first = sample(pid)
    writer.writerow(dict(profile="reference", step=0, **first))
    peak = first["rss_kib"]
    end = first["monotonic_ns"] + seconds*10**9
    step = 0
    while time.monotonic_ns() < end:
        time.sleep(min(2.0, max(0, end-time.monotonic_ns())/1e9))
        last = sample(pid)
        step += 1
        writer.writerow(dict(profile="reference", step=step, **last))
        require(last["children"] == 8 and last["fds"] == first["fds"], last)
        peak = max(peak, last["rss_kib"])
    final = [status(rt, name) for name in names]
    for old,new in zip(initial, final):
        require(new["pid"] == old["pid"] and new["generation"] == "1" and
                new["retry_count"] == "0" and int(new["progress_sequence"]) > int(old["progress_sequence"]),
                new)
        require(not proc_children(int(new["pid"])), new)
    elapsed = (last["monotonic_ns"]-first["monotonic_ns"]) / 1e9
    percent = 100*(last["cpu_ticks"]-first["cpu_ticks"]) / (TICKS*elapsed)
    history = fields(request(rt, "V1 EVENT - 0"))
    return dict(elapsed_seconds=elapsed, worker_count=8, period_ms=250, cpu_pct_one_core=percent,
                cpu_tick_delta=last["cpu_ticks"]-first["cpu_ticks"], peak_sampled_rss_kib=peak,
                initial_rss_kib=first["rss_kib"], final_rss_kib=last["rss_kib"],
                initial_fds=first["fds"], final_fds=last["fds"], retries=0,
                max_timer_lag_ns=int(final[-1]["max_timer_lag_ns"]),
                control_pressure_count=int(final[-1]["control_pressure"]),
                progress_delta=[int(b["progress_sequence"])-int(a["progress_sequence"])
                                for a,b in zip(initial, final)],
                host_within_reference_targets=peak <= 8192 and percent <= 2,
                overwritten_events=int(history["overwritten"]))


def measure(results, binaries, profile, seconds, writer):
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        rt = base/"run"
        rt.mkdir(mode=0o700)
        if profile == "cycles":
            config = section("job","snapshot",base/"snapshot",exe=binaries["worker"],start=False)
        else:
            config = "".join(section(f"sensor{i}","--period-ms",250,exe=binaries["sensor"],health="fixed")
                             + "timeout_ms=1000\n" for i in range(8))
        manifest = base/"manifest"
        manifest.write_text(config)
        manifest.chmod(0o600)
        (results/f"{profile}.conf").write_text(config)
        d = Daemon([binaries["daemon"], "--run", manifest, "--runtime-dir", rt])
        try:
            eventually((rt/"control.sock").is_socket, d.log)
            outcome = cycles(d, rt, base, writer) if profile == "cycles" else reference(d, rt, seconds, writer)
            children = [int(x) for x in proc_children(d.p.pid)]
            require(d.stop() == 0, d.log())
            require(not (rt/"active").exists() and not (rt/"control.sock").exists(), d.log())
            for child in children:
                try:
                    os.killpg(child, 0)
                except ProcessLookupError:
                    continue
                raise AssertionError(f"surviving worker process group {child}")
            return outcome
        finally:
            d.cleanup()
            (results/f"{profile}.log").write_text("\n".join(d.lines)+"\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference-seconds", type=int, default=60)
    args = parser.parse_args()
    if args.reference_seconds < 60:
        parser.error("reference measurement must span at least 60 seconds")
    binaries = {name: ROOT/"build"/filename for name,filename in
                (("daemon","svcguardd"),("worker","test_worker"),("sensor","sensor-worker"))}
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    output = ROOT/"results"
    output.mkdir(exist_ok=True)
    results = Path(tempfile.mkdtemp(prefix=f"phase5-{stamp}-", dir=output))
    print(f"Phase 5 evidence in {results}", flush=True)
    summary = {"complete": False}
    write_json(results/"summary.json", summary)
    source = hashlib.sha256()
    for p in sorted([ROOT/"build.sh", *ROOT.glob("src/*/*.[ch]"), *ROOT.glob("tests/*/*.c"),
                     *ROOT.glob("tests/*/*.py")]):
        source.update(str(p.relative_to(ROOT)).encode()+b"\0"+p.read_bytes()+b"\0")
    env = dict(utc=stamp, kernel=platform.release(), machine=platform.machine(), python=sys.version,
               compiler=subprocess.check_output([os.getenv("CC", "cc"), "--version"],text=True).splitlines()[0],
               clock_ticks_per_second=TICKS, reference_seconds=args.reference_seconds,
               source_sha256=source.hexdigest(), binary_sha256={key: hashlib.sha256(path.read_bytes()).hexdigest()
               for key,path in binaries.items()})
    write_json(results/"environment.json", env)
    with (results/"resources.csv").open("x", newline="", buffering=1) as rows:
        writer = csv.DictWriter(rows, fieldnames=["profile","step","monotonic_ns","cpu_ticks",
                                                   "rss_kib","fds","children"])
        writer.writeheader()
        try:
            for profile in ("cycles","reference"):
                summary[profile] = measure(results, binaries, profile, args.reference_seconds, writer)
                print(f"{profile}: {summary[profile]}", flush=True)
            summary["complete"] = True
        except BaseException as error:
            summary["error"] = repr(error)
            raise
        finally:
            write_json(results/"summary.json", summary)


if __name__ == "__main__":
    main()
