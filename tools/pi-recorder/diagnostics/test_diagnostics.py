import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from uuid import uuid4

import boot_evidence as evidence
import pi_uptime as report


class BootHistory(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.runtime = self.root / "run"
        self.runtime.mkdir()
        self.summary = self.runtime / "summary.json"

    def boot(self, ident, log=None):
        with patch.object(evidence.time, "CLOCK_BOOTTIME", 0, create=True):
            evidence.collect(self.root, self.runtime, ident, log, bytes.fromhex("00000020"), b"0\n")
        return json.loads(self.summary.read_text())

    def test_unit_restart_is_not_a_boot(self):
        ident = str(uuid4())
        body = b"private\nfsck exited with status code 1\n"
        first = self.boot(ident, body)
        self.assertEqual(first["restarts"], 0)
        self.assertIsNone(first["previous_stop_seen"])
        self.assertEqual(first["fsck_exit"], 1)
        self.assertEqual(first["reset_flags"], "0x00000020")
        self.assertNotIn(ident, self.summary.read_text())
        self.assertNotIn("private", self.summary.read_text())
        saved = self.root / ident / "fsck.log"
        self.assertEqual(saved.stat().st_mode & 0o777, 0o600)
        (saved.parent / "stop.json").write_text("{}")
        self.assertEqual(self.boot(ident), first)
        self.assertEqual(saved.read_bytes(), body)
        second = self.boot(str(uuid4()))
        self.assertFalse(second["previous_stop_seen"])
        self.assertEqual(second["restarts"], 1)
        self.assertIsNone(second["fsck_exit"])

    def test_retention_and_orderly_stop(self):
        with patch.object(evidence, "KEEP", 2):
            a, b, c = [str(uuid4()) for _ in range(3)]
            self.boot(a)
            (self.root / a / "stop.json").write_text("{}")
            self.assertTrue(self.boot(b)["previous_stop_seen"])
            self.assertEqual(self.boot(c)["restarts"], 2)
            self.assertFalse((self.root / a).exists())
            self.assertTrue((self.root / b).exists())

    def test_no_synthetic_boot_time(self):
        self.boot(str(uuid4()))
        with patch.object(report, "SUMMARY", self.summary), patch.object(report, "SYNC", self.root / "absent"), \
                patch.object(report.time, "CLOCK_BOOTTIME", 0, create=True):
            fields = dict(report.samples())
            self.assertNotIn("last_boot", fields)
            self.assertEqual(fields["restarts"], "0")
            self.assertFalse(json.loads(fields["details"])["clock_synchronized"])

    def test_discovery(self):
        configs = [json.loads(body) for topic, body in report.discovery()]
        self.assertEqual(len(set(c["unique_id"] for c in configs)), 3)
        for cfg in configs:
            self.assertEqual(cfg["expire_after"], 180)
            self.assertEqual(cfg["availability_topic"], report.BASE + "/status")
            self.assertTrue(cfg["state_topic"].startswith(report.BASE + "/"))


if __name__ == "__main__":
    unittest.main()
