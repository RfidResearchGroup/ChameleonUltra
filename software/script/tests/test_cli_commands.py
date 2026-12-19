#!/usr/bin/env python3
"""Client commands that run without a device, or against a fake one."""

import os
import subprocess
import sys
import unittest
from pathlib import Path


SCRIPT_DIR = Path(__file__).resolve().parents[1]
CLI_MAIN = SCRIPT_DIR / "chameleon_cli_main.py"


def run_command(command):
    env = os.environ.copy()
    env["PYTHONPATH"] = str(SCRIPT_DIR)
    return subprocess.run(
        [sys.executable, str(CLI_MAIN), "--command", command],
        stdin=subprocess.DEVNULL,
        text=True,
        capture_output=True,
        timeout=10,
        env=env,
    )


class TestDataCommandsWithoutCapture(unittest.TestCase):
    def test_each_asks_for_lf_sniff(self):
        for command in [
            "data hexsamples",
            "data plot",
            "data manrawdecode",
            "data modulation",
        ]:
            with self.subTest(command=command):
                result = run_command(command)

                self.assertIn("No capture in buffer", result.stdout)
                self.assertNotIn("Traceback", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
