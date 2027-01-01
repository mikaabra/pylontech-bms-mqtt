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

from recorder import Capture, Log, Timeline, SECOND, append_health, health, snapshot, stamp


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

    def test_torn_rows(self):
        for i, tail in enumerate((b"\0" * 1022, b"12:34:56.789  2.201    2 a",
                                  b"\0" * 205, b"partial" + b"\0" * 70000)):
            path = self.root / str(i)
            clean = b"previous line\n" if i != 3 else b""
            path.write_bytes(clean + tail)
            log = Log(path)
            append_health(log, 0, "test", "value\0text")
            with self.assertRaises(BlockingIOError):
                Log(path)
            log.close()
            Log(path).close()
            self.assertEqual(path.read_bytes(), clean + b"1970-01-01T00:00:00Z test value\\x00text\n")
            saved, = self.root.glob(str(i) + ".torn-*")
            self.assertEqual(saved.read_bytes(), tail)
            self.assertEqual(saved.stat().st_mode & 0o777, 0o600)

    def test_quarantine_failure_keeps_original(self):
        data = b"whole\nincomplete"
        self.file.write_bytes(data)
        with patch("recorder.sync_directory", side_effect=OSError("disk")):
            with self.assertRaises(OSError):
                Log(self.file)
        self.assertEqual(self.file.read_bytes(), data)

    def timeline(self, log):
        flag = self.root / "synchronized"
        path = patch("recorder.SYNCED", flag)
        path.start()
        self.addCleanup(path.stop)
        with patch("recorder.time.monotonic_ns", return_value=0):
            t = Timeline(log)
        self.addCleanup(t.close)
        return t, flag

    def tick(self, log, mono, offset):
        with patch("recorder.time.monotonic_ns", return_value=mono * SECOND), \
                patch("recorder.time.time_ns", return_value=(mono + offset) * SECOND):
            log.tick()

    def test_clock_sync_both_logs(self):
        base = 1798761600 - 1
        for capture in (True, False):
            path = self.root / str(capture)
            timeline, flag = self.timeline(Capture(path, 0) if capture else Log(path))
            fields = ("00ff",) if capture else ("topic", "test")
            timeline.record((base - 162) * SECOND, 0, *fields)
            self.tick(timeline, 12, base - 162)
            self.assertEqual(path.read_bytes(), b"")
            self.assertTrue(timeline.name.exists())
            timeline.record((base + 2) * SECOND, 2 * SECOND, *fields)
            flag.touch()
            self.tick(timeline, 28, base)
            self.assertFalse(timeline.name.exists())
            self.tick(timeline, 29, base)
            flag.unlink()
            log = path.read_text()
            self.assertIn("backfilled", log)
            self.assertIn("delta_ns=+162000000000", log)
            self.assertEqual(log.count("clock-sync"), 1)
            if capture:
                rows = [s.split() for s in log.splitlines() if not s.startswith("===")]
                self.assertEqual(rows, [["23:59:59.000", "0.000", "2", "00ff"],
                                        ["00:00:01.000", "2.000", "2", "00ff"]])
                self.assertIn("utc-day 2027-01-01", log)
            else:
                self.assertIn("2026-12-31T23:59:59Z topic test", log)
                self.assertIn("2027-01-01T00:00:01Z topic test", log)

    def test_rotation_during_startup_and_queued_sample(self):
        timeline, flag = self.timeline(Capture(self.file, 0))
        timeline.record(0, 0, "aa")
        self.file.rename(self.root / "old")
        self.file.touch()
        flag.touch()
        self.tick(timeline, 20, 200)
        # A queued observation retains its original receipt instant.
        timeline.record(10 * SECOND, 10 * SECOND, "bb")
        text = self.file.read_text()
        self.assertIn("listener start ", text)
        self.assertEqual([x.split()[0] for x in text.splitlines() if not x.startswith("===")],
                         ["00:03:20.000", "00:03:30.000"])

    def test_no_ntp_then_late_sync(self):
        timeline, flag = self.timeline(Capture(self.file, 0))
        timeline.record(200 * SECOND, 0, "00")
        self.tick(timeline, 91, 200)
        self.assertIn("unsynced", self.file.read_text())
        timeline.record(300 * SECOND, 100 * SECOND, "ab")
        flag.touch()
        self.tick(timeline, 110, 150)
        timeline.record(261 * SECOND, 111 * SECOND, "cd")
        timeline.record(267 * SECOND, 112 * SECOND, "ef")
        lines = self.file.read_text()
        self.assertIn("clock-sync", lines)
        self.assertIn("delta_ns=-50000000000", lines)
        self.assertEqual(lines.count("clock-step"), 1)
        self.assertEqual([x.split()[3] for x in lines.splitlines() if not x.startswith("===")],
                         ["00", "ab", "cd", "ef"])

    def test_bounded_staging_and_failed_replay(self):
        t, flag = self.timeline(Log(self.file))
        t.MAX_ROWS = 2
        t.record(0, 0, "a", "1")
        t.record(1, 1, "b", "2")
        self.assertTrue(t.provisional)
        self.assertIn(" b 2", self.file.read_text())
        other, flag = self.timeline(Log(self.root / "other"))
        other.record(0, 0, "saved", "event")
        flag.touch()
        with patch("recorder.durable", side_effect=OSError("disk")):
            with self.assertRaises(OSError):
                self.tick(other, 2, 0)
        self.assertEqual(json.loads(other.name.read_text()), [0, 0, "saved", "event"])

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
            "import recorder,sys;from pathlib import Path;recorder.SYNCED=Path(sys.argv[3]);"
            "recorder.capture(*map(Path,sys.argv[1:]))",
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
