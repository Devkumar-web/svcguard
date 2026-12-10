"""Linux process tests. Every daemon and worker belongs to this test harness."""
import ctypes
from functools import partial
import fcntl
import errno
import os
from pathlib import Path
import resource
import signal
import subprocess
import sys
import tempfile
import unittest

from process_support import Daemon, eventually, fd_count, proc_children, section as service_section

DAEMON, WORKER, FAULT_DAEMON = [Path(p).resolve() for p in sys.argv[1:4]]
del sys.argv[1:4]

section = partial(service_section, exe=WORKER)


class ProcessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Adopt orphaned fixture workers in the crash test and reap them ourselves.
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.prctl(36, 1, 0, 0, 0) != 0:  # PR_SET_CHILD_SUBREAPER
            raise OSError(ctypes.get_errno(), "subreaper")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.rt = self.base / "run"
        self.rt.mkdir(mode=0o700)
        self.cfg = self.base / "svc.conf"

    def launch(self, config=None, binary=DAEMON, runtime=None, **kwargs):
        if config is not None:
            self.cfg.write_text(config)
            self.cfg.chmod(0o600)
        d = Daemon([binary, "--run", self.cfg, "--runtime-dir", runtime or self.rt], **kwargs)
        self.addCleanup(d.cleanup)
        return d

    def test_exec_contract_and_quiescence(self):
        path = self.base / "snapshot"
        extra = os.open("/dev/null", os.O_RDONLY)
        self.addCleanup(os.close, extra)

        def inherited_signals():
            signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1})
            signal.signal(signal.SIGCHLD, signal.SIG_IGN)
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
        d = self.launch(section("probe", "snapshot", path, "one arg", "a*b", "x=y") +
                        section("off", "ignore", self.base/"never", start=False),
                        env={**os.environ, "SG_PRIVATE": "must-stay-in-parent"},
                        pass_fds=(extra,), preexec_fn=inherited_signals)
        end = d.event(event="finished", service="probe")
        self.assertEqual((end["cause"], end["exit"]), ("completed", "0"))
        contents = path.read_text().splitlines()
        for line in ("extra=0", "null=3", "mask=0", "ignored=0", "cwd=/", "umask=77",
                     f"ppid={d.p.pid}", "arg=one arg", "arg=a*b", "arg=x=y"):
            self.assertIn(line, contents)
        self.assertEqual({v for v in contents if v.startswith("env=")},
                         {"env=LANG=C", "env=PATH=/usr/bin:/bin"})
        self.assertFalse((self.base/"never").exists())
        self.assertEqual(proc_children(d.p.pid), [])
        self.assertEqual(d.stop(), 0)
        self.assertFalse((self.rt/"active").exists())
        self.assertEqual((self.rt/"instance.lock").stat().st_mode & 0o777, 0o600)

    def test_closed_stdio(self):
        path = self.base / "stdio"
        def close_stdio():
            for i in range(3):
                os.close(i)
        d = self.launch(section("probe", "snapshot", path), preexec_fn=close_stdio)
        eventually(path.exists, "worker with closed parent stdio never reported")
        self.assertIn("null=3", path.read_text())
        self.assertIn("extra=0", path.read_text())
        self.assertEqual(d.stop(), 0)

    def test_preflight_is_all_or_nothing(self):
        marker = self.base / "worker"
        for suffix in ("[service bad]\nexec=relative\n",
                       section("unavailable", "exit", 0, health="invalid"),
                       section("unavailable", "exit", 0, health="adaptive") + "timeout_ms=0\n"):
            with self.subTest(suffix=suffix):
                d = self.launch(section("good", "snapshot", marker) + suffix)
                self.assertNotEqual(d.wait(), 0)
                self.assertFalse(marker.exists())
                self.assertEqual(list(self.rt.iterdir()), [])

    def test_lock_dirty_node_identity_and_directory_permissions(self):
        path = self.base/"worker"
        d = self.launch(section("worker", "hold", path))
        d.event(event="running")
        active = self.rt/"active"
        instance = active.read_text()
        self.assertRegex(instance, r"^[0-9a-f]{32}\n$")
        contender = self.launch()
        self.assertNotEqual(contender.wait(), 0)
        self.assertEqual(active.read_text(), instance)
        self.assertIsNone(d.p.poll())
        old = self.rt/"owned-marker"
        active.rename(old)
        active.write_text("foreign")
        self.assertNotEqual(d.stop(), 0)
        self.assertEqual(active.read_text(), "foreign")
        dirty = self.launch()
        self.assertNotEqual(dirty.wait(), 0)
        self.assertEqual(active.read_text(), "foreign")
        active.unlink()
        foreign = self.rt/"control.sock"
        foreign.touch()
        self.assertNotEqual(self.launch().wait(), 0)
        self.assertTrue(foreign.exists())
        foreign.unlink()
        self.rt.chmod(0o755)
        self.assertNotEqual(self.launch().wait(), 0)
        self.rt.chmod(0o700)
        alias = self.base/"alias"
        alias.symlink_to(self.rt)
        self.assertNotEqual(self.launch(runtime=alias).wait(), 0)

    def test_lock_symlink_hardlink_and_untrusted_config_parent(self):
        lock = self.rt/"instance.lock"
        target = self.base/"existing"
        target.write_text("keep")
        target.chmod(0o600)
        lock.symlink_to(target)
        config = section("service", "exit", 0)
        self.assertNotEqual(self.launch(config).wait(), 0)
        lock.unlink()
        os.link(target, lock)
        self.assertNotEqual(self.launch().wait(), 0)
        self.assertEqual(target.read_text(), "keep")
        lock.unlink()
        unsafe = self.base/"unsafe"
        unsafe.mkdir()
        unsafe.chmod(0o777)
        self.cfg = unsafe/"bad.conf"
        self.assertNotEqual(self.launch(config).wait(), 0)
        self.assertFalse(lock.exists())

    def test_setup_error_is_distinct_from_program_exit_127(self):
        bad = self.base/"no-interpreter"
        bad.write_text("#!/missing-svcguard-interpreter\n")
        bad.chmod(0o700)
        denied = self.base/"no-exec"
        denied.touch()
        denied.chmod(0o600)
        corrupt = self.base/"bad-format"
        corrupt.write_text("no executable format\n")
        corrupt.chmod(0o700)
        d = self.launch(section("missing", exe=self.base/"absent") + section("interp", exe=bad) +
                        section("denied", exe=denied) + section("format", exe=corrupt) +
                        section("ordinary", "exit", 127) + section("sibling", "hold", self.base/"up"))
        for name, stage, number in (("missing","path",errno.ENOENT),("interp","exec",errno.ENOENT),
                                    ("denied","exec",errno.EACCES),("format","exec",errno.ENOEXEC)):
            d.event(event="finished", service=name, state="FAILED", cause="setup_permanent",
                    stage=stage, errno=number, generation=1)
        d.event(event="finished", service="ordinary", state="FAILED", cause="bad_exit",
                stage="none", exit=127, generation=5)
        self.assertEqual(len(d.events(event="finished", service="ordinary")), 5)
        self.assertEqual(len(proc_children(d.p.pid)), 1)
        self.assertEqual(d.stop(), 0)

    def test_signal_exit_retries_and_stop_cancels_backoff(self):
        d = self.launch(section("crash", "signal"))
        d.event(event="finished", state="BACKOFF", generation=4, signal=signal.SIGUSR1.value)
        self.assertEqual(d.stop(), 0)
        self.assertFalse(d.events(event="attached", generation=5))

    def test_startup_timeout_recovers_once(self):
        starts = self.base/"starts"
        cfg = section("slow", "append", starts) + "startup_ms=250\n"
        d = self.launch(cfg, binary=FAULT_DAEMON, env={**os.environ, "SG_TEST_FAULT":"startup-timeout"})
        d.event(event="finished", generation=1, cause="startup_timeout", state="BACKOFF", signal=9)
        d.event(event="finished", generation=2, cause="completed")
        self.assertEqual(starts.read_text(), "started\n")
        self.assertEqual(proc_children(d.p.pid), [])
        self.assertEqual(d.stop(), 0)

    def test_pending_stop_and_forced_kill(self):
        d = self.launch(section("worker", "ignore", self.base/"never"),
                        binary=FAULT_DAEMON, env={**os.environ, "SG_TEST_FAULT":"stop-at-fork"})
        self.assertEqual(d.wait(), 0, d.log())
        self.assertEqual(len(d.events(event="term")), 1, d.log())
        self.assertEqual(len(d.events(event="kill")), 1, d.log())
        self.assertEqual(len(d.events(event="finished", generation=1, cause="shutdown", signal=9)), 1)
        self.assertFalse((self.base/"never").exists())
        self.assertFalse((self.rt/"active").exists())

    def test_terminal_interrupt_reaches_worker_as_graceful_stop(self):
        ready = self.base/"ready"
        d = self.launch(section("interactive", "hold", ready), start_new_session=True)
        eventually(ready.exists, d.log)
        worker = int(ready.read_text().splitlines()[0].split("=")[1])
        self.assertEqual(os.getpgid(worker), worker)
        os.killpg(d.p.pid, signal.SIGINT)
        self.assertEqual(d.wait(), 0)
        d.event(event="finished", exit=0, signal=0, cause="shutdown")

    def test_parallel_shutdown_and_reaping(self):
        workers = 8
        cfg = "".join(section(f"s{i}", "ignore" if i % 2 else "hold", self.base/f"p{i}",
                              stop_ms=200) for i in range(workers))
        d = self.launch(cfg)
        for i in range(workers):
            d.event(service=f"s{i}", event="running")
        eventually(lambda: all((self.base/f"p{i}").exists() for i in range(workers)), "ready")
        pids = proc_children(d.p.pid)
        self.assertEqual(len(pids), workers)
        os.kill(int(pids[1]), signal.SIGSTOP)
        d.p.send_signal(signal.SIGINT)
        self.assertEqual(d.wait(), 0)
        self.assertEqual(len(d.events(event="term")), workers)
        self.assertGreaterEqual(len(d.events(event="kill")), workers // 2)
        self.assertEqual(len(d.events(event="finished", state="STOPPED")), workers)
        events = [line for line in d.lines if " event=" in line]
        self.assertLess(max(i for i,l in enumerate(events) if " event=term " in l),
                        min(i for i,l in enumerate(events) if " event=kill " in l))
        for pid in pids:
            self.assertFalse(Path(f"/proc/{pid}").exists())

    def test_coalesced_exits_at_capacity(self):
        gate = self.base/"gate"
        count = 32
        cfg = "".join(section(f"s{i}", "gate", self.base/f"p{i}", gate) for i in range(count))
        d = self.launch(cfg)
        eventually(lambda: all((self.base/f"p{i}").exists() for i in range(count)), d.log)
        before = fd_count(d.p.pid)
        os.kill(d.p.pid, signal.SIGSTOP)
        try:
            eventually(lambda: "T" in Path(f"/proc/{d.p.pid}/status").read_text().split("State:")[1].splitlines()[0], "stop daemon")
            gate.touch()
            pids = proc_children(d.p.pid)
            self.assertEqual(len(pids), count)
            eventually(lambda: all(Path(f"/proc/{pid}/stat").read_text().split(") ")[1][0] == "Z"
                                   for pid in pids), "all fixtures exited under stopped daemon")
        finally:
            os.kill(d.p.pid, signal.SIGCONT)
        eventually(lambda: len(d.events(event="finished")) == count, d.log)
        self.assertEqual(proc_children(d.p.pid), [])
        self.assertGreaterEqual(before - fd_count(d.p.pid), count)
        self.assertEqual(d.stop(), 0)

    def test_rollback_then_success_with_baseline_fds(self):
        baseline = None
        for fault in ("none", "pipe", "gate", "fork", "pidfd", "register"):
            with self.subTest(fault=fault):
                starts = self.base / f"started-{fault}"
                d = self.launch(section("worker", "append", starts), binary=FAULT_DAEMON,
                                env={**os.environ, "SG_TEST_FAULT":fault})
                generation = 1 if fault == "none" else 2
                d.event(event="finished", cause="completed", generation=generation)
                if fault != "none":
                    fail = d.event(event="finished", state="BACKOFF", generation=1,
                                   stage=fault, cause="setup_transient")
                    if fault in ("pidfd", "register"):
                        self.assertGreater(int(fail["pid"]), 0)
                self.assertEqual(proc_children(d.p.pid), [])
                self.assertEqual(starts.read_text(), "started\n")
                fds = fd_count(d.p.pid)
                if baseline is None:
                    baseline = fds
                self.assertEqual(fds, baseline)
                self.assertEqual(d.stop(), 0)

    def test_supervisor_death_blocks_same_boot_relaunch(self):
        path = self.base/"live"
        d = self.launch(section("worker", "hold", path))
        eventually(path.exists, d.log)
        pid = int(path.read_text().splitlines()[0].split("=")[1])
        d.p.kill()
        self.assertEqual(d.wait(), -signal.SIGKILL)
        def collect():
            child, status = os.waitpid(pid, os.WNOHANG)
            return child and (child, status)
        child, status = eventually(collect, "orphan did not exit on supervisor death")
        self.assertEqual(child, pid)
        self.assertEqual(os.waitstatus_to_exitcode(status), -signal.SIGKILL)
        self.assertTrue((self.rt/"active").exists())
        self.assertNotEqual(self.launch().wait(), 0)

    def test_crash_before_parent_commits_fork(self):
        pid_path = self.base / "child-pid"
        started = self.base / "started"
        d = self.launch(section("child", "append", started), binary=FAULT_DAEMON,
                        env={**os.environ, "SG_TEST_FAULT":"die-at-fork",
                             "SG_TEST_PID_PATH":str(pid_path)})
        self.assertEqual(d.wait(), 86)
        pid = int(pid_path.read_text())
        eventually(lambda: os.waitpid(pid, os.WNOHANG)[0], "uncommitted child survived")
        self.assertFalse(started.exists())
        self.assertTrue((self.rt/"active").exists())
        self.assertNotEqual(self.launch().wait(), 0)

    def test_startup_and_global_reactor_rollback(self):
        for fault in ("setup-register", "reactor"):
            with self.subTest(fault=fault):
                d = self.launch(section("child", "hold", self.base/"active-worker"),
                                binary=FAULT_DAEMON, env={**os.environ, "SG_TEST_FAULT":fault})
                self.assertNotEqual(d.wait(), 0)
                self.assertFalse((self.rt/"active").exists(), d.log())
                for event in d.events(event="attached"):
                    self.assertFalse(Path("/proc", event["pid"]).exists())

    def test_trusted_aliases_scripts_and_permissions(self):
        aliases = self.base / "bin"
        aliases.mkdir()
        (aliases/"script").write_text("#!/bin/sh\nexit 0\n")
        (aliases/"script").chmod(0o700)
        good = self.base / "good"
        good.symlink_to("bin/../bin/script")
        first = self.base / "first"
        first.symlink_to(good)
        unsafe = self.base / "writable"
        unsafe.mkdir()
        unsafe.chmod(0o777)
        (unsafe/"link").symlink_to(good)
        bad = self.base / "indirect"
        bad.symlink_to(unsafe/"link")
        cycle = self.base / "cycle"
        cycle.symlink_to("cycle")
        privileged = self.base / "setid"
        privileged.touch()
        privileged.chmod(0o4700)
        d = self.launch(section("good", exe=first) + section("bad", exe=bad) +
                        section("loop", exe=cycle) + section("setid", exe=privileged))
        d.event(service="good", cause="completed", event="finished")
        for name, error in (("bad", errno.EPERM), ("loop", errno.ELOOP), ("setid", errno.EPERM)):
            d.event(service=name, event="finished", state="FAILED", stage="path", errno=error)
        self.assertEqual(d.stop(), 0)

    def test_manifest_is_immutable_for_session(self):
        first, second = self.base/"first", self.base/"second"
        d = self.launch(section("old", "hold", first))
        eventually(first.exists, d.log)
        next_cfg = self.base/"next.conf"
        next_cfg.write_text(section("new", "append", second))
        next_cfg.chmod(0o600)
        next_cfg.replace(self.cfg)
        self.assertEqual(d.stop(), 0)
        self.assertFalse(second.exists())
        next_run = self.launch()
        next_run.event(event="finished", service="new", cause="completed")
        self.assertEqual(second.read_text(), "started\n")
        self.assertEqual(next_run.stop(), 0)

    def test_full_diagnostic_pipe_does_not_block_shutdown(self):
        path = self.base/"ready"
        self.cfg.write_text(section("child", "ignore", path))
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        self.addCleanup(os.close, w)
        os.set_blocking(w, False)
        try:
            while True:
                os.write(w, b"x" * 4096)
        except BlockingIOError:
            pass
        # Fill any final small gap, then restore the caller's blocking description.
        try:
            while True:
                os.write(w, b"x")
        except BlockingIOError:
            pass
        os.set_blocking(w, True)
        p = subprocess.Popen([DAEMON, "--run", self.cfg, "--runtime-dir", self.rt], stderr=w)
        try:
            eventually(path.exists, "worker failed to start with saturated stderr")
            self.assertFalse(fcntl.fcntl(w, fcntl.F_GETFL) & os.O_NONBLOCK)
            p.terminate()
            self.assertEqual(p.wait(timeout=3), 0)
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
        self.assertFalse((self.rt/"active").exists())

    def test_capacity_preflight(self):
        def low_limit():
            _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
            resource.setrlimit(resource.RLIMIT_NOFILE, (32, hard))
        d = self.launch("".join(section(f"s{i}", "exit", 0) for i in range(32)),
                        preexec_fn=low_limit)
        self.assertNotEqual(d.wait(), 0)
        self.assertFalse((self.rt/"active").exists())

    def test_fast_exec_and_failure_ordering(self):
        rounds = int(os.environ.get("SVCGUARD_STRESS_ROUNDS", "1"))
        self.assertGreater(rounds, 0)
        bad = self.base/"missing-interpreter"
        bad.write_text("#!/definitely-not-a-svcguard-interpreter\n")
        bad.chmod(0o700)
        cfg = "".join(section(f"s{i}", "exit", 0, exe=bad if i % 2 else WORKER)
                      for i in range(32))
        for run in range(rounds):
            d = self.launch(cfg)
            eventually(lambda: len(d.events(event="finished")) == 32, d.log)
            self.assertEqual(len(d.events(event="finished", cause="completed", exit=0)), 16, run)
            self.assertEqual(len(d.events(event="finished", cause="setup_permanent", stage="exec",
                                          errno=errno.ENOENT)), 16, run)
            self.assertEqual(proc_children(d.p.pid), [])
            self.assertEqual(d.stop(), 0)


if __name__ == "__main__":
    unittest.main()
