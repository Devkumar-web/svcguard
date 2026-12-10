"""Private host fixtures for the Phase 5 recovery and overload gates."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import resource
import signal
import socket
import subprocess
import sys
import threading
import time
import unittest

from process_support import ControlCase, Daemon, eventually, fd_count, proc_children, section

DAEMON, CLI, WORKER, FAULT, SENSOR = [Path(p).resolve() for p in sys.argv[1:6]]
del sys.argv[1:6]


class RecoveryTests(ControlCase):
    daemon, cli_binary, worker, fault_daemon = DAEMON, CLI, WORKER, FAULT

    def test_atomic_manifest_publication(self):
        manifest = self.base/"manifest"
        next_file = self.base/"next"
        def publish(tag):
            cfg = "".join(section(name, "snapshot", self.base/name, tag, exe=WORKER)
                          for name in ("left", "right"))
            next_file.write_text(cfg)
            next_file.chmod(0o600)
            next_file.replace(manifest)
        publish("old")
        stop = threading.Event()
        def replace_files():
            while not stop.is_set():
                for tag in ("old", "new"):
                    publish(tag)
                    stop.wait(.002)
        with ThreadPoolExecutor(1) as pool:
            publisher = pool.submit(replace_files)
            try:
                for _ in range(12):
                    d = Daemon([DAEMON, "--run", manifest, "--runtime-dir", self.rt])
                    try:
                        tags = []
                        for name in ("left", "right"):
                            d.event(service=name, event="finished", cause="completed")
                            lines = (self.base/name).read_text().splitlines()
                            tags.append(next(v for v in lines if v.startswith("arg=")))
                        self.assertIn(tags[0], ("arg=old", "arg=new"))
                        self.assertEqual(*tags)
                        self.assertEqual(d.stop(), 0, d.log())
                    finally:
                        d.cleanup()
            finally:
                stop.set()
                publisher.result(timeout=2)

    def test_event_storage_full(self):
        d = self.launch(section("a", "--period-ms", 20, exe=SENSOR, health="fixed"))
        d.event(event="running")
        s = self.status()
        command = [CLI, "events", "--runtime-dir", self.rt]
        # stdbuf preloads a library. Exercise that buffering mode on the release
        # binary, and run the default buffering case on both build variants.
        modes = [[]] if CLI.name.endswith("-sanitize") else [[], ["stdbuf", "-o0"]]
        with open("/dev/full", "wb") as full:
            for prefix in modes:
                result = subprocess.run(prefix + command, stdout=full, stderr=subprocess.PIPE,
                                        text=True, timeout=3)
                self.assertEqual(result.returncode, 1)
                self.assertIn("event export", result.stderr)
        def progressed():
            state = self.status()
            return state if int(state["progress_sequence"]) > int(s["progress_sequence"]) else None
        after = eventually(progressed, d.log)
        self.assertEqual(after["generation"], s["generation"])
        self.assertIn('"type":"event"', self.cli("events").stdout)

    def test_delayed_reap_blocks_replacement(self):
        gate = self.base/"withhold-wait"
        gate.touch()
        d = self.launch(section("a", "ignore", self.base/"live", exe=WORKER),
                        fault="delay-wait", extra_env={"SG_TEST_WAIT_GATE": str(gate)})
        eventually((self.base/"live").exists, d.log)
        pid = self.status()["pid"]
        self.cli("restart", "a")
        d.event(event="reap_overdue", generation=1)
        s = self.status()
        self.assertEqual((s["state"], s["generation"], s["reap_overdue"]), ("STOPPING", "1", "1"))
        self.assertEqual(proc_children(d.p.pid), [pid])
        self.assertEqual(Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].split()[0], "Z")
        self.assertEqual(len(d.events(event="kill", generation=1)), 1)
        gate.unlink()
        # Model the notification that accompanies real wait status becoming available.
        d.p.send_signal(signal.SIGCHLD)
        self.wait_state("RUNNING", 2)
        self.assertEqual(len(d.events(event="finished", generation=1)), 1)
        self.assertFalse(Path(f"/proc/{pid}").exists())
        self.assertEqual(d.stop(), 0)

    def test_exit_during_cleanup_keeps_dirty_marker(self):
        d = self.launch(section("a","hold",self.base/"live",exe=WORKER), fault="die-during-cleanup")
        eventually((self.base/"live").exists, d.log)
        pid = int(self.status()["pid"])
        marker = (self.rt/"active").read_bytes()
        self.assertEqual(d.stop(), 87)
        self.assertFalse(self.sock.exists())
        with self.assertRaises(ProcessLookupError):
            os.killpg(pid, 0)
        result = subprocess.run([DAEMON, "--run", self.base/"manifest", "--runtime-dir", self.rt],
                                capture_output=True, text=True, timeout=3)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unclean runtime", result.stderr)
        self.assertEqual((self.rt/"active").read_bytes(), marker)
        self.assertFalse(self.sock.exists())

    def test_real_fd_pressure_keeps_worker_deadline_live(self):
        fifo = self.base/"sensor"
        os.mkfifo(fifo)
        d = self.launch(section("a", "--period-ms", 20, "--input", fifo, exe=SENSOR,
                                health="fixed") + "timeout_ms=250\n")
        d.event(event="running")
        pid = d.p.pid
        limit = resource.prlimit(pid, resource.RLIMIT_NOFILE)
        def cpu_seconds():
            stat = Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].split()
            return (int(stat[11]) + int(stat[12])) / os.sysconf("SC_CLK_TCK")
        before = cpu_seconds()
        resource.prlimit(pid, resource.RLIMIT_NOFILE, (3, limit[1]))
        try:
            with self.connect():
                d.event(event="finished", generation=1, cause="watchdog_timeout")
                # The reserve cannot reopen yet. A queued client must not spin the listener.
                time.sleep(.23)
                self.assertLess(cpu_seconds() - before, .15)
        finally:
            resource.prlimit(pid, resource.RLIMIT_NOFILE, limit)
        s = self.status()
        self.assertGreater(int(s["control_pressure"]), 0)
        self.assertGreater(int(s["max_timer_lag_ns"]), 0)
        self.assertEqual(d.stop(), 0)

    def test_readmission_and_client_turnover(self):
        d = self.launch(section("a","--period-ms",20,exe=SENSOR,health="fixed"), fault="listener-resume")
        d.event(event="running")
        original = self.status()
        baseline = fd_count(d.p.pid)
        clients = []
        try:
            for _ in range(16):
                clients.append(self.connect())
            eventually(lambda: "fixture pausing full listener" in d.lines, d.log)
            self.assertEqual(fd_count(d.p.pid), baseline+len(clients))
            for client in clients:
                client.sendall(b"V1 STATUS a")
                self.assertTrue(client.recv(1024).startswith(b"OK STATUS "))
        finally:
            for client in clients: client.close()
        # Bounded batches of normal operator reads, only against this instance.
        with ThreadPoolExecutor(8) as pool:
            for state in pool.map(lambda _: self.status(), range(64)):
                self.assertEqual(state["pid"], original["pid"])
        after = self.status()
        self.assertEqual(after["control_pressure"], "1")
        self.assertGreater(int(after["progress_sequence"]), int(original["progress_sequence"]))
        eventually(lambda: fd_count(d.p.pid) == baseline, d.log)

    def test_short_interrupted_exec_report(self):
        d = self.launch(section("a", exe=self.base/"missing"), fault="short-exec-read")
        event = d.event(event="finished", state="FAILED", generation=1)
        self.assertEqual((event["stage"], event["errno"], event["cause"]),
                         ("path", "2", "setup_permanent"))
        self.assertIn("fixture shortened exec-error read", d.lines)
        self.assertEqual(proc_children(d.p.pid), [])

    def test_idle_process_sibling_outlives_sensor_deadlines(self):
        script = Path(__file__).resolve().parents[1]/"fixtures"/"health_worker.py"
        cfg = section("a","--period-ms",20,exe=SENSOR,health="fixed") + "timeout_ms=200\n"
        cfg += section("peer",script,"echo",self.base/"peer",exe=Path(sys.executable).resolve())
        d = self.launch(cfg)
        peer = self.wait_state("RUNNING",1,"peer")
        address = self.base/("peer." + peer["pid"])
        eventually(address.is_socket, d.log)
        start = int(self.status()["progress_sequence"])
        time.sleep(.65)
        self.assertGreater(int(self.status()["progress_sequence"]), start)
        current = self.status("peer")
        self.assertEqual((current["pid"],current["evidence"]), (peer["pid"],"process_only"))
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client:
            client.bind(str(self.base/"probe"))
            client.settimeout(2)
            client.sendto(b"read after idle", str(address))
            self.assertEqual(client.recv(64), b"read after idle")

    def test_mixed_shutdown_under_operator_activity(self):
        # One failing generation, active sensors, a TERM-ignoring worker,
        # process-only siblings and a disabled service share shutdown.
        cfg = section("a","ignore",self.base/"ready",exe=WORKER,stop_ms=450)
        cfg += section("retry","exit",17,exe=WORKER)
        cfg += section("idle",exe=WORKER,start=False)
        cfg += "".join(section(f"sensor{i}","--period-ms",30,exe=SENSOR,health="fixed")
                       for i in range(3))
        cfg += "".join(section(f"peer{i}","hold",self.base/f"peer{i}",exe=WORKER)
                       for i in range(2))
        d = self.launch(cfg)
        eventually((self.base/"ready").exists, d.log)
        d.event(service="retry", event="finished", state="BACKOFF")
        for i in range(3):
            d.event(service=f"sensor{i}", event="running")
        pids = list(map(int, proc_children(d.p.pid)))
        idle = self.status("idle")
        d.p.terminate()
        self.wait_state("STOPPING",1)
        d.p.terminate()
        self.assertTrue(self.mutation("START", idle).startswith("ERR SHUTTING_DOWN"))
        self.assertEqual(d.wait(), 0)
        self.assertFalse(d.events(service="idle",event="attached"))
        self.assertFalse((self.rt/"active").exists())
        self.assertFalse(self.sock.exists())
        for pid in pids:
            with self.assertRaises(ProcessLookupError): os.killpg(pid, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
