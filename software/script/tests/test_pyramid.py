#!/usr/bin/env python3
"""Farpointe/Pyramid: host-side encoding and decoding, the raw emulated frame, and the
frame written to a T55xx tag.

Every frame here is synthetic. The one exception is a frame that Proxmark3 prints as
the example of its own `lf pyramid demod --raw` command.
"""

import contextlib
import io
import random
import re
import struct
import sys
import unittest
from unittest import main
from pathlib import Path
from typing import Any, cast

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import chameleon_cmd  # noqa: E402
from chameleon_cli_unit import (  # noqa: E402
    LFPyramidEconfig,
    LFPyramidRead,
    LFPyramidWriteT55xx,
    LFT55xxClone,
    pyramid_decode,
    pyramid_encode,
    pyramid_is_standard,
)
from chameleon_com import Response  # noqa: E402
from chameleon_enum import Command, Status, TagSpecificType  # noqa: E402
from chameleon_utils import ArgsParserError, UnexpectedResponseError  # noqa: E402

# The frame the firmware gives a new Pyramid slot (lf_tag_pyramid_data_factory):
# a standard 26-bit card, facility code 0, card number 0.
FIRMWARE_DEFAULT_FRAME = bytes.fromhex("000101010101010101010140010102C7")
# Printed by Proxmark3 as the example of `lf pyramid demod --raw`.
PROXMARK_EXAMPLE = bytes.fromhex("00010101010101010101016EB35E5DA4")
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def crc8_maxim(data: bytes) -> int:
    """CRC-8/Maxim (poly 0x31 reflected, 0x8C, init 0x00), the trailer of every Pyramid frame."""
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8C if crc & 1 else crc >> 1
    return crc


def is_odd_parity(byte: int) -> bool:
    return bin(byte).count("1") % 2 == 1


def bits_of(value: int, width: int) -> list:
    return [(value >> i) & 1 for i in range(width - 1, -1, -1)]


def build_frame(payload: list) -> bytes:
    """Build a 16-byte frame from its data bits, the 105 bits that carry data.

    The data bits are packed MSB-first in groups of 7, each completed by a bit
    that gives the group odd parity. The last group is the CRC-8/Maxim over
    bytes 2..14; it is odd as well as soon as bytes 2..14 are.
    """
    payload = payload + [0] * (105 - len(payload))
    groups = []
    for i in range(0, 98, 7):
        group = payload[i : i + 7]
        groups.append((int("".join(map(str, group)), 2) << 1) | (1 - sum(group) % 2))
    frame = b"\x00" + bytes(groups)
    return frame + bytes([crc8_maxim(frame[2:])])


def build_other_frame(seed: int) -> bytes:
    """A valid frame of no known layout: the 16-bit preamble, then pseudo-random bits."""
    rng = random.Random(seed)
    payload = [rng.getrandbits(1) for _ in range(98)]
    payload[0:7] = [0] * 7  # with the first byte: fifteen 0s and a 1
    payload[7:9] = [1, 0]  # not the last byte of the standard preamble
    return build_frame(payload)


def data_bits(frame: bytes) -> list:
    """The 105 data bits of a frame: every 8-bit group of bits 8..127 without its parity bit."""
    bits = [(frame[i >> 3] >> (7 - (i & 7))) & 1 for i in range(128)]
    out = []
    for word in range(8, 128, 8):
        out.extend(bits[word : word + 7])
    return out


def is_valid_frame(frame: bytes) -> bool:
    return (
        len(frame) == 16
        and frame[:2] == bytes.fromhex("0001")
        and all(is_odd_parity(b) for b in frame[1:])
        and crc8_maxim(frame[2:15]) == frame[15]
    )


class FakeChameleon:
    """Answers like a connected Chameleon Ultra in reader mode, whose slots all hold the
    same LF type. A T55xx write makes the tag answer the next read with the written frame."""

    def __init__(self, frame: bytes, lf_type: int = TagSpecificType.Pyramid):
        self.frame = frame
        self.lf_type = lf_type
        self.set_status = Status.SUCCESS
        self.write_status = Status.LF_TAG_OK
        self.scan_status = Status.LF_TAG_OK
        self.readback: bytes | None = (
            None  # what the tag sends after a write; None: the written frame
        )
        self.sent = []
        self.commands = []  # unknown command list: the client asks about the password flag

    def isOpen(self):
        return True

    def send_cmd_sync(self, cmd, data: bytes | None = None):
        self.sent.append((cmd, data))
        data = data or b""
        status, payload = Status.SUCCESS, b""
        if cmd == Command.GET_DEVICE_MODE:
            payload = b"\x01"
        elif cmd == Command.GET_DEVICE_MODEL:
            payload = b"\x00"
        elif cmd == Command.GET_SLOT_INFO:
            payload = struct.pack(">HH", 0, self.lf_type) * 8
        elif cmd == Command.GET_ACTIVE_SLOT:
            payload = b"\x00"
        elif cmd == Command.LF_T55XX_WRITE_FEATURES:
            payload = b"\x01"  # password mode is opt-in, the flags byte is understood
        elif cmd == Command.PYRAMID_SCAN:
            status, payload = self.scan_status, self.frame
        elif cmd == Command.PYRAMID_SET_EMU_ID:
            if len(data) == 16 and self.set_status == Status.SUCCESS:
                self.frame = bytes(data)
            else:
                status = Status.PAR_ERR
        elif cmd == Command.PYRAMID_GET_EMU_ID:
            payload = self.frame
        elif cmd == Command.PYRAMID_WRITE_TO_T55XX:
            status = self.write_status
            if status == Status.LF_TAG_OK:
                self.frame = (
                    self.readback if self.readback is not None else bytes(data[:16])
                )
        elif cmd != Command.SET_ACTIVE_SLOT:
            raise AssertionError(f"unexpected command {cmd!r}")
        return Response(cmd=cmd, status=status, data=payload)


def run_cli(unit_cls, argv, device):
    """Run one CLI unit against a fake device; return its output without colour codes."""
    unit = unit_cls()
    unit.device_com = device
    args = unit.args_parser().parse_args(argv)
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        if unit.before_exec(args):
            unit.on_exec(args)
            unit.after_exec(args)
    return ANSI.sub("", output.getvalue())


def command_object(device: FakeChameleon) -> chameleon_cmd.ChameleonCMD:
    """The command layer over the fake device, which does not derive from the serial class."""
    return chameleon_cmd.ChameleonCMD(cast(Any, device))


def writes_of(device):
    return [data for cmd, data in device.sent if cmd == Command.PYRAMID_WRITE_TO_T55XX]


class TestPyramidFrames(unittest.TestCase):
    def test_built_frames_have_odd_parity_and_a_valid_crc(self):
        frames = [pyramid_encode(26, 123, 456), pyramid_encode(35, 1234, 456)]
        frames += [build_other_frame(seed) for seed in range(20)]
        for frame in frames:
            self.assertTrue(is_valid_frame(frame), frame.hex())

    def test_standard_frames_are_told_from_any_other(self):
        for frame in (
            pyramid_encode(26, 123, 456),
            pyramid_encode(35, 7, 8),
            FIRMWARE_DEFAULT_FRAME,
        ):
            self.assertTrue(pyramid_is_standard(frame))
        for seed in range(20):
            frame = build_other_frame(seed)
            self.assertEqual(frame[:2], bytes.fromhex("0001"))
            self.assertFalse(pyramid_is_standard(frame))

    def test_standard_frames_decode_as_before(self):
        self.assertEqual(pyramid_decode(PROXMARK_EXAMPLE), (26, 123, 11223))
        self.assertEqual(pyramid_decode(FIRMWARE_DEFAULT_FRAME), (26, 0, 0))
        # A frame with the standard preamble but another format length: the card
        # number is still read from the same 16 bits, the facility code is not shown.
        payload = [0] * 15 + [1] + [0] * 65 + bits_of(11231, 16) + [0]
        self.assertEqual(pyramid_decode(build_frame(payload)), (82, None, 11231))

    def test_frame_must_be_16_bytes(self):
        with self.assertRaises(ValueError):
            pyramid_decode(b"\x00" * 15)


class TestPyramidEncode(unittest.TestCase):
    def test_matches_the_frame_proxmark3_prints_as_its_example(self):
        self.assertEqual(pyramid_encode(26, 123, 11223), PROXMARK_EXAMPLE)
        self.assertEqual(pyramid_encode(26, 0, 0), FIRMWARE_DEFAULT_FRAME)

    def test_26_bit_frames_read_back_with_the_decoder(self):
        values = [(0, 0), (255, 65535), (123, 11223), (1, 1), (128, 32768)]
        rng = random.Random(1)
        values += [(rng.randrange(256), rng.randrange(65536)) for _ in range(200)]
        for facility, card in values:
            frame = pyramid_encode(26, facility, card)
            self.assertTrue(is_valid_frame(frame), frame.hex())
            self.assertTrue(pyramid_is_standard(frame))
            self.assertEqual(pyramid_decode(frame), (26, facility, card))

    def test_26_bit_parity_follows_the_wiegand_definition(self):
        # The leading parity bit covers the first 12 of the 24 data bits and the
        # trailing one the last 12, as Proxmark3's wiegand_add_parity() does. The
        # first version of the encoder built the leading one from 20 bits instead,
        # and nothing else caught it: the decoder does not look at these two bits.
        self.assertEqual(
            pyramid_encode(26, 1, 16), bytes.fromhex("00010101010101010101016110014023")
        )
        rng = random.Random(3)
        for facility, card in [(1, 16), (255, 65535), (0, 1), (128, 32768)] + [
            (rng.randrange(256), rng.randrange(65536)) for _ in range(200)
        ]:
            frame = pyramid_encode(26, facility, card)
            data = data_bits(frame)
            self.assertEqual(data[:71], [0] * 71)
            self.assertEqual(data[71], 1)
            first = bits_of(facility, 8) + bits_of(card, 16)[:4]
            last = bits_of(card, 16)[4:]
            self.assertEqual(data[73:85], first)
            self.assertEqual(data[85:97], last)
            self.assertEqual(data[72], sum(first) % 2)
            self.assertEqual(data[97], 1 - sum(last) % 2)

    def test_35_bit_frames(self):
        values = [(0, 0), (0x1FFFF, 65535), (1000, 123), (65536, 7)]
        rng = random.Random(2)
        values += [(rng.randrange(1 << 17), rng.randrange(65536)) for _ in range(200)]
        for facility, card in values:
            frame = pyramid_encode(35, facility, card)
            self.assertTrue(is_valid_frame(frame), frame.hex())
            self.assertTrue(pyramid_is_standard(frame))
            self.assertEqual(pyramid_decode(frame), (35, facility, card))
            # Read the fields by hand: the format starts at bit 62, then an even
            # parity bit over the 17 facility bits, the card number, and an odd
            # parity bit over the last facility bit and the card number.
            data = data_bits(frame)
            self.assertEqual(data[:62], [0] * 62)
            self.assertEqual(data[62], 1)
            self.assertEqual(data[63], sum(bits_of(facility, 17)) % 2)
            self.assertEqual(data[64:81], bits_of(facility, 17))
            self.assertEqual(data[81:97], bits_of(card, 16))
            self.assertEqual(data[97], 1 - sum([facility & 1] + bits_of(card, 16)) % 2)

    def test_values_outside_the_format_are_refused(self):
        for fmt_len, facility, card in (
            (26, 256, 1),
            (26, -1, 1),
            (26, 0, 65536),
            (26, 0, -1),
            (35, 1 << 17, 1),
            (35, 0, 65536),
        ):
            with self.assertRaises(ValueError):
                pyramid_encode(fmt_len, facility, card)


class TestPyramidRawEmuFrame(unittest.TestCase):
    # Nothing is re-encoded or checked on the way to the slot: length is the only rule.
    FRAMES = [
        build_other_frame(1),
        PROXMARK_EXAMPLE,
        FIRMWARE_DEFAULT_FRAME,
        b"\x00" * 16,
        b"\xff" * 16,
    ]

    def test_set_sends_the_frame_verbatim(self):
        for frame in self.FRAMES:
            device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
            command_object(device).pyramid_set_emu_id(frame)
            self.assertEqual(device.sent, [(Command.PYRAMID_SET_EMU_ID, frame)])
            self.assertEqual(device.frame, frame)

    def test_get_returns_the_stored_frame(self):
        for frame in self.FRAMES:
            device = FakeChameleon(frame)
            self.assertEqual(command_object(device).pyramid_get_emu_id(), frame)

    def test_set_needs_exactly_16_bytes(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        cmd = command_object(device)
        for length in (0, 15, 17, 32):
            with self.assertRaises(ValueError):
                cmd.pyramid_set_emu_id(b"\x55" * length)
        self.assertEqual(device.sent, [])

    def test_refused_set_raises(self):
        # The firmware refuses the frame when the active slot is not a Pyramid one.
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        device.set_status = Status.PAR_ERR
        with self.assertRaises(UnexpectedResponseError):
            command_object(device).pyramid_set_emu_id(FIRMWARE_DEFAULT_FRAME)

    def test_command_ids(self):
        # Reserved for these commands in docs/command_ids.md.
        self.assertEqual(Command.PYRAMID_SET_EMU_ID, 5900)
        self.assertEqual(Command.PYRAMID_GET_EMU_ID, 5901)
        self.assertEqual(Command.PYRAMID_WRITE_TO_T55XX, 3066)


class TestPyramidCli(unittest.TestCase):
    def test_read_prints_a_frame_of_no_known_layout(self):
        for seed in range(20):
            frame = build_other_frame(seed)
            out = run_cli(LFPyramidRead, [], FakeChameleon(frame))
            self.assertIn("not the standard one", out)
            self.assertIn("MAXSecure", out)
            self.assertIn(frame.hex().upper(), out)
            # Nothing may be read from such a frame with the standard layout
            # (the labels of the decoded lines, not the words of the hint).
            self.assertNotIn("Format length:", out)
            self.assertNotIn("Facility:", out)
            self.assertNotIn("Card number:", out)

    def test_read_prints_standard_frames_as_before(self):
        frame = PROXMARK_EXAMPLE
        out = run_cli(LFPyramidRead, [], FakeChameleon(frame))
        self.assertIn("Format length: 26", out)
        self.assertIn("Facility:      123 [0x7B]", out)
        self.assertIn("Card number:   11223", out)
        self.assertIn(frame.hex().upper(), out)
        self.assertNotIn("MAXSecure", out)

    def test_econfig_sets_the_raw_frame_verbatim(self):
        frame = b"\x00" * 16  # not a valid card frame, stored as-is anyway
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        out = run_cli(LFPyramidEconfig, ["--raw", frame.hex().upper()], device)
        # The slot lookup goes before it; the frame itself is the only payload.
        sets = [data for cmd, data in device.sent if cmd == Command.PYRAMID_SET_EMU_ID]
        self.assertEqual(sets, [frame])
        self.assertEqual(device.frame, frame)
        self.assertIn("Pyramid emu frame set to", out)

    def test_econfig_builds_a_standard_frame_from_fc_and_cn(self):
        for argv, expected in (
            (["--fc", "123", "--cn", "11223"], PROXMARK_EXAMPLE),
            (["--cn", "5"], pyramid_encode(26, 0, 5)),  # no facility code means 0
            (
                ["--fmt", "35", "--fc", "1000", "--cn", "123"],
                pyramid_encode(35, 1000, 123),
            ),
        ):
            device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
            run_cli(LFPyramidEconfig, argv, device)
            sets = [
                data for cmd, data in device.sent if cmd == Command.PYRAMID_SET_EMU_ID
            ]
            self.assertEqual(sets, [expected])
            self.assertEqual(device.frame, expected)

    def test_econfig_reads_back_the_stored_frame(self):
        for frame, standard in (
            (build_other_frame(1), False),
            (FIRMWARE_DEFAULT_FRAME, True),
        ):
            out = run_cli(LFPyramidEconfig, [], FakeChameleon(frame))
            self.assertIn(f"Pyramid emu frame: {frame.hex().upper()}", out)
            self.assertEqual("MAXSecure" in out, not standard)

    def test_econfig_raw_must_be_16_bytes_of_hex(self):
        for raw in ("00" * 15, "00" * 17, "zz" * 16, "0" * 31, ""):
            device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
            with self.assertRaises(ArgsParserError):
                run_cli(LFPyramidEconfig, ["--raw", raw], device)
            self.assertEqual(device.sent, [])

    def test_frame_arguments_that_describe_no_single_frame(self):
        frame = build_other_frame(1).hex().upper()
        for argv in (
            ["--fc", "1"],  # a facility code without a card number
            ["--fc", "1", "--cn", "2", "--raw", frame],  # both ways at once
            ["--fc", "256", "--cn", "2"],  # outside the 26-bit facility code
            ["--cn", "65536"],
            ["--fmt", "35", "--fc", "131072", "--cn", "2"],
        ):
            device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
            with self.assertRaises(ArgsParserError):
                run_cli(LFPyramidEconfig, argv, device)
            # The slot lookup goes before it; no frame may reach the slot.
            self.assertEqual(
                [cmd for cmd, _ in device.sent if cmd == Command.PYRAMID_SET_EMU_ID], []
            )

    def test_write_sends_the_frame_then_verifies_it_by_reading_the_tag(self):
        for frame in (build_other_frame(1), PROXMARK_EXAMPLE):
            device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
            argv = ["--raw", frame.hex().upper()]
            out = run_cli(LFPyramidWriteT55xx, argv, device)
            # The frame, then the no-password key, the legacy passwords to try, and the
            # flag that asks for no password.
            expected = (
                frame
                + chameleon_cmd.no_password_key
                + b"".join(chameleon_cmd.old_keys)
                + bytes([chameleon_cmd.T55XX_WRITE_FLAG_NO_PASSWORD])
            )
            self.assertEqual(writes_of(device), [expected])
            self.assertIn("read-back matches the frame", out)
            self.assertNotIn("WARNING", out)

    def test_write_sets_no_password_unless_one_is_given(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        run_cli(LFPyramidWriteT55xx, ["--raw", PROXMARK_EXAMPLE.hex().upper()], device)
        payload = writes_of(device)[0]
        self.assertEqual(payload[16:20], bytes(4))
        self.assertEqual(payload[-1], chameleon_cmd.T55XX_WRITE_FLAG_NO_PASSWORD)

    def test_write_with_a_password_sends_it_and_the_flag(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        run_cli(
            LFPyramidWriteT55xx,
            ["--raw", PROXMARK_EXAMPLE.hex().upper(), "--password", "11223344"],
            device,
        )
        payload = writes_of(device)[0]
        self.assertEqual(payload[16:20], bytes.fromhex("11223344"))
        self.assertEqual(payload[-1], chameleon_cmd.T55XX_WRITE_FLAG_SET_PASSWORD)

    def test_write_can_build_the_frame_from_fc_and_cn(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        argv = ["--fc", "123", "--cn", "11223"]
        out = run_cli(LFPyramidWriteT55xx, argv, device)
        self.assertEqual(writes_of(device)[0][:16], PROXMARK_EXAMPLE)
        self.assertIn("read-back matches the frame", out)

    def test_write_reports_what_the_tag_answers(self):
        frame = PROXMARK_EXAMPLE.hex().upper()

        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        device.readback = build_other_frame(1)
        out = run_cli(LFPyramidWriteT55xx, ["--raw", frame], device)
        self.assertIn("read-back mismatch", out)
        self.assertNotIn("matches the frame", out)

        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        device.scan_status = Status.LF_TAG_NO_FOUND
        out = run_cli(LFPyramidWriteT55xx, ["--raw", frame], device)
        self.assertIn("read-back failed: tag not found", out)

        # The write command itself came back with an error.
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        device.write_status = Status.PAR_ERR
        with self.assertRaises(UnexpectedResponseError):
            run_cli(LFPyramidWriteT55xx, ["--raw", frame], device)

    def test_write_needs_a_frame(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        with self.assertRaises(ArgsParserError):
            run_cli(LFPyramidWriteT55xx, [], device)
        self.assertEqual(writes_of(device), [])

    def test_clone_writes_the_frame(self):
        frame = build_other_frame(1)
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        argv = ["--type", "pyramid", "--raw", frame.hex()]
        out = run_cli(LFT55xxClone, argv, device)
        self.assertEqual(writes_of(device)[0][:16], frame)
        self.assertIn("read-back matches the frame", out)

        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        argv = ["--type", "pyramid", "--fmt", "35", "--fc", "9", "--cn", "4"]
        run_cli(LFT55xxClone, argv, device)
        self.assertEqual(writes_of(device)[0][:16], pyramid_encode(35, 9, 4))

        with self.assertRaises(ArgsParserError):
            run_cli(LFT55xxClone, ["--type", "pyramid"], FakeChameleon(frame))

    def test_clone_refuses_raw_for_other_types(self):
        # Ignoring it would write a default ioProx card and report success.
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        argv = ["--type", "ioprox", "--raw", "007854E03A5D65AB"]
        with self.assertRaisesRegex(ArgsParserError, "--raw8"):
            run_cli(LFT55xxClone, argv, device)
        self.assertEqual(writes_of(device), [])

    def test_econfig_warns_when_the_slot_is_not_pyramid(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME, lf_type=TagSpecificType.EM410X)
        out = run_cli(LFPyramidEconfig, [], device)
        self.assertIn("Slot LF type is not Pyramid", out)
        self.assertIn("hw slot type", out)
        self.assertIn(FIRMWARE_DEFAULT_FRAME.hex().upper(), out)


if __name__ == "__main__":
    main()
