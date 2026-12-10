"""Exercise the public validator using manifests and file types an operator can supply."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


BINARY = Path(sys.argv.pop(1)).resolve()
ROOT = Path(__file__).resolve().parents[2]
SERVICE = b"[service sensor]\nexec=/usr/bin/worker\n"


class ManifestTests(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.path = Path(workspace.name) / "service.conf"

    def check(self, valid, path=None):
        proc = subprocess.run(
            [str(BINARY), "--check-config", str(path or self.path)],
            capture_output=True, timeout=5, check=False,
        )
        for finding in (b"Sanitizer", b"runtime error:"):
            self.assertNotIn(finding, proc.stderr)
        self.assertEqual(proc.returncode, 0 if valid else 1, proc.stderr)
        if valid:
            self.assertIn(b"valid configuration", proc.stdout)
        else:
            self.assertTrue(proc.stderr)

    def manifest(self, content, valid):
        self.path.write_bytes(content)
        self.check(valid)

    def test_repository_example(self):
        self.check(True, ROOT / "config" / "svcguard.conf")

    def test_argument_literals_and_endings(self):
        self.manifest(b" \t# comment\r\n" + SERVICE.replace(b"\n", b"\r\n") +
                      b"arg=one argument # still literal\r\narg=x=y", True)

    def test_policy_modes(self):
        for mode in (b"fixed", b"adaptive"):
            self.manifest(SERVICE + b"timeout_ms=10\nhealth=" + mode +
                          b"\nstop_ms=60000\nautostart=true", True)

    def test_duration_range(self):
        for value in (b"", b"-1", b"+10", b"9", b"60001", b"20ms", b"9" * 100):
            with self.subTest(value=value):
                self.manifest(SERVICE + b"startup_ms=" + value, False)

    def test_schema_errors(self):
        for content in (b"", b"# empty", b"exec=/bin/true", b"[service ]",
                        b"[service A]\nexec=/bin/true", b"[service x]\narg=a",
                        SERVICE + SERVICE, SERVICE + b"exec=/second",
                        SERVICE + b"timeout_ms=100", SERVICE + b"start=true",
                        SERVICE + b"health=on", SERVICE + b"autostart=1",
                        b"[service x]\nexec=relative", SERVICE + b"arg="):
            with self.subTest(content=content):
                self.manifest(content, False)

    def test_argument_limits(self):
        self.manifest(SERVICE + (b"arg=" + b"x" * 255 + b"\n") * 16, True)
        self.manifest(SERVICE + b"arg=" + b"x" * 256, False)
        self.manifest(SERVICE + b"arg=x\n" * 17, False)

    def test_service_limits(self):
        entries = [f"[service s{i}]\nexec=/bin/true\n".encode() for i in range(33)]
        self.manifest(b"".join(entries[:32]), True)
        self.manifest(b"".join(entries), False)
        self.manifest(b"[service " + b"s" * 32 + b"]\nexec=/bin/true", True)
        self.manifest(b"[service " + b"s" * 33 + b"]\nexec=/bin/true", False)

    def test_line_and_file_limits(self):
        self.manifest(SERVICE + b"#" * 1024, True)
        self.manifest(SERVICE + b"#" * 1025, False)
        exact = SERVICE.ljust(65536, b"\n")
        self.manifest(exact, True)
        self.manifest(exact + b"\n", False)

    def test_control_bytes(self):
        for octet in (b"\x00", b"\x1b", b"\x7f", b"\xff", b"\r", b"\t"):
            self.manifest(SERVICE + b"arg=x" + octet + b"x", False)

    def test_file_types_and_permissions(self):
        self.check(False)
        self.check(False, self.path.parent)
        os.mkfifo(self.path)
        self.check(False)
        self.path.unlink()
        self.path.symlink_to(ROOT / "config" / "svcguard.conf")
        self.check(False)
        self.path.unlink()
        self.path.write_bytes(SERVICE)
        self.path.chmod(0o666)
        self.check(False)

    def test_checker_never_executes_configured_program(self):
        marker = self.path.with_name("unexpected")
        self.manifest(f"[service x]\nexec=/usr/bin/touch\narg={marker}\n".encode(), True)
        self.assertFalse(marker.exists())


if __name__ == "__main__":
    unittest.main()
