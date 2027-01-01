import json
import os
from pathlib import Path
import pty
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

from recorder import Capture, Log, append_health, health, snapshot, stamp


class TestRecorder(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.file = self.root / "capture"

    def test_seconds_and_days(self):
        midnight = 1798761600 * 10**9
        self.assertEqual(stamp(midnight - 1), ("2026-12-31", "23:59:59.999"))
        self.assertEqual(stamp(midnight), ("2027-01-01", "00:00:00.000"))
        log = Capture(self.file, 10**9)
        for i, t in enumerate([midnight - 1, midnight, midnight - 10**9]):
            log.record(b"\x00\xff", t, 10**9 + i * 10**7)
        log.close()
        lines = self.file.read_text().splitlines()
        self.assertEqual(len(lines), 6)
        self.assertIn("utc-day 2027-01-01", lines[2])
        self.assertEqual([x.split()[1:] for x in lines[1::2]],
                         [[v, "2", "00ff"] for v in ("0.000", "0.010", "0.020")])

    def test_rotation_and_byte_replay(self):
        fixture = os.getenv("CAPTURE_FIXTURE")
        if fixture:
            chunks = [bytes.fromhex(line.split()[3]) for line in Path(fixture).read_text().splitlines()
                      if line and not line.startswith("===")]
        else:
            chunks = [bytes(range(256)), b"~one\r~two", b"\xf0", b"\r"] * 100
        log = Capture(self.file, 0)
        old = self.root / "old"
        for i, b in enumerate(chunks):
            if i == len(chunks) // 2:
                self.file.rename(old)
                log.follow()  # rotation in progress, write to the original descriptor
            if i == len(chunks) // 2 + 1:
                self.file.touch()
                log.follow()
            log.record(b, 10**18 + i * 10**6, i * 10**6)
        log.close()
        self.assertIn("rotation", self.file.read_text().splitlines()[0])
        out = []
        for p in (old, self.file):
            for line in p.read_text().splitlines():
                if not line.startswith("==="):
                    _, _, n, data = line.split()
                    out.append(bytes.fromhex(data))
                    self.assertEqual(len(out[-1]), int(n))
        self.assertEqual(chunks, out)

    def test_health(self):
        free = 2 * 1024**3
        self.assertEqual(health(self.root, self.file, 10, free), "adapter_missing")
        self.file.touch()
        self.assertEqual(health(self.root, self.file, 10, free), "no_heartbeat")
        self.assertEqual(health(self.root, self.file, 10, 0), "low_storage")
        with patch("recorder.time.monotonic", return_value=10):
            snapshot(self.root, "running", 9.5, 33)
            self.assertEqual(health(self.root, self.file, 11, free), "ok")
            self.assertEqual(health(self.root, self.file, 15, free), "rx_silent")
            self.assertEqual(health(self.root, self.file, 17, free), "stalled")
            for fault in ("serial_error", "storage_error"):
                snapshot(self.root, fault, None, 0)
                self.assertEqual(health(self.root, self.file, 11, free), fault)

    def test_missing_replacement(self):
        log = Log(self.file)
        self.file.rename(self.root / "old")
        with patch("recorder.time.monotonic", return_value=10):
            self.assertFalse(log.refresh())
        with patch("recorder.time.monotonic", return_value=14):
            with self.assertRaises(FileNotFoundError):
                log.refresh()
        log.close()

    def test_health_rotation(self):
        log = Log(self.file)
        old = self.root / "old"
        append_health(log, 0, "test", "one")
        self.file.rename(old)
        self.file.touch()
        log.refresh()
        append_health(log, 10**9, "test", "two\nthree")
        log.close()
        self.assertEqual(old.read_text(), "1970-01-01T00:00:00Z test one\n")
        self.assertEqual(self.file.read_text(), "1970-01-01T00:00:01Z test two\\nthree\n")

    @unittest.skipUnless(sys.platform == "linux", "Pi serial integration test")
    def test_receive_only(self):
        import select
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        child = subprocess.Popen([sys.executable, "-B", "-c",
            "from recorder import capture,Path;import sys;capture(*map(Path,sys.argv[1:]))",
            self.file, os.ttyname(slave), self.root],
            env={k: v for k, v in os.environ.items() if k != "NOTIFY_SOCKET"})
        try:
            def wait(predicate):
                for _ in range(150):
                    if predicate():
                        return
                    self.assertIsNone(child.poll())
                    time.sleep(.02)
                self.fail("pseudo-terminal test timed out")
            beat = self.root / "heartbeat.json"
            wait(beat.exists)
            data = bytes(range(256))
            os.write(master, data)
            wait(lambda: json.loads(beat.read_text())["bytes"] == len(data))
            self.assertFalse(select.select([master], [], [], 0)[0])
            self.assertEqual(data, b"".join(bytes.fromhex(x.split()[3])
                for x in self.file.read_text().splitlines() if not x.startswith("===")))
        finally:
            child.terminate()
            child.wait(timeout=3)


if __name__ == "__main__":
    unittest.main()
