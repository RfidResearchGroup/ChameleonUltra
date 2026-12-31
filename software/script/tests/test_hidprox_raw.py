#!/usr/bin/env python3
"""Host tests for the HID Prox raw payload commands with a fake device."""

import struct
import sys
from pathlib import Path

import pytest  # pyrefly: ignore

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_main import ChameleonCLI
from chameleon_com import ChameleonCom, CMDInvalidException, Response
from chameleon_enum import Command, HIDFormat, Status, TagSpecificType

RAW_COMMANDS = {
    Command.HIDPROX_SCAN_RAW,
    Command.HIDPROX_RAW_WRITE_TO_T55XX,
    Command.HIDPROX_SET_EMU_RAW,
    Command.HIDPROX_GET_EMU_RAW,
}
FIELDS = struct.pack(">BIBIBH", HIDFormat.H10301, 123, 0, 1337, 0, 0)
PAYLOAD = bytes([44]) + bytes.fromhex("002004f60a73")


class FakeDevice(ChameleonCom):
    """Slot 1 is active. Slot 2 emulates HID Prox and slot 3 EM410X."""

    def __init__(self, unsupported):
        super().__init__()
        self.unsupported = unsupported
        self.active = 0
        self.sent = []

    def isOpen(self):
        return True

    def send_cmd_sync(self, cmd, data=b"", status=0, timeout=3):
        if cmd in self.unsupported:
            raise CMDInvalidException(f"Device unsupported cmd: {cmd}")
        self.sent.append(cmd)
        status, reply = Status.SUCCESS, b""
        if cmd == Command.GET_ACTIVE_SLOT:
            reply = bytes([self.active])
        elif cmd == Command.SET_ACTIVE_SLOT:
            self.active = data[0]
        elif cmd == Command.GET_SLOT_INFO:
            lf = [0, TagSpecificType.HIDProx, TagSpecificType.EM410X, 0, 0, 0, 0, 0]
            reply = b"".join(struct.pack("!HH", 0, t) for t in lf)
        elif cmd == Command.GET_ENABLED_SLOTS:
            reply = bytes([0, 1] * 8)
        elif cmd == Command.GET_ALL_SLOT_NICKS:
            reply = bytes(16)
        elif cmd == Command.GET_DEVICE_MODE:
            reply = b"\x01"
        elif cmd == Command.GET_DEVICE_MODEL:
            reply = b"\x00"
        elif cmd == Command.LF_T55XX_WRITE_FEATURES:
            reply = b"\x01"
        elif cmd == Command.EM410X_GET_EMU_ID:
            reply = struct.pack("!H", TagSpecificType.EM410X) + bytes(5)
        elif cmd == Command.HIDPROX_GET_EMU_ID:
            reply = FIELDS
        elif cmd == Command.HIDPROX_GET_EMU_RAW:
            reply = FIELDS + PAYLOAD
        elif cmd == Command.HIDPROX_SCAN:
            status, reply = Status.LF_TAG_OK, FIELDS + bytes(3)
        elif cmd == Command.HIDPROX_SCAN_RAW:
            status, reply = Status.LF_TAG_OK, FIELDS + PAYLOAD
        return Response(cmd, status, reply)


def run(command, unsupported=frozenset()):
    cli = ChameleonCLI()
    device = cli.device_com = FakeDevice(unsupported)
    cli.exec_cmd(command)
    return device


READS = ["hw slot list", "lf hid prox read", "lf hid prox econfig -s 2"]


@pytest.mark.parametrize("command", READS)
def test_read_shows_payload(capsys, command):
    run(command)

    out = capsys.readouterr().out
    assert "2004f60a73" in out
    assert "1337" in out


@pytest.mark.parametrize("command", READS)
def test_read_without_raw_commands_shows_fields(capsys, command):
    device = run(command, RAW_COMMANDS)

    out = capsys.readouterr().out
    assert "exception" not in out
    assert "Raw:" not in out
    assert "123" in out
    assert "1337" in out
    assert device.active == 0


@pytest.mark.parametrize(
    "command",
    [
        "lf hid prox econfig -s 2 --raw 2004f60a73",
        "lf hid prox write --raw 2004f60a73",
        "lf clone -t hid --raw 2004f60a73",
    ],
)
def test_raw_write_without_raw_commands_is_refused(capsys, command):
    device = run(command, RAW_COMMANDS)

    out = capsys.readouterr().out
    assert "This firmware doesn't support HID Prox raw payloads" in out
    assert "exception" not in out
    assert Command.HIDPROX_SET_EMU_ID not in device.sent
    assert Command.HIDPROX_WRITE_TO_T55XX not in device.sent
    assert device.active == 0
