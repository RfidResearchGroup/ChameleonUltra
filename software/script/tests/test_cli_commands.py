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
from chameleon_cmd import ChameleonCMD  # noqa: E402
from chameleon_com import ChameleonCom, Response  # noqa: E402
from chameleon_enum import Command, Status, TagSpecificType  # noqa: E402
from chameleon_utils import UnexpectedResponseError  # noqa: E402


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


class FakeDevice(ChameleonCom):
    """Answers each command from a table of (status, data) replies."""

    def __init__(self, replies):
        super().__init__()
        self.replies = replies

    def isOpen(self) -> bool:
        return True

    def send_cmd_sync(self, cmd, data=None, status=0, timeout=3, close=False):
        reply_status, reply_data = self.replies[cmd]
        return Response(cmd, reply_status, reply_data)


# Data AA BB, OID 01, tag 02, diversifier 03 04, hash 9, encryption 2
SEOS_EMU_DATA = bytes.fromhex("02aabb010101020203040902")


class FakeSlotCMD(ChameleonCMD):
    """A device with slot 1 active and holding a SEOS card."""

    def get_active_slot(self):
        return 0

    def get_slot_info(self):
        return [{"hf": TagSpecificType.SEOS.value, "lf": 0}]


class TestSeosEmulatorData(unittest.TestCase):
    def test_read_returns_the_parsed_fields(self):
        cmd = ChameleonCMD(
            FakeDevice({Command.SEOS_READ_EMU_DATA: (Status.SUCCESS, SEOS_EMU_DATA)})
        )

        data = cmd.seos_read_emu_data()

        self.assertEqual(data["data"], bytes.fromhex("aabb"))
        self.assertEqual(data["diversifier"], bytes.fromhex("0304"))
        self.assertEqual((data["hash_alg"], data["encr_alg"]), (9, 2))

    def test_read_raises_on_an_error_status(self):
        cmd = ChameleonCMD(
            FakeDevice({Command.SEOS_READ_EMU_DATA: (Status.INVALID_CMD, b"")})
        )

        with self.assertRaises(UnexpectedResponseError):
            cmd.seos_read_emu_data()

    def test_eview_prints_the_fields(self):
        unit = chameleon_cli_unit.HFSeosEView()
        unit._device_cmd = FakeSlotCMD(
            FakeDevice({Command.SEOS_READ_EMU_DATA: (Status.SUCCESS, SEOS_EMU_DATA)})
        )

        output = run_unit(unit, slot=None)

        self.assertIn("Data: AABB", output)
        self.assertIn("Diversifier: 0304", output)

    def test_eload_without_changes_sends_no_write(self):
        # FakeDevice raises KeyError for a command that isn't listed, such as SEOS_WRITE_EMU_DATA
        anti_coll = bytes.fromhex("04010203040400200100")
        unit = chameleon_cli_unit.HFSeosELoad()
        unit._device_cmd = FakeSlotCMD(
            FakeDevice(
                {
                    Command.HF14A_GET_ANTI_COLL_DATA: (Status.SUCCESS, anti_coll),
                    Command.SEOS_READ_EMU_DATA: (Status.SUCCESS, SEOS_EMU_DATA),
                }
            )
        )

        output = run_unit(unit, **vars(unit.args_parser().parse_args([])))

        self.assertIn("No changes were requested", output)


class NoTagCMD(ChameleonCMD):
    """A reader with no ISO14443-A tag in its field."""

    def hf14a_scan(self):
        return None


class TestHFMFAutopwn(unittest.TestCase):
    def test_no_tag_reports_it_once(self):
        unit = chameleon_cli_unit.HFMFAutopwn()
        unit._device_cmd = NoTagCMD(FakeDevice({}))

        output = run_unit(unit, key=None)

        self.assertEqual(output.count("ISO14443-A tag not found"), 1)


if __name__ == "__main__":
    unittest.main()
