"""Shared process fixtures and bounded observation helpers for Linux integration tests."""
from pathlib import Path
import os
import socket
import tempfile
import unittest
import subprocess
import threading
import time

TIMEOUT = 7


def eventually(check, message, timeout=TIMEOUT):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        value = check()
        if value:
            return value
        time.sleep(0.006)
    raise AssertionError(message() if callable(message) else message)


def section(name, *args, exe, start=True, stop_ms=80, health="process"):
    lines = [f"[service {name}]", f"exec={exe}", f"health={health}",
             f"autostart={str(start).lower()}", f"stop_ms={stop_ms}"]
    return "\n".join(lines + [f"arg={a}" for a in args]) + "\n"


def proc_children(pid):
    return Path(f"/proc/{pid}/task/{pid}/children").read_text().split()


def fd_count(pid):
    return len(list(Path(f"/proc/{pid}/fd").iterdir()))


class Daemon:
    def __init__(self, cmd, **kwargs):
        self.lines = []
        self.p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                  text=True, **kwargs)
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        with self.p.stderr as sink:
            for line in sink:
                self.lines.append(line.rstrip())

    def log(self):
        return "\n".join(self.lines[-45:])

    def events(self, **match):
        found = []
        for line in self.lines.copy():
            if line.startswith("svcguard service="):
                fields = dict(word.split("=", 1) for word in line.split()[1:])
                if all(fields.get(k) == str(v) for k, v in match.items()):
                    found.append(fields)
        return found

    def event(self, **match):
        def check():
            seen = self.events(**match)
            if not seen and self.p.poll() is not None:
                self.reader.join(1)
                seen = self.events(**match)
                if not seen:
                    raise AssertionError(f"daemon exited {self.p.returncode}: {self.log()}")
            return seen
        return eventually(check, lambda: f"missing {match}: {self.log()}")[0]

    def wait(self):
        rc = self.p.wait(timeout=TIMEOUT)
        self.reader.join(1)
        return rc

    def stop(self):
        if self.p.poll() is None:
            self.p.terminate()
        return self.wait()

    def cleanup(self):
        try:
            self.stop()
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.wait()
        for line in self.lines:
            if "Sanitizer:" in line or "runtime error:" in line:
                raise AssertionError(line)


def fields(line):
    return dict(token.split("=", 1) for token in line.split()[2:])


class ControlCase(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.base = Path(workspace.name)
        self.rt = self.base / "run"
        self.rt.mkdir(mode=0o700)
        self.sock = self.rt / "control.sock"

    def launch(self, config=None, fault=None, extra_env=None):
        cfg = self.base / "manifest"
        if config is None:
            config = section("a", "hold", self.base/"alive", exe=self.worker, start=False)
        cfg.write_text(config)
        cfg.chmod(0o600)
        env = os.environ.copy()
        env.update(extra_env or {})
        if fault:
            env["SG_TEST_FAULT"] = fault
        d = Daemon([self.fault_daemon if fault else self.daemon, "--run", cfg, "--runtime-dir", self.rt], env=env)
        self.addCleanup(d.cleanup)
        def ready():
            if d.p.poll() is not None:
                self.fail(d.log())
            return self.sock.is_socket()
        eventually(ready, d.log)
        return d

    def connect(self):
        client = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        client.settimeout(3)
        try:
            client.connect(str(self.sock))
        except BaseException:
            client.close()
            raise
        return client

    def packet(self, request, ancillary=()):
        if isinstance(request, str):
            request = request.encode()
        with self.connect() as c:
            c.sendmsg([request], ancillary)
            return c.recv(1025).decode()

    def status(self, name="a"):
        reply = self.packet(f"V1 STATUS {name}")
        self.assertTrue(reply.startswith("OK STATUS "), reply)
        return fields(reply)

    def mutation(self, command, status):
        return self.packet(f"V1 {command} {status['service']} {status['instance']} {status['revision']}")

    def cli(self, *args, rc=0):
        result = subprocess.run([self.cli_binary, *map(str,args), "--runtime-dir", self.rt],
                                capture_output=True, text=True, timeout=8)
        self.assertNotIn("Sanitizer", result.stderr)
        self.assertNotIn("runtime error:", result.stderr)
        self.assertEqual(result.returncode, rc, result.stdout + result.stderr)
        return result

    def wait_state(self, state, generation=None, name="a"):
        def reached():
            s = self.status(name)
            return s if s["state"] == state and (generation is None or
                          int(s["generation"]) == generation) else None
        return eventually(reached, f"missing {name} {state} {generation}")
