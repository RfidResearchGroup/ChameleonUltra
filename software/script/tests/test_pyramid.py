#!/usr/bin/env python3
"""Farpointe/Pyramid frames: host-side decoding and the raw emulated frame.

Every frame here is synthetic.
"""

import contextlib
import io
import random
import re
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import chameleon_cmd  # noqa: E402
from chameleon_cli_unit import (  # noqa: E402
    LFPyramidEconfig,
    LFPyramidRead,
    pyramid_decode,
    pyramid_is_standard,
)
from chameleon_com import Response  # noqa: E402
from chameleon_enum import Command, Status, TagSpecificType  # noqa: E402
from chameleon_utils import ArgsParserError, UnexpectedResponseError  # noqa: E402

# The frame the firmware gives a new Pyramid slot (lf_tag_pyramid_data_factory).
FIRMWARE_DEFAULT_FRAME = bytes.fromhex("0001014A3E0101010101014AE35E7F4F")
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


def build_standard26_frame(facility: int, card: int) -> bytes:
    """Standard 26-bit frame: sentinel, facility code and card number with parity."""
    fc, cn = bits_of(facility, 8), bits_of(card, 16)
    payload = [0] * 71 + [1]
    payload.append(sum(fc + cn[:12]) % 2)  # leading parity, even
    payload += fc + cn
    payload.append(1 - sum(cn[4:]) % 2)  # trailing parity, odd
    return build_frame(payload)


def build_other_frame(seed: int) -> bytes:
    """A valid frame of no known layout: the 16-bit preamble, then pseudo-random bits."""
    rng = random.Random(seed)
    payload = [rng.getrandbits(1) for _ in range(98)]
    payload[0:7] = [0] * 7  # with the first byte: fifteen 0s and a 1
    payload[7:9] = [1, 0]  # not the last byte of the standard preamble
    return build_frame(payload)


class FakeChameleon:
    """Answers like a connected Chameleon in reader mode, whose slots all hold the same LF type."""

    def __init__(self, frame: bytes, lf_type: int = TagSpecificType.Pyramid):
        self.frame = frame
        self.lf_type = lf_type
        self.set_status = Status.SUCCESS
        self.sent = []

    def isOpen(self):
        return True

    def send_cmd_sync(self, cmd, data=None):
        self.sent.append((cmd, data))
        status, payload = Status.SUCCESS, b""
        if cmd == Command.GET_DEVICE_MODE:
            payload = b"\x01"
        elif cmd == Command.GET_SLOT_INFO:
            payload = struct.pack(">HH", 0, self.lf_type) * 8
        elif cmd == Command.GET_ACTIVE_SLOT:
            payload = b"\x00"
        elif cmd == Command.PYRAMID_SCAN:
            status, payload = Status.LF_TAG_OK, self.frame
        elif cmd == Command.PYRAMID_SET_EMU_ID:
            if len(data) == 16 and self.set_status == Status.SUCCESS:
                self.frame = bytes(data)
            else:
                status = Status.PAR_ERR
        elif cmd == Command.PYRAMID_GET_EMU_ID:
            payload = self.frame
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


class TestPyramidFrames(unittest.TestCase):
    FACILITY_CARD = [(4321, 87654), (0, 0), (0xFFFF, 0x1FFFF), (1002, 3)]

    def test_built_frames_have_odd_parity_and_a_valid_crc(self):
        frames = [build_standard26_frame(123, 456), FIRMWARE_DEFAULT_FRAME]
        frames += [build_other_frame(seed) for seed in range(20)]
        for frame in frames:
            self.assertEqual(len(frame), 16)
            self.assertEqual(frame[:2], b"\x00\x01")
            self.assertTrue(all(is_odd_parity(b) for b in frame[1:]), frame.hex())
            self.assertEqual(crc8_maxim(frame[2:15]), frame[15], frame.hex())

    def test_standard_frames_are_told_from_any_other(self):
        for frame in (build_standard26_frame(123, 456), FIRMWARE_DEFAULT_FRAME):
            self.assertTrue(pyramid_is_standard(frame))
        for seed in range(20):
            frame = build_other_frame(seed)
            self.assertEqual(frame[:2], bytes.fromhex("0001"))
            self.assertFalse(pyramid_is_standard(frame))

    def test_standard_frames_decode_as_before(self):
        self.assertEqual(
            pyramid_decode(build_standard26_frame(123, 456)), (26, 123, 456)
        )
        # A frame with the standard preamble but another format length.
        self.assertEqual(pyramid_decode(FIRMWARE_DEFAULT_FRAME), (82, None, 11231))

    def test_frame_must_be_16_bytes(self):
        with self.assertRaises(ValueError):
            pyramid_decode(b"\x00" * 15)


class TestPyramidRawEmuFrame(unittest.TestCase):
    # Nothing is re-encoded or checked on the way to the slot: length is the only rule.
    FRAMES = [
        build_other_frame(1),
        build_standard26_frame(123, 456),
        FIRMWARE_DEFAULT_FRAME,
        b"\x00" * 16,
        b"\xff" * 16,
    ]

    def test_set_sends_the_frame_verbatim(self):
        for frame in self.FRAMES:
            device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
            chameleon_cmd.ChameleonCMD(device).pyramid_set_emu_id(frame)
            self.assertEqual(device.sent, [(Command.PYRAMID_SET_EMU_ID, frame)])
            self.assertEqual(device.frame, frame)

    def test_get_returns_the_stored_frame(self):
        for frame in self.FRAMES:
            device = FakeChameleon(frame)
            self.assertEqual(
                chameleon_cmd.ChameleonCMD(device).pyramid_get_emu_id(), frame
            )

    def test_set_needs_exactly_16_bytes(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        cmd = chameleon_cmd.ChameleonCMD(device)
        for length in (0, 15, 17, 32):
            with self.assertRaises(ValueError):
                cmd.pyramid_set_emu_id(b"\x55" * length)
        self.assertEqual(device.sent, [])

    def test_refused_set_raises(self):
        # The firmware refuses the frame when the active slot is not a Pyramid one.
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        device.set_status = Status.PAR_ERR
        with self.assertRaises(UnexpectedResponseError):
            chameleon_cmd.ChameleonCMD(device).pyramid_set_emu_id(
                FIRMWARE_DEFAULT_FRAME
            )

    def test_command_ids(self):
        # 5014 and 5015 are the Paradox commands; these two were free on main.
        self.assertEqual(Command.PYRAMID_SET_EMU_ID, 5018)
        self.assertEqual(Command.PYRAMID_GET_EMU_ID, 5019)


class TestPyramidCli(unittest.TestCase):
    def test_read_prints_a_frame_of_no_known_layout(self):
        for seed in range(20):
            frame = build_other_frame(seed)
            out = run_cli(LFPyramidRead, [], FakeChameleon(frame))
            self.assertIn("not the standard one", out)
            self.assertIn("MAXSecure", out)
            self.assertIn(frame.hex().upper(), out)
            # Nothing may be read from such a frame with the standard layout.
            # (the labels of the decoded lines, not the words of the hint)
            self.assertNotIn("Format length:", out)
            self.assertNotIn("Facility:", out)
            self.assertNotIn("Card number:", out)

    def test_read_prints_standard_frames_as_before(self):
        frame = build_standard26_frame(123, 456)
        out = run_cli(LFPyramidRead, [], FakeChameleon(frame))
        self.assertIn("Format length: 26", out)
        self.assertIn("Facility:      123 [0x7B]", out)
        self.assertIn("Card number:   456", out)
        self.assertIn(frame.hex().upper(), out)
        self.assertNotIn("MAXSecure", out)

        out = run_cli(LFPyramidRead, [], FakeChameleon(FIRMWARE_DEFAULT_FRAME))
        self.assertIn("Format length: 82", out)
        self.assertNotIn("Facility", out)
        self.assertIn("Card number:   11231", out)
        self.assertIn(FIRMWARE_DEFAULT_FRAME.hex().upper(), out)

    def test_econfig_sets_the_raw_frame_verbatim(self):
        frame = b"\x00" * 16  # not a valid card frame, stored as-is anyway
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME)
        out = run_cli(LFPyramidEconfig, ["--raw", frame.hex().upper()], device)
        # The slot lookup goes before it; the frame itself is the only payload.
        sets = [data for cmd, data in device.sent if cmd == Command.PYRAMID_SET_EMU_ID]
        self.assertEqual(sets, [frame])
        self.assertEqual(device.frame, frame)
        self.assertIn("Pyramid emu frame set to", out)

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

    def test_econfig_warns_when_the_slot_is_not_pyramid(self):
        device = FakeChameleon(FIRMWARE_DEFAULT_FRAME, lf_type=TagSpecificType.EM410X)
        out = run_cli(LFPyramidEconfig, [], device)
        self.assertIn("Slot LF type is not Pyramid", out)
        self.assertIn("hw slot type", out)
        self.assertIn(FIRMWARE_DEFAULT_FRAME.hex().upper(), out)
