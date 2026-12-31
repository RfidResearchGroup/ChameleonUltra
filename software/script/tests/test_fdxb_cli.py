#!/usr/bin/env python3
"""Boundary tests for the FDX-B frame helpers, commands and code lookup."""

import contextlib
import io
import re
import sys
import unittest
from pathlib import Path
from typing import Optional
from unittest import main, mock


SCRIPT_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPT_ROOT))

import chameleon_cli_unit  # noqa: E402
from chameleon_cli_unit import (  # noqa: E402
    LFFdxbClone,
    LFFdxbRead,
    LFFdxbWriteT55xx,
    fdxb_build_frame,
    fdxb_crc16,
    fdxb_frame_fields,
    fdxb_reverse_bits,
)
from chameleon_cmd import ChameleonCMD  # noqa: E402
from chameleon_com import ChameleonCom, Response  # noqa: E402
from chameleon_enum import Command, Status  # noqa: E402
from chameleon_utils import ArgsParserError, UnexpectedResponseError  # noqa: E402
from fdxb_country import (  # noqa: E402
    ICAR_MANUFACTURERS,
    ICAR_SHARED_RANGES,
    describe_country_code,
    manufacturer_name,
)


# Country code 999, national code 112233, animal flag set. Proxmark3 prints the
# same bytes as "Raw" and the same CRC-16 for this tag.
TEST_FRAME = bytes.fromhex("966D8000039F0001123B000000")
TEST_CRC = 0xDC48
# The keys a tag may carry already, which the write tries.
T55XX_OLD_KEYS = bytes.fromhex("20206666 51243648 19920427")
# No password asked for: a blank block 7, the old keys, then the no-password flag.
T55XX_KEYS = bytes(4) + T55XX_OLD_KEYS + b"\x01"

# Every field of the identification code in use, with a trailer.
ALL_FIELDS = {
    "national": 123456789012,
    "country": 985,
    "data_block": 1,
    "rudi": 1,
    "visual_start": 5,
    "reserved": 2,
    "user_info": 17,
    "retagging": 3,
    "animal": 1,
    "trailer": 0x0A1B2C,
}


def frame_from_fields(fields: dict) -> bytes:
    """Lay the fields out bit by bit, in the order ISO 11784 sends them."""
    bits = []
    for name, width in (
        ("national", 38),
        ("country", 10),
        ("data_block", 1),
        ("rudi", 1),
        ("visual_start", 3),
        ("reserved", 2),
        ("user_info", 5),
        ("retagging", 3),
        ("animal", 1),
    ):
        bits += [(fields[name] >> i) & 1 for i in range(width)]
    id_code = bytes(int("".join(map(str, bits[i : i + 8])), 2) for i in range(0, 64, 8))
    crc = fdxb_crc16(id_code).to_bytes(2, "big")
    trailer = [(fields["trailer"] >> i) & 1 for i in range(24)]
    return (
        id_code
        + crc
        + bytes(int("".join(map(str, trailer[i : i + 8])), 2) for i in range(0, 24, 8))
    )


ALL_FIELDS_FRAME = frame_from_fields(ALL_FIELDS)


def plain(text: str) -> str:
    """Output without the colour codes."""
    return re.sub(r"\x1b\[[0-9;]*m", "", text)


class MockDevice(ChameleonCom):
    """Device boundary that answers FDX-B scans from a list of responses."""

    def __init__(self, scans: Optional[list] = None):
        super().__init__()
        self.calls: list[tuple[int, Optional[bytes]]] = []
        self.scans = list(scans) if scans is not None else []

    def isOpen(self) -> bool:
        return True

    def send_cmd_sync(
        self,
        cmd: int,
        data: Optional[bytes] = None,
        status: int = 0,
        timeout: int = 3,
    ) -> Response:
        self.calls.append((cmd, data))
        if cmd == Command.GET_DEVICE_MODE:
            return Response(cmd, Status.SUCCESS, b"\x01")
        if cmd == Command.LF_T55XX_WRITE_FEATURES:
            return Response(cmd, Status.SUCCESS, b"\x01")
        if cmd == Command.FDXB_SCAN:
            scan_status, scan_data = self.scans.pop(0)
            return Response(cmd, scan_status, scan_data)
        return Response(cmd, Status.LF_TAG_OK)

    def sent(self, cmd: int) -> list:
        return [call for call in self.calls if call[0] == cmd]


def run_unit(unit, device: MockDevice, argv: list) -> str:
    unit.device_com = device
    args = unit.args_parser().parse_args(argv)
    with contextlib.redirect_stdout(io.StringIO()) as output:
        assert unit.before_exec(args)
        unit.on_exec(args)
    return plain(output.getvalue())


class TestFdxbFrame(unittest.TestCase):
    def test_build_matches_proxmark3_raw(self):
        self.assertEqual(fdxb_build_frame(999, 112233, 1), TEST_FRAME)
        self.assertEqual(fdxb_build_frame(0, 0, 0), bytes(13))
        self.assertEqual(
            fdxb_build_frame(1023, (1 << 38) - 1, 1, 0xFFFFFF),
            bytes.fromhex("FFFFFFFFFFFF8001B057FFFFFF"),
        )

    def test_fields_of_built_frame(self):
        info = fdxb_frame_fields(TEST_FRAME)
        self.assertEqual(info["country"], 999)
        self.assertEqual(info["national"], 112233)
        self.assertEqual(info["animal"], 1)
        self.assertEqual(info["data_block"], 0)
        self.assertEqual(info["trailer"], 0)
        self.assertEqual(info["crc"], TEST_CRC)
        self.assertEqual(info["crc_expected"], TEST_CRC)

    def test_every_field_is_read(self):
        info = fdxb_frame_fields(ALL_FIELDS_FRAME)
        for name, value in ALL_FIELDS.items():
            self.assertEqual(info[name], value, name)
        self.assertEqual(info["crc"], info["crc_expected"])

    def test_crc_error_is_seen(self):
        for bit in range(80):
            damaged = bytearray(TEST_FRAME)
            damaged[bit // 8] ^= 0x80 >> (bit % 8)
            info = fdxb_frame_fields(bytes(damaged))
            self.assertNotEqual(info["crc"], info["crc_expected"], bit)

    def test_extended_data_sets_data_block_flag(self):
        without = fdxb_frame_fields(fdxb_build_frame(999, 1))
        self.assertEqual((without["data_block"], without["trailer"]), (0, 0))
        zero = fdxb_frame_fields(fdxb_build_frame(999, 1, 1, 0))
        self.assertEqual((zero["data_block"], zero["trailer"]), (1, 0))
        some = fdxb_frame_fields(fdxb_build_frame(999, 1, 1, 0x016A))
        self.assertEqual((some["data_block"], some["trailer"]), (1, 0x016A))

    def test_build_rejects_values_out_of_range(self):
        for country, national, animal, extended in (
            (1024, 1, 1, None),
            (-1, 1, 1, None),
            (999, 1 << 38, 1, None),
            (999, -1, 1, None),
            (999, 1, 2, None),
            (999, 1, 1, 1 << 24),
        ):
            with self.assertRaises(ArgsParserError):
                fdxb_build_frame(country, national, animal, extended)

    def test_frame_length_is_checked(self):
        with self.assertRaises(ValueError):
            fdxb_frame_fields(TEST_FRAME[:12])

    def test_reverse_bits(self):
        self.assertEqual(fdxb_reverse_bits(b"\x01\x80\xa5\x12"), b"\x80\x01\xa5\x48")


class TestFdxbCommand(unittest.TestCase):
    def test_scan_returns_frame_data(self):
        device = MockDevice([(Status.LF_TAG_OK, TEST_FRAME)])
        self.assertEqual(ChameleonCMD(device).fdxb_scan(), TEST_FRAME)
        self.assertEqual(device.calls, [(Command.FDXB_SCAN, None)])

    def test_scan_without_tag_raises(self):
        device = MockDevice([(Status.LF_TAG_NO_FOUND, b"")])
        with self.assertRaises(UnexpectedResponseError):
            ChameleonCMD(device).fdxb_scan()

    def test_write_serializes_frame_and_keys(self):
        device = MockDevice()
        ChameleonCMD(device).fdxb_write_to_t55xx(TEST_FRAME)
        self.assertEqual(
            device.sent(Command.FDXB_WRITE_TO_T55XX),
            [(Command.FDXB_WRITE_TO_T55XX, TEST_FRAME + T55XX_KEYS)],
        )

    def test_write_with_password_sends_it_and_the_flag(self):
        device = MockDevice()
        password = bytes.fromhex("11223344")
        current = bytes.fromhex("AABBCCDD")
        ChameleonCMD(device).fdxb_write_to_t55xx(TEST_FRAME, password, current)
        self.assertEqual(
            device.sent(Command.FDXB_WRITE_TO_T55XX),
            [
                (
                    Command.FDXB_WRITE_TO_T55XX,
                    TEST_FRAME + password + current + T55XX_OLD_KEYS + b"\x02",
                )
            ],
        )

    def test_write_rejects_wrong_length_before_device_call(self):
        device = MockDevice()
        with self.assertRaises(ValueError):
            ChameleonCMD(device).fdxb_write_to_t55xx(TEST_FRAME[:12])
        self.assertEqual(device.calls, [])


class TestFdxbCli(unittest.TestCase):
    def test_commands_are_registered(self):
        names = [child.name for child in chameleon_cli_unit.lf_fdxb.children]
        self.assertEqual(names, ["read", "write", "clone"])

    def test_read_prints_fields(self):
        device = MockDevice([(Status.LF_TAG_OK, TEST_FRAME)])
        output = run_unit(LFFdxbRead(), device, [])
        self.assertIn("Animal code       : 999 000000112233", output)
        self.assertIn("Country code      : 999 (test transponder)", output)
        self.assertIn("National code     : 112233", output)
        self.assertIn("Animal flag       : 1", output)
        self.assertIn("CRC-16            : 0xDC48 (ok)", output)
        self.assertNotIn("Raw", output)

    def test_read_prints_fields_above_bit_48(self):
        device = MockDevice([(Status.LF_TAG_OK, ALL_FIELDS_FRAME)])
        output = run_unit(LFFdxbRead(), device, ["--raw"])
        self.assertIn("Animal code       : 985 123456789012", output)
        self.assertIn(
            "Country code      : 985 (ICAR manufacturer code: "
            "Destron Fearing / Digital Angel Corporation)",
            output,
        )
        self.assertIn("Data block flag   : 1", output)
        self.assertIn("RUDI bit          : 1", output)
        self.assertIn("Visual start digit: 5", output)
        self.assertIn("Reserved          : 2", output)
        self.assertIn("User information  : 17", output)
        self.assertIn("Retagging counter : 3", output)
        self.assertIn("Trailer           : 0x0A1B2C", output)
        self.assertIn(f"Raw               : {ALL_FIELDS_FRAME.hex().upper()}", output)

    def test_read_without_tag_raises(self):
        device = MockDevice([(Status.LF_TAG_NO_FOUND, b"")])
        with self.assertRaises(UnexpectedResponseError):
            run_unit(LFFdxbRead(), device, [])

    def test_read_rejects_short_response(self):
        device = MockDevice([(Status.LF_TAG_OK, TEST_FRAME[:12])])
        with self.assertRaises(UnexpectedResponseError):
            run_unit(LFFdxbRead(), device, [])

    def test_continuous_read_prints_each_read_until_enter(self):
        device = MockDevice(
            [
                (Status.LF_TAG_NO_FOUND, b""),
                (Status.LF_TAG_OK, TEST_FRAME),
                (Status.LF_TAG_OK, ALL_FIELDS_FRAME),
            ]
        )
        with mock.patch.object(
            LFFdxbRead, "_enter_pressed", side_effect=[False, False, True]
        ):
            output = run_unit(LFFdxbRead(), device, ["-@", "--raw"])
        self.assertEqual(len(device.sent(Command.FDXB_SCAN)), 3)
        lines = [line.strip() for line in output.splitlines() if "Animal code" in line]
        self.assertEqual(
            lines,
            [
                f"Animal code: 999 000000112233  Raw: {TEST_FRAME.hex().upper()}",
                f"Animal code: 985 123456789012  Raw: {ALL_FIELDS_FRAME.hex().upper()}",
            ],
        )

    def test_continuous_read_stops_on_device_error(self):
        device = MockDevice([(Status.INVALID_CMD, b"")])
        with mock.patch.object(LFFdxbRead, "_enter_pressed", return_value=False):
            with self.assertRaises(UnexpectedResponseError):
                run_unit(LFFdxbRead(), device, ["-@"])

    def test_write_builds_frame_from_fields(self):
        for unit in (LFFdxbWriteT55xx(), LFFdxbClone()):
            device = MockDevice()
            output = run_unit(
                unit, device, ["--country", "999", "--national", "112233"]
            )
            self.assertEqual(
                device.sent(Command.FDXB_WRITE_TO_T55XX),
                [(Command.FDXB_WRITE_TO_T55XX, TEST_FRAME + T55XX_KEYS)],
            )
            self.assertIn("999 000000112233", output)
            self.assertIn(TEST_FRAME.hex().upper(), output)

    def test_write_options(self):
        device = MockDevice()
        run_unit(
            LFFdxbWriteT55xx(),
            device,
            [
                "--country",
                "999",
                "--national",
                "7",
                "--animal",
                "0",
                "--extended",
                "016A",
            ],
        )
        ((_, payload),) = device.sent(Command.FDXB_WRITE_TO_T55XX)
        info = fdxb_frame_fields(payload[:13])
        self.assertEqual(
            (info["country"], info["national"], info["animal"]), (999, 7, 0)
        )
        self.assertEqual((info["data_block"], info["trailer"]), (1, 0x016A))
        self.assertEqual(info["crc"], info["crc_expected"])

    def test_write_id_takes_frame_as_read_prints_it(self):
        device = MockDevice()
        run_unit(LFFdxbWriteT55xx(), device, ["--id", TEST_FRAME.hex()])
        self.assertEqual(
            device.sent(Command.FDXB_WRITE_TO_T55XX),
            [(Command.FDXB_WRITE_TO_T55XX, TEST_FRAME + T55XX_KEYS)],
        )

    def test_write_id_accepts_fields_above_bit_48(self):
        device = MockDevice()
        run_unit(LFFdxbWriteT55xx(), device, ["--id", ALL_FIELDS_FRAME.hex().upper()])
        self.assertEqual(
            device.sent(Command.FDXB_WRITE_TO_T55XX),
            [(Command.FDXB_WRITE_TO_T55XX, ALL_FIELDS_FRAME + T55XX_KEYS)],
        )

    def test_write_password_options(self):
        for unit in (LFFdxbWriteT55xx(), LFFdxbClone()):
            device = MockDevice()
            run_unit(
                unit,
                device,
                ["--id", TEST_FRAME.hex(), "--password", "11223344"],
            )
            ((_, payload),) = device.sent(Command.FDXB_WRITE_TO_T55XX)
            self.assertEqual(
                payload,
                TEST_FRAME + bytes.fromhex("11223344") + T55XX_OLD_KEYS + b"\x02",
            )

        device = MockDevice()
        run_unit(
            LFFdxbWriteT55xx(),
            device,
            ["--id", TEST_FRAME.hex(), "--current-password", "aabbccdd"],
        )
        ((_, payload),) = device.sent(Command.FDXB_WRITE_TO_T55XX)
        self.assertEqual(
            payload,
            TEST_FRAME
            + bytes(4)
            + bytes.fromhex("AABBCCDD")
            + T55XX_OLD_KEYS
            + b"\x01",
        )

    def test_write_rejects_bad_arguments_before_device_write(self):
        bad_crc = bytearray(TEST_FRAME)
        bad_crc[0] ^= 0x01
        for argv in (
            [],
            ["--country", "999"],
            ["--national", "1"],
            ["--id", TEST_FRAME.hex()[:24]],
            ["--id", TEST_FRAME.hex() + "00"],
            ["--id", "zz" + TEST_FRAME.hex()[2:]],
            ["--id", bad_crc.hex()],
            ["--id", TEST_FRAME.hex(), "--country", "999"],
            ["--id", TEST_FRAME.hex(), "--animal", "1"],
            ["--country", "1024", "--national", "1"],
            ["--country", "999", "--national", str(1 << 38)],
            ["--country", "999", "--national", "1", "--extended", "1000000"],
            ["--country", "999", "--national", "1", "--extended", "xyz"],
            ["--id", TEST_FRAME.hex(), "--password", "112233"],
            ["--id", TEST_FRAME.hex(), "--password", "1122334455"],
            ["--id", TEST_FRAME.hex(), "--current-password", "xyz12345"],
        ):
            device = MockDevice()
            with self.assertRaises(ArgsParserError, msg=argv):
                run_unit(LFFdxbWriteT55xx(), device, argv)
            self.assertEqual(device.sent(Command.FDXB_WRITE_TO_T55XX), [], argv)

    def test_clone_help_points_to_write(self):
        description = LFFdxbClone().args_parser().description
        assert description is not None
        self.assertTrue(description.startswith("Same as 'lf fdxb write'"))


class TestFdxbCountry(unittest.TestCase):
    def test_country_codes(self):
        self.assertEqual(describe_country_code(208), "208 (Denmark)")
        self.assertEqual(describe_country_code(208, 123), "208 (Denmark)")
        self.assertEqual(describe_country_code(899), "899 (unknown country code)")
        self.assertEqual(describe_country_code(999), "999 (test transponder)")
        self.assertEqual(describe_country_code(1000), "1000 (unassigned)")
        self.assertEqual(describe_country_code(1024), "1024 (invalid)")

    def test_manufacturer_codes(self):
        self.assertEqual(
            describe_country_code(985),
            "985 (ICAR manufacturer code: Destron Fearing / Digital Angel Corporation)",
        )
        # Not granted so far.
        self.assertEqual(describe_country_code(998), "998 (ICAR manufacturer code)")
        self.assertIsNone(manufacturer_name(998))
        self.assertIsNone(manufacturer_name(208))

    def test_shared_manufacturer_codes(self):
        shared = "900 (ICAR shared manufacturer code"
        named = f"{shared}: Doowa Technology Co. Ltd.)"
        self.assertEqual(describe_country_code(900), f"{shared})")
        self.assertEqual(describe_country_code(900, 164_000_000_000), named)
        self.assertEqual(describe_country_code(900, 164_004_999_999), named)
        self.assertEqual(describe_country_code(900, 164_005_000_000), f"{shared})")
        self.assertEqual(describe_country_code(900, 3_000_000_000), f"{shared})")
        self.assertEqual(
            describe_country_code(901, 2_000_000_000),
            "901 (ICAR shared manufacturer code: BioTrace Co. Limited)",
        )

    def test_tables_are_consistent(self):
        for code in ICAR_MANUFACTURERS:
            self.assertTrue(902 <= code <= 998, code)
            self.assertNotIn(code, ICAR_SHARED_RANGES)
            self.assertTrue(ICAR_MANUFACTURERS[code].strip(), code)
        self.assertEqual(sorted(ICAR_SHARED_RANGES), [900, 901])
        for code, ranges in ICAR_SHARED_RANGES.items():
            previous_last = -1
            for first, last, name in ranges:
                # A national code has 38 bits.
                self.assertTrue(
                    previous_last < first <= last < (1 << 38), (code, first)
                )
                self.assertTrue(name.strip(), (code, first))
                self.assertEqual(manufacturer_name(code, first), name)
                self.assertEqual(manufacturer_name(code, last), name)
                previous_last = last


if __name__ == "__main__":
    main()
