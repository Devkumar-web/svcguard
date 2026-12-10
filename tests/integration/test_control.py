"""Exercise the public CLI and the local V1 socket against real supervised workers."""
import array
from concurrent.futures import ThreadPoolExecutor
from functools import partial
import json
import os
from pathlib import Path
import signal
import socket
import sys
import threading
import time
import unittest

from process_support import ControlCase, eventually, fd_count, fields, section as service_section

DAEMON, CLI, WORKER, FAULT = [Path(p).resolve() for p in sys.argv[1:5]]
del sys.argv[1:5]
section = partial(service_section, exe=WORKER)


class ControlTests(ControlCase):
    daemon, cli_binary, worker, fault_daemon = DAEMON, CLI, WORKER, FAULT

    def test_cli_lifecycle_and_finished_generation(self):
        d = self.launch()
        self.assertEqual(self.sock.stat().st_mode & 0o777, 0o600)
        status = fields(self.cli("status","a").stdout)
        self.assertEqual(status["instance"], (self.rt/"active").read_text().strip())
        self.assertEqual((status["state"], status["desired"], status["pid"]), ("STOPPED","DOWN","0"))
        self.assertIn("OK ACCEPTED", self.cli("start","a").stdout)
        first = self.wait_state("RUNNING",1)
        self.assertEqual(first["evidence"], "process_only")
        self.assertEqual(first["progress_age_ns"], "none")
        self.assertIn("OK UNCHANGED", self.cli("start","a").stdout)
        self.cli("restart","a")
        second = self.wait_state("RUNNING",2)
        self.assertNotEqual(second["pid"], first["pid"])
        self.assertEqual(second["cause"], "operator_restart")
        self.cli("stop","a")
        self.wait_state("STOPPED",2)
        self.assertIn("OK UNCHANGED", self.cli("stop","a").stdout)
        self.assertIn("INVALID_STATE", self.cli("restart","a", rc=1).stderr)
        events = [json.loads(line) for line in self.cli("events").stdout.splitlines()]
        terminal = [e for e in events if e["event"] == "finished"]
        self.assertEqual([(e["generation"],e["pid"]) for e in terminal],
                         [(1,int(first["pid"])),(2,int(second["pid"]))])
        self.assertEqual([e["sequence"] for e in events], list(range(1,len(events)+1)))
        self.assertEqual(d.stop(), 0)
        self.assertFalse(self.sock.exists())
        self.assertFalse((self.rt/"active").exists())

    def test_concurrent_commands_and_stale_replay(self):
        self.launch(section("a","hold",self.base/"up"))
        s = self.wait_state("RUNNING")
        barrier = threading.Barrier(2)
        def issue(op):
            with self.connect() as c:
                barrier.wait(timeout=3)
                c.sendall(f"V1 {op} a {s['instance']} {s['revision']}".encode())
                return op, c.recv(1024).decode()
        with ThreadPoolExecutor(max_workers=2) as pool:
            replies = dict(pool.map(issue, ["STOP","RESTART"]))
        self.assertEqual(sum(r.startswith("OK ACCEPTED") for r in replies.values()), 1, replies)
        self.assertEqual(sum(r.startswith("ERR CONFLICT") for r in replies.values()), 1, replies)
        self.assertTrue(self.mutation("RESTART",s).startswith("ERR CONFLICT"))
        if replies["STOP"].startswith("OK"):
            self.wait_state("STOPPED",1)
        else:
            self.wait_state("RUNNING",2)

    def test_lost_reply_reads_status_and_never_restarts_twice(self):
        self.launch(section("a","hold",self.base/"ready"), fault="lose-ack")
        self.wait_state("RUNNING",1)
        result = self.cli("restart","a",rc=2)
        self.assertIn("outcome uncertain",result.stderr)
        self.assertIn("OK STATUS",result.stderr)
        self.wait_state("RUNNING",2)
        records = [json.loads(line) for line in self.cli("events").stdout.splitlines()]
        self.assertEqual(sum(r["event"]=="restart" for r in records),1)
        self.assertEqual(sum(r["event"]=="attached" for r in records),2)

    def test_reply_retry_and_credential_rejection(self):
        d = self.launch(fault="reply-later")
        self.assertEqual(self.status()["state"], "STOPPED")
        self.assertEqual(d.stop(),0)
        d = self.launch(fault="other-uid")
        # Peer authentication takes place on accept, before reading any request.
        with self.connect() as rejected:
            self.assertEqual(rejected.recv(1024), b"ERR DENIED")
        self.assertEqual(self.status()["revision"], "0")

    def test_instance_restart_invalidates_commands_and_exports(self):
        d = self.launch()
        old = self.status()
        self.assertEqual(d.stop(),0)
        self.launch()
        current = self.status()
        self.assertNotEqual(old["instance"], current["instance"])
        self.assertEqual(old["revision"],current["revision"])
        self.assertTrue(self.mutation("START",old).startswith("ERR CONFLICT"))
        self.assertIn("CONFLICT",self.cli("events",0,old["instance"],rc=1).stderr)
        self.assertEqual(self.status()["generation"],"0")

    def test_malformed_frames_and_descriptor_lifetime(self):
        d = self.launch()
        s = self.status()
        eventually(lambda: fd_count(d.p.pid) > 0, "no daemon FD table")
        baseline = fd_count(d.p.pid)
        malformed = [b"V1 STATUS a\n",b"V1 STATUS a\0x",b" V1 STATUS a",b"V1  STATUS a",
                     b"V1 STATUS a ",b"V2 STATUS a",b"V1 STATUS a extra",b"V1 UNKNOWN a",
                     b"V1 STATUS A",b"V1 STATUS \xff",b"x"*1025,b"x"*1024,
                     b"V1 EVENT - 18446744073709551616",b"V1 EVENT - -1",
                     f"V1 START a {s['instance']} +0".encode(),b"V1 STOP a - 0"]
        for wire in malformed:
            with self.subTest(wire=wire[:40]):
                self.assertEqual(self.packet(wire), "ERR BAD_REQUEST")
        with open(os.devnull,"rb") as source:
            for _ in range(20):
                rights = [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i",[source.fileno()]))]
                self.assertEqual(self.packet("V1 STATUS a",rights), "ERR BAD_REQUEST")
        self.assertEqual(self.packet("V1 STATUS unknown"),"ERR NOT_FOUND")
        self.assertEqual(self.status()["revision"], "0")
        eventually(lambda: fd_count(d.p.pid)==baseline, "control descriptor leak")

    def test_cap_slow_clients_and_worker_recovery(self):
        count = 32
        d = self.launch("".join(section(f"s{i}","hold",self.base/f"p{i}") for i in range(count)))
        eventually(lambda: all((self.base/f"p{i}").exists() for i in range(count)), d.log)
        s = self.status("s0")
        baseline = fd_count(d.p.pid)
        clients = [self.connect() for _ in range(16)]
        try:
            eventually(lambda: fd_count(d.p.pid) >= baseline+16, "client slots not occupied")
            os.kill(int(s["pid"]),signal.SIGKILL)
            d.event(service="s0",generation=2,event="running")
            for client in clients:
                self.assertEqual(client.recv(1),b"")
        finally:
            for client in clients: client.close()
        recovered = self.status("s0")
        self.assertEqual((recovered["generation"], recovered["retry_count"]),("2","1"))
        self.assertEqual((recovered["cause"], recovered["signal"]),("signal_exit","9"))
        eventually(lambda: fd_count(d.p.pid)==baseline, "expired client FDs did not return")

    def test_descriptor_pressure_recovers(self):
        self.launch(fault="accept-limit")
        with self.connect() as c:
            try:
                c.sendall(b"V1 STATUS a")
                answer = c.recv(1024)
            except (BrokenPipeError, ConnectionResetError):
                answer = b""
            self.assertEqual(answer,b"")
        self.assertEqual(self.status()["state"],"STOPPED")

    def test_bounded_history_gap_end_and_exact_resume(self):
        self.launch(section("a","exit",0,start=False))
        for generation in range(1,91):
            s = self.wait_state("STOPPED",generation-1)
            self.assertTrue(self.mutation("START",s).startswith("OK ACCEPTED"))
        self.wait_state("STOPPED",90)
        result = self.cli("events",0,rc=3)
        gap, *events = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(gap["type"],"gap")
        self.assertEqual(len(events),256)
        self.assertEqual(gap["overwritten"],gap["oldest"]-1)
        self.assertEqual([e["sequence"] for e in events],list(range(gap["oldest"],gap["newest"]+1)))
        self.assertTrue(all(e["instance"] == gap["instance"] for e in events))
        self.assertEqual(self.cli("events",gap["newest"],gap["instance"]).stdout,"")
        self.assertEqual(json.loads(self.cli("events",gap["newest"]-1,gap["instance"]).stdout),events[-1])
        self.assertIn("BAD_CURSOR",self.cli("events",gap["newest"]+1,rc=1).stderr)

    def test_status_reports_exec_failure_and_monitored_early_exit(self):
        self.launch(section("a",exe=self.base/"missing") +
                    section("future","exit",0,start=False,health="adaptive"))
        failed = self.wait_state("FAILED",1)
        self.assertEqual((failed["stage"],failed["cause"],failed["failure_count"]),
                         ("path","setup_permanent","1"))
        self.assertEqual(failed["errno"],"2")
        self.assertIn("ACCEPTED",self.cli("start","future").stdout)
        self.assertEqual(self.wait_state("FAILED",5,"future")["cause"], "early_exit")
        self.cli("start","a")
        self.wait_state("FAILED",2)

    def test_stop_overrides_restart_and_start_while_stopping(self):
        self.launch(section("a","ignore",self.base/"up",stop_ms=450))
        eventually((self.base/"up").exists, "worker unavailable")
        self.cli("restart","a")
        self.assertIn("BUSY",self.cli("restart","a",rc=1).stderr)
        self.cli("stop","a")
        self.wait_state("STOPPED",1)
        self.cli("start","a")
        s = self.wait_state("RUNNING",2)
        eventually(lambda: (self.base/"up").read_text().splitlines()[0] == "pid="+s["pid"],
                   "worker has not installed TERM handler")
        self.cli("stop","a")
        self.cli("start","a")
        self.wait_state("RUNNING",3)

    def test_queued_stop_wins_against_due_retry(self):
        d = self.launch(section("a","exit",17))
        d.event(service="a", event="finished", state="BACKOFF", generation=4)
        s = self.status()
        self.assertEqual(s["deadline_kind"],"retry")
        d.p.send_signal(signal.SIGSTOP)
        try:
            eventually(lambda: Path(f"/proc/{d.p.pid}/stat").read_text().split(") ")[1][0]=="T",
                       "daemon did not pause")
            with self.connect() as client:
                client.sendall(f"V1 STOP a {s['instance']} {s['revision']}".encode())
                remaining = (int(s["deadline_ns"])-time.monotonic_ns())/1e9
                if remaining > 0:
                    time.sleep(remaining + 0.01)
                d.p.send_signal(signal.SIGCONT)
                self.assertTrue(client.recv(1024).startswith(b"OK ACCEPTED"))
        finally:
            d.p.send_signal(signal.SIGCONT)
        stopped = self.wait_state("STOPPED",4)
        self.assertEqual(stopped["deadline_kind"],"none")
        time.sleep(1.62)  # Two fourth-retry windows, 800 ms each.
        self.assertEqual(self.status()["generation"], "4")
        self.assertFalse(d.events(event="attached",generation=5))

    def test_shutdown_commands_and_socket_replacement(self):
        d = self.launch(section("a","ignore",self.base/"up",stop_ms=500))
        eventually((self.base/"up").exists, d.log)
        d.p.terminate()
        self.wait_state("STOPPING",1)
        self.assertIn("SHUTTING_DOWN",self.cli("start","a",rc=1).stderr)
        self.assertIn("UNCHANGED",self.cli("stop","a").stdout)
        self.sock.rename(self.rt/"previous.sock")
        self.sock.write_text("foreign")
        self.assertNotEqual(d.wait(),0)
        self.assertEqual(self.sock.read_text(),"foreign")
        self.assertTrue((self.rt/"active").exists())


if __name__ == "__main__":
    unittest.main()
