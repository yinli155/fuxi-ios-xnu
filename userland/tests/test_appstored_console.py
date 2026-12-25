"""Exercise the launch-job generator, including a job inherited from a debug image."""
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest

MKJOBS = Path(__file__).resolve().parents[1] / "mkjobs.py"
STORE = "com.apple.appstored"
DT = "OS_ACTIVITY_DT_MODE"


class ConsoleMirrorTest(unittest.TestCase):
    def build(self, label, oslog="", extra_env=None):
        job = {
            "Label": label,
            "ProgramArguments": ["/usr/libexec/" + label],
            "MachServices": {label: True},
            "EnvironmentVariables": {DT: "YES", **(extra_env or {})},
            "StandardErrorPath": "/dev/console",
        }
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "System/Library/LaunchDaemons"
            src.mkdir(parents=True)
            name = label + ".plist"
            (src / name).write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
            subprocess.run(
                [sys.executable, "-I", str(MKJOBS), str(root), str(root / "out"), label],
                env={**os.environ, "OSLOG": oslog}, capture_output=True, check=True,
            )
            result = plistlib.loads((root / "out" / name).read_bytes())
        return job, result

    def test_default_store_only_removes_stale_mirror(self):
        original, result = self.build(STORE, extra_env={"TZ": "UTC"})
        del original["EnvironmentVariables"][DT]
        self.assertEqual(result, original)

    def test_explicit_debug_still_works(self):
        for oslog in (STORE, "all"):
            with self.subTest(oslog=oslog):
                original, result = self.build(STORE, oslog)
                self.assertEqual(result, original)

    def test_other_jobs_are_unchanged(self):
        original, result = self.build("com.example.other")
        self.assertEqual(result, original)


if __name__ == "__main__":
    unittest.main()
