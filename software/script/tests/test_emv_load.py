#!/usr/bin/env python3
"""Host tests for `emv load` and `emv scan` with a fake device."""

import struct
import sys
from pathlib import Path

import pytest  # pyrefly: ignore

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_main import ChameleonCLI
from chameleon_com import Response
from chameleon_enum import Command, Status, TagSpecificType


class FakeDevice:
    """Slot 1 is active. Slots 1 and 3 are HF14A_4, the others MIFARE Classic."""

    def __init__(self):
        self.active = 0
        self.sent = []

    def isOpen(self):
        return True

    def send_cmd_sync(self, cmd, data=None, status=0, timeout=3):
        self.sent.append((cmd, data))
        reply = b""
        if cmd == Command.GET_ACTIVE_SLOT:
            reply = bytes([self.active])
        elif cmd == Command.SET_ACTIVE_SLOT:
            self.active = data[0]
        elif cmd == Command.GET_SLOT_INFO:
            hf = [TagSpecificType.MIFARE_1024] * 8
            hf[0] = hf[2] = TagSpecificType.HF14A_4
            reply = b"".join(struct.pack("!HH", t, 0) for t in hf)
        return Response(cmd, Status.SUCCESS, reply)

    def writes(self):
        reads = (Command.GET_ACTIVE_SLOT, Command.GET_SLOT_INFO)
        return [(cmd, data) for cmd, data in self.sent if cmd not in reads]


@pytest.fixture
def cli():
    cli = ChameleonCLI()
    cli.device_com = FakeDevice()
    return cli


OPTIONS = ["--cmd 00A4 --resp 9000", "--defaults", "--clear"]


@pytest.mark.parametrize("options", OPTIONS)
def test_load_refuses_slot_of_another_type(cli, capsys, options):
    cli.exec_cmd(f"emv load {options} -s 2")

    assert "Slot 2 not configured as HF14A_4" in capsys.readouterr().out
    assert cli.device_com.writes() == []


@pytest.mark.parametrize("options", OPTIONS)
def test_load_refuses_active_slot_of_another_type(cli, capsys, options):
    cli.device_com.active = 1
    cli.exec_cmd(f"emv load {options}")

    assert "Slot 2 not configured as HF14A_4" in capsys.readouterr().out
    assert cli.device_com.writes() == []


@pytest.mark.parametrize("options", OPTIONS)
def test_load_writes_to_hf14a_4_slot(cli, options):
    cli.exec_cmd(f"emv load {options} -s 3")

    writes = cli.device_com.writes()
    assert writes[0] == (Command.SET_ACTIVE_SLOT, b"\x02")
    assert writes[-1] == (Command.SET_ACTIVE_SLOT, b"\x00")
    assert {cmd for cmd, _ in writes[1:-1]} == {Command.HF14A_4_STATIC_RESP}
