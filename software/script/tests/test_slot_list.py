#!/usr/bin/env python3
"""Host tests for hw slot list with a fake device."""

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_main import ChameleonCLI
from chameleon_com import ChameleonCom, CMDInvalidException, Response
from chameleon_enum import Command, Status, TagSpecificType


class FakeDevice(ChameleonCom):
    """Slot 1 is active. Slot 3 emulates EM410X."""

    def __init__(self, unsupported):
        super().__init__()
        self.unsupported = unsupported
        self.active = 0
        self.activated = []

    def isOpen(self):
        return True

    def send_cmd_sync(self, cmd, data=b"", status=0, timeout=3):
        if cmd in self.unsupported:
            raise CMDInvalidException(f"Device unsupported cmd: {cmd}")
        reply = b""
        if cmd == Command.GET_ACTIVE_SLOT:
            reply = bytes([self.active])
        elif cmd == Command.SET_ACTIVE_SLOT:
            self.active = data[0]
            self.activated.append(self.active)
        elif cmd == Command.GET_SLOT_INFO:
            lf = [0, 0, TagSpecificType.EM410X, 0, 0, 0, 0, 0]
            reply = b"".join(struct.pack("!HH", 0, t) for t in lf)
        elif cmd == Command.GET_ENABLED_SLOTS:
            reply = bytes([0, 1] * 8)
        elif cmd == Command.GET_ALL_SLOT_NICKS:
            reply = bytes(16)
        elif cmd == Command.EM410X_GET_EMU_ID:
            reply = struct.pack("!H", TagSpecificType.EM410X) + bytes(5)
        return Response(cmd, Status.SUCCESS, reply)


def slots_activated(unsupported):
    cli = ChameleonCLI()
    device = cli.device_com = FakeDevice(unsupported)
    cli.exec_cmd("hw slot list")
    return device.activated


def test_slot_list_restores_active_slot():
    assert slots_activated(set()) == [2, 0]


def test_slot_list_restores_active_slot_after_error():
    assert slots_activated({Command.EM410X_GET_EMU_ID}) == [2, 0]
