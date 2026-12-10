"""Verify application progress, launch isolation and watchdog failure decisions on Linux."""
import array
import errno
import json
import os
from pathlib import Path
import signal
import socket
import sys
import tempfile
import threading
import time
import unittest

from process_support import Daemon, eventually, fd_count, proc_children, section

DAEMON, SENSOR, FAULT = [Path(a).resolve() for a in sys.argv[1:4]]
del sys.argv[1:4]
FIXTURE = Path(__file__).resolve().parents[1] / "fixtures" / "health_worker.py"


class HealthTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.rt = self.base / "run"
        self.rt.mkdir(mode=0o700)
        self.client = self.datagram("client")

    def datagram(self, name):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(sock.close)
        sock.bind(str(self.base/name))
        sock.settimeout(2)
        return sock

    def actor(self, name="a", mode="actor", policy="fixed", timeout=1000):
        cfg = section(name, FIXTURE, mode, self.base/name, exe=Path(sys.executable).resolve(),
                      health=policy)
        return cfg if policy == "process" else cfg + f"timeout_ms={timeout}\nstartup_ms=2000\n"

    def launch(self, config, fault=None):
        manifest = self.base / "manifest"
        manifest.write_text(config)
        manifest.chmod(0o600)
        env = os.environ.copy()
        if fault:
            env["SG_TEST_FAULT"] = fault
        self.d = Daemon([FAULT if fault else DAEMON, "--run", manifest,
                         "--runtime-dir", self.rt], env=env)
        self.addCleanup(self.d.cleanup)

    def address(self, name="a", generation=1):
        event = self.d.event(service=name, event="attached", generation=generation)
        address = self.base / f"{name}.{event['pid']}"
        eventually(address.is_socket, self.d.log)
        return str(address)

    def command(self, address, message):
        self.client.sendto(message, address)
        self.assertEqual(self.client.recv(64), b"ok")

    def request(self, message):
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as sock:
            sock.settimeout(2)
            sock.connect(str(self.rt/"control.sock"))
            sock.send(message.encode())
            return sock.recv(1024).decode()

    def status(self, name="a"):
        line = self.request("V1 STATUS "+name)
        self.assertTrue(line.startswith("OK STATUS "), line)
        return dict(field.split("=",1) for field in line.split()[2:])

    def wait_status(self, **expected):
        def check():
            s = self.status()
            return s if all(s[k] == str(v) for k,v in expected.items()) else None
        return eventually(check, self.d.log)

    def ready(self, address):
        stamp = time.monotonic_ns()
        self.command(address, f"V1 READY {stamp}".encode())
        self.wait_status(state="RUNNING", evidence="ready")
        return stamp

    def resume(self):
        if self.d.p.poll() is None:
            self.d.p.send_signal(signal.SIGCONT)

    def pause(self):
        self.d.p.send_signal(signal.SIGSTOP)
        self.addCleanup(self.resume)
        def stopped():
            status = Path(f"/proc/{self.d.p.pid}/status").read_text()
            return "\nState:\tT" in status
        eventually(stopped, self.d.log)

    def test_sample_replay_and_old_endpoint(self):
        self.launch(self.actor())
        addr = self.address()
        self.client.sendto(b"inspect", addr)
        info = json.loads(self.client.recv(512))
        self.assertEqual(info, dict(env="3", type=socket.SOCK_SEQPACKET, nonblock=True,
                                    fds=["0","1","2","3","4"]))  # 4 is the fixture command socket
        ready = self.ready(addr)
        sample = time.monotonic_ns()
        self.command(addr, f"V1 PROGRESS 5 {sample}".encode())
        accepted = self.wait_status(progress_sequence=5, missed=4)
        for frame in (f"V1 READY {ready}", f"V1 PROGRESS 5 {sample}",
                      f"V1 PROGRESS 4 {sample+1}", f"V1 PROGRESS 6 {sample-1}"):
            self.command(addr, frame.encode())
        replayed = self.wait_status(ignored=4)
        self.assertEqual(accepted["deadline_ns"], replayed["deadline_ns"])
        self.assertEqual(replayed["sample_ns"], str(sample))
        self.client.sendto(b"copy", addr)
        _, ancillary, _, _ = self.client.recvmsg(16, socket.CMSG_SPACE(array.array("i").itemsize))
        fds = array.array("i")
        fds.frombytes(ancillary[0][2])
        with socket.socket(fileno=fds[0]) as old:
            self.assertIn("OK ACCEPTED", self.request(
                f"V1 RESTART a {replayed['instance']} {replayed['revision']}"))
            self.ready(self.address(generation=2))
            with self.assertRaises(OSError) as closed:
                old.send(f"V1 PROGRESS 99 {time.monotonic_ns()}".encode())
            self.assertIn(closed.exception.errno, (errno.EPIPE, errno.ECONNRESET))
        self.wait_status(generation=2, progress_sequence=0, missed=0, ignored=0)

    def test_invalid_inputs_and_channel_closure(self):
        cases = {"premature": (b"V1 PROGRESS 1 1", "invalid_sample"),
                 "future": (b"V1 READY 18446744073709551615", "invalid_sample"),
                 "prelaunch": (b"V1 READY 0", "invalid_sample"),
                 "binary": (b"V1 READY 1\0", "malformed"),
                 "long": (b"V1 READY "+b"0"*88, "malformed"),
                 "rights": (b"ancillary", "malformed"),
                 "closed": (b"close", "channel_closed")}
        self.launch("".join(self.actor(name) for name in cases))
        for name, (message, reason) in cases.items():
            with self.subTest(name=name):
                addr = self.address(name)
                if name == "premature":
                    message = f"V1 PROGRESS 1 {time.monotonic_ns()}".encode()
                # An invalid sender may be terminated before it acknowledges.
                self.client.sendto(message, addr)
                event = self.d.event(service=name, event="finished", generation=1)
                self.assertEqual((event["cause"], event["health_fault"]), ("protocol_error", reason))

    def test_startup_exit_and_setup_precedence(self):
        self.launch(self.actor("early",mode="ready_exit") +
                    self.actor("silent").replace("startup_ms=2000", "startup_ms=180") +
                    section("missing",exe=self.base/"absent",health="fixed"))
        for name, cause in (("silent","startup_timeout"), ("missing","setup_permanent"),
                            ("early","completed")):
            self.assertEqual(self.d.event(service=name,event="finished",generation=1)["cause"], cause)
        self.assertEqual(self.status("early")["desired"], "DOWN")

    def test_startup_samples_queued_across_deadline(self):
        cfg = self.actor("timely", timeout=2000) + self.actor("late", timeout=2000)
        self.launch(cfg.replace("startup_ms=2000", "startup_ms=700"))
        timely, late = self.address("timely"), self.address("late")
        self.pause()
        self.command(timely, f"V1 READY {time.monotonic_ns()}".encode())
        time.sleep(.8)
        self.command(late, f"V1 READY {time.monotonic_ns()}".encode())
        self.resume()
        self.d.event(service="timely", event="running", generation=1)
        self.assertEqual(self.d.event(service="late", event="finished", generation=1)["cause"],
                         "startup_timeout")

    def test_clean_exit_reconciles_queued_startup_evidence(self):
        self.launch(self.actor("good") + self.actor("bad"))
        good, bad = self.address("good"), self.address("bad")
        self.pause()
        self.client.sendto(b"exit_ready", good)
        self.client.sendto(b"exit_bad", bad)
        for address in (good, bad):
            pid = address.rsplit(".", 1)[1]
            eventually(lambda: "\nState:\tZ" in Path(f"/proc/{pid}/status").read_text(),
                       "worker did not exit before the supervisor resumed")
        self.resume()
        for name, cause in (("good", "completed"), ("bad", "protocol_error")):
            event = self.d.event(service=name, generation=1, event="finished")
            self.assertEqual((event["cause"], event["exit"]), (cause, "0"))

    def test_queued_packets_use_sample_time(self):
        self.launch(self.actor(timeout=600))
        addr = self.address()
        self.ready(addr)
        self.pause()
        stamp = time.monotonic_ns()
        self.command(addr, f"V1 PROGRESS 1 {stamp}".encode())
        time.sleep(0.72)
        resumed = time.monotonic_ns()
        self.resume()
        event = self.d.event(event="term", service="a", generation=1)
        self.assertEqual((event["cause"], event["sample_ns"], event["health_fault"]),
                         ("watchdog_timeout", str(stamp), "no_progress"))
        self.assertLess(int(event["time_ns"])-resumed, 500_000_000)

    def test_late_progress_cannot_cure_a_miss(self):
        self.launch(self.actor(timeout=200))
        addr = self.address()
        self.ready(addr)
        self.pause()
        time.sleep(.26)
        self.command(addr, f"V1 PROGRESS 1 {time.monotonic_ns()}".encode())
        self.resume()
        self.assertEqual(self.d.event(event="finished", service="a", generation=1)["health_fault"],
                         "late_sample")

    def test_flood_is_local(self):
        self.launch(self.actor() + self.actor("peer", mode="echo", policy="process"))
        addr, peer = self.address(), self.address("peer")
        self.ready(addr)
        self.pause()
        self.command(addr, b"flood")
        self.resume()
        self.assertEqual(self.d.event(service="a",event="finished",generation=1)["health_fault"], "overrun")
        self.client.sendto(b"still available", peer)
        self.assertEqual(self.client.recv(128), b"still available")
        self.assertEqual(self.status("peer")["generation"], "1")

    def recover_blocked_read(self, policy):
        observe = self.datagram("readings")
        source = self.base/"sensor"
        source.write_text("12.5\n")
        cfg = section("reader", "--input", source, "--period-ms", 25, "--observe",
                      self.base/"readings", exe=SENSOR, health=policy) + "timeout_ms=500\n"
        self.launch(cfg + self.actor("peer", mode="echo", policy="process"))
        peer = self.address("peer")
        def reading():
            pid, seq, value = observe.recv(128).split()
            return int(pid), int(seq), float(value)
        first, _, value = reading()
        self.assertEqual(value, 12.5)
        if policy == "adaptive":
            while reading()[1] < 35:
                pass
            status = self.status("reader")
            self.assertEqual((status["generation"], status["window"]), ("1", "32"))
        self.client.sendto(b"baseline", peer)
        self.assertEqual(self.client.recv(32), b"baseline")

        # Keep the FIFO open so the original reader blocks inside read(2).
        # Replacing its pathname restores the input only for the next open.
        fifo = self.base/"blocked"
        os.mkfifo(fifo)
        keeper = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, keeper)
        inode = os.fstat(keeper).st_ino
        os.replace(fifo, source)
        def has_fifo():
            for fd in Path(f"/proc/{first}/fd").glob("*"):
                try:
                    if fd.stat().st_ino == inode:
                        return True
                except FileNotFoundError:
                    pass
            return False
        eventually(has_fifo, "original sensor did not open the blocked input")
        restored = self.base/"restored"
        restored.write_text("37.25\n")
        os.replace(restored, source)

        stop = threading.Event()
        replies, errors = [], []
        def probe():
            try:
                while not stop.is_set():
                    request = f"probe-{len(replies)}".encode()
                    self.client.sendto(request, peer)
                    reply = self.client.recv(64)
                    if reply != request:
                        raise ValueError(reply)
                    replies.append(time.monotonic_ns())
                    stop.wait(.01)
            except Exception as error:
                errors.append(error)
        thread = threading.Thread(target=probe)
        thread.start()
        try:
            event = self.d.event(service="reader", generation=1, event="finished")
            self.assertEqual(event["cause"], "watchdog_timeout")
            until = time.monotonic() + 3
            while time.monotonic() < until:
                replacement, seq, value = reading()
                if replacement != first:
                    break
            else:
                self.fail("replacement produced no independent reading")
            self.assertEqual((seq, value), (1, 37.25))
            self.assertEqual(self.d.event(service="reader",generation=2,event="running")["pid"],
                             str(replacement))
            eventually(lambda: replies and replies[-1] > int(event["time_ns"]), "no post-exit reply")
        finally:
            stop.set()
            thread.join(3)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, [])
        self.assertLess(replies[0], int(event["time_ns"]))
        self.assertGreater(len(replies), 5)
        self.assertEqual(self.status("peer")["generation"], "1")
        self.assertEqual(self.d.stop(), 0)

    def test_monitored_stop_releases_all_fds(self):
        self.launch(self.actor(policy="adaptive").replace("autostart=true","autostart=false"))
        eventually((self.rt/"control.sock").is_socket, self.d.log)
        baseline = fd_count(self.d.p.pid)
        for generation in range(1, 5):
            state = self.status()
            self.assertIn("OK ACCEPTED", self.request(
                f"V1 START a {state['instance']} {state['revision']}"))
            self.ready(self.address(generation=generation))
            state = self.status()
            self.assertIn("OK ACCEPTED", self.request(
                f"V1 STOP a {state['instance']} {state['revision']}"))
            self.wait_status(state="STOPPED", generation=generation)
            eventually(lambda: fd_count(self.d.p.pid) == baseline, self.d.log)
            self.assertEqual(proc_children(self.d.p.pid), [])

    def verify_rollback(self, fault, stage):
        # The one injected acquisition error must release all resources and
        # allow the next generation to inherit its own usable channel.
        self.launch(self.actor(), fault=fault)
        failed = self.d.event(service="a", generation=1, event="finished")
        self.assertEqual((failed["cause"], failed["stage"]), ("setup_transient", stage))
        self.ready(self.address(generation=2))
        state = self.wait_status(state="RUNNING", generation=2)
        self.assertEqual(state["retry_count"], "1")
        self.assertEqual(self.d.stop(), 0)
        self.assertFalse((self.rt/"active").exists())

    def test_socketpair_failure_rolls_back(self):
        self.verify_rollback("health-pair", "health_pair")

    def test_registration_failure_rolls_back(self):
        self.verify_rollback("health-register", "health_register")

    def test_aligned_sensor_and_invalid_phases(self):
        observer = self.datagram("aligned")
        self.launch(section("aligned", "--period-ms", 100, "--phase", "aligned",
                            "--observe", self.base/"aligned", exe=SENSOR, health="fixed") +
                    section("duplicate", "--phase", "aligned", "--phase", "aligned",
                            exe=SENSOR, health="fixed") +
                    section("unknown", "--phase", "bad", exe=SENSOR, health="fixed"))
        for seq in range(1, 4):
            pid, sample, _ = observer.recv(128).split()
            self.assertEqual(int(sample), seq)
            self.assertEqual(int(self.status("aligned")["pid"]), int(pid))
        for name in ("duplicate", "unknown"):
            bad = self.d.event(service=name, generation=1, event="finished")
            self.assertEqual(bad["exit"], "2")

    def test_default_sensor_and_invalid_input(self):
        observer = self.datagram("sample")
        invalid = self.base/"invalid"
        invalid.write_bytes(b"3\0.14\n")
        self.launch(section("default", "--period-ms", "20", "--observe", self.base/"sample",
                            exe=SENSOR, health="fixed") +
                    section("invalid", "--input", invalid, "--period-ms", "20",
                            exe=SENSOR, health="adaptive"))
        pid, seq, load = observer.recv(128).split()
        self.assertEqual(int(seq), 1)
        self.assertGreaterEqual(float(load), 0.0)
        self.assertEqual(self.d.event(service="default", event="running")["pid"], pid.decode())
        bad = self.d.event(service="invalid", generation=1, event="finished")
        self.assertEqual((bad["cause"], bad["exit"]), ("bad_exit", "1"))
        self.assertEqual(self.status("invalid")["progress_sequence"], "0")

    def test_fixed_recovers_blocked_read(self):
        self.recover_blocked_read("fixed")

    def test_adaptive_recovers_blocked_read(self):
        self.recover_blocked_read("adaptive")


if __name__ == "__main__":
    unittest.main(verbosity=2)
