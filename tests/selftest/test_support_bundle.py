#!/usr/bin/python3
"""Regression coverage for local, review-before-submission support reports."""
# SPDX-License-Identifier: GPL-2.0-only

import os
from pathlib import Path
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / "tools/rrserver-support-bundle.py"


class ServerSupportBundleTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / "rrserver.log"
        self.output_dir = self.root / "private"
        self.output_dir.mkdir(mode=0o700)
        self.target = self.output_dir / "rrserver-test.tgz"

    def run_helper(self, target=None, source=None):
        return subprocess.run(
            [
                sys.executable, str(SCRIPT), str(source or self.source),
                str(target or self.target), str(os.getpid()), "test-version",
            ],
            capture_output=True, text=True, check=False,
        )

    def test_creates_private_local_bundle_with_bounded_log(self):
        self.source.write_bytes(b"x" * (1024 * 1024) + b"last-line\n")
        result = self.run_helper()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(stat.S_IMODE(self.target.stat().st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(self.output_dir.stat().st_mode), 0o700)
        self.assertEqual(sorted(p.name for p in self.output_dir.iterdir()), [
            self.target.name
        ])
        with tarfile.open(self.target, "r:gz") as archive:
            self.assertEqual(sorted(archive.getnames()), [
                "process-status.txt", "report.txt", "server-log.txt"
            ])
            log = archive.extractfile("server-log.txt").read()
            self.assertLessEqual(len(log), 1024 * 1024)
            self.assertTrue(log.endswith(b"last-line\n"))
            report = archive.extractfile("report.txt").read()
            self.assertIn(b"LOCAL / NOT SUBMITTED", report)
            self.assertIn(b"An administrator must inspect", report)
            self.assertIn(b"test-version", report)

    def test_creates_missing_xdg_state_parents_privately(self):
        self.source.write_text("desktop session log\n")
        state = self.root / "home" / ".local" / "state"
        target = state / "rustyrig" / "bug-reports" / "desktop.tgz"
        result = self.run_helper(target=target)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(target.is_file())
        self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o600)
        for path in (self.root / "home", self.root / "home" / ".local",
                     state, state / "rustyrig", target.parent):
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o700)
        with tarfile.open(target, "r:gz") as archive:
            self.assertIn(b"desktop session log",
                          archive.extractfile("server-log.txt").read())

    def test_does_not_overwrite_existing_report(self):
        self.source.write_text("new message\n")
        self.target.write_bytes(b"original")
        result = self.run_helper()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.target.read_bytes(), b"original")
        self.assertFalse(list(self.output_dir.glob("*.part-*")))

    def test_refuses_publicly_readable_directory(self):
        self.source.write_text("secret\n")
        self.output_dir.chmod(0o755)
        self.assertNotEqual(self.run_helper().returncode, 0)
        self.assertFalse(self.target.exists())

    def test_refuses_symlink_directory(self):
        self.source.write_text("secret\n")
        alias = self.root / "alias"
        alias.symlink_to(self.output_dir, target_is_directory=True)
        self.assertNotEqual(
            self.run_helper(target=alias / "test.tgz").returncode, 0
        )
        self.assertFalse((self.output_dir / "test.tgz").exists())

    def test_missing_log_still_creates_reviewable_report(self):
        result = self.run_helper()
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.target, "r:gz") as archive:
            text = archive.extractfile("server-log.txt").read()
            self.assertIn(b"Unable to read configured server log", text)


if __name__ == "__main__":
    unittest.main()
