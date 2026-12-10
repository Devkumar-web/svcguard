#!/usr/bin/env python3
"""Run a disposable native Linux sensor and verify recovery after a crash."""
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def run():
    subprocess.run(["./build.sh"], cwd=ROOT, check=True)
    with tempfile.TemporaryDirectory(prefix="svcguard-", dir="/tmp") as tmp:
        work = Path(tmp)
        sensor = work / "sensor-worker"
        shutil.copy2(ROOT / "build/sensor-worker", sensor)
        sensor.chmod(0o700)
        source = work / "reading"
        source.write_text("42\n")
        endpoint = work / "samples"
        manifest = work / "sensor.conf"
        manifest.write_text(f"[service sensor]\nexec={sensor}\narg=--input\narg={source}\n"
                            f"arg=--observe\narg={endpoint}\nautostart=true\nhealth=fixed\n")
        manifest.chmod(0o600)
        ctl = [str(ROOT / "build/svcctl"), "status", "sensor", "--runtime-dir", tmp]
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as observer:
            observer.bind(str(endpoint))
            observer.settimeout(8)
            daemon = subprocess.Popen([ROOT / "build/svcguardd", "--run", manifest,
                                       "--runtime-dir", tmp])
            try:
                def sample():
                    pid, seq, value = map(int, observer.recv(128).split())
                    if value != 42:
                        raise RuntimeError("Unexpected sensor value")
                    return pid, seq

                old, _ = sample()
                handle = os.pidfd_open(old)
                try:
                    status = subprocess.check_output(ctl, text=True).strip()
                    fields = dict(w.split("=", 1) for w in status.split() if "=" in w)
                    if fields["pid"] != str(old) or fields["generation"] != "1":
                        raise RuntimeError("Initial worker changed")
                    print(status, flush=True)
                    print(f"Read 42 from worker {old}. Simulating a crash.", flush=True)
                    signal.pidfd_send_signal(handle, signal.SIGKILL)
                finally:
                    os.close(handle)
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    pid, seq = sample()
                    if pid != old and seq == 1:
                        break
                else:
                    raise RuntimeError("Replacement did not deliver its first sample")
                status = subprocess.check_output(ctl, text=True).strip()
                fields = dict(w.split("=", 1) for w in status.split() if "=" in w)
                if fields["pid"] != str(pid) or fields["generation"] != "2":
                    raise RuntimeError("Replacement identity mismatch")
                print(status)
                print(f"Recovered. Worker {pid} delivered reading 42 in generation 2.")
            finally:
                daemon.terminate()
                try:
                    daemon.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()
                    raise
            if daemon.returncode:
                raise RuntimeError("Supervisor shutdown failed")


if __name__ == "__main__":
    run()
