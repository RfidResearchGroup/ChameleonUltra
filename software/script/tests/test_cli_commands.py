#!/usr/bin/env python3
"""Client commands that run without a device, or against a fake one."""

import argparse
import contextlib
import io
import os
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock


SCRIPT_DIR = Path(__file__).resolve().parents[1]
CLI_MAIN = SCRIPT_DIR / "chameleon_cli_main.py"
sys.path.insert(0, str(SCRIPT_DIR))

import chameleon_cli_unit  # noqa: E402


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


def run_unit(unit, **args):
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        unit.on_exec(argparse.Namespace(**args))
    return output.getvalue()


class TestDataHexsamples(unittest.TestCase):
    def test_prints_one_row_per_16_bytes(self):
        with mock.patch.object(chameleon_cli_unit, "_last_capture", bytes(range(40))):
            output = run_unit(chameleon_cli_unit.DataHexsamples(), num=512)

        self.assertIn(" 00 | 00 01 02", output)
        self.assertIn(" 01 | 10 11 12", output)
        self.assertIn(" 02 | 20 21 22 23 24 25 26 27 ", output)
        self.assertNotIn(" 03 |", output)

    def test_stops_at_the_requested_byte(self):
        with mock.patch.object(chameleon_cli_unit, "_last_capture", bytes(range(40))):
            output = run_unit(chameleon_cli_unit.DataHexsamples(), num=20)

        self.assertIn("showing 20", output)
        self.assertIn(" 01 | 10 11 12 13 ", output)
        self.assertNotIn(" 14 ", output)

    def test_zero_bytes_prints_no_rows(self):
        with mock.patch.object(chameleon_cli_unit, "_last_capture", bytes(range(40))):
            output = run_unit(chameleon_cli_unit.DataHexsamples(), num=0)

        self.assertIn("showing 0", output)
        self.assertNotIn(" 00 |", output)


if __name__ == "__main__":
    unittest.main()
