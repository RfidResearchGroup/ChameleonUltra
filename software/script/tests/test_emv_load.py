#!/usr/bin/env python3
"""Host tests for `emv load` and `emv scan` with a fake device."""

import json
import socket
import struct
import sys
import threading
import time
from pathlib import Path

import pytest  # pyrefly: ignore

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_main import ChameleonCLI
from chameleon_com import ChameleonCom, Response, TransportType
from chameleon_enum import Command, Status, TagSpecificType


class FakeDevice(ChameleonCom):
    """Slot 1 is active. Slots 1 and 3 are HF14A_4, the others MIFARE Classic."""

    def __init__(self):
        super().__init__()
        self.active = 0
        self.sent = []
        # A command that Ctrl-C interrupts. The device stays busy until wait_idle().
        self.interrupted = None
        self.busy = False
        # A command whose first reply doesn't arrive.
        self.lost = None

    def isOpen(self):
        return True

    def wait_idle(self):
        self.busy = False

    def send_cmd_sync(self, cmd, data=b"", status=0, timeout=3):
        if self.busy:
            raise TimeoutError(f"CMD {cmd} exec timeout")
        self.sent.append((cmd, data))
        if cmd == self.interrupted:
            self.busy = True
            raise KeyboardInterrupt
        if cmd == self.lost:
            self.lost = None
            raise TimeoutError(f"CMD {cmd} exec timeout")
        reply = b""
        if cmd == Command.GET_ACTIVE_SLOT:
            reply = bytes([self.active])
        elif cmd == Command.SET_ACTIVE_SLOT:
            self.active = data[0]
        elif cmd == Command.GET_SLOT_INFO:
            hf = [TagSpecificType.MIFARE_1024] * 8
            hf[0] = hf[2] = TagSpecificType.HF14A_4
            reply = b"".join(struct.pack("!HH", t, 0) for t in hf)
        elif cmd == Command.GET_DEVICE_MODE:
            reply = b"\x01"
        elif cmd == Command.HF14A_4_EMV_SCAN:
            # UID, ATQA, SAK, ATS, then one APDU and its response
            reply = bytes.fromhex("0401020304 0400 20 020278 01 0200a4 02009000")
            return Response(cmd, Status.HF_TAG_OK, reply)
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


def test_ctrl_c_during_scan_switches_back(cli):
    cli.device_com.interrupted = Command.HF14A_4_EMV_SCAN
    with pytest.raises(KeyboardInterrupt):
        cli.exec_cmd("emv scan -s 2")

    assert cli.device_com.writes()[-1] == (Command.SET_ACTIVE_SLOT, b"\x00")


def test_ctrl_c_still_ends_the_cli_if_switching_back_fails(cli):
    cli.device_com.interrupted = Command.HF14A_4_EMV_SCAN
    cli.device_com.wait_idle = lambda: None
    with pytest.raises(KeyboardInterrupt):
        cli.exec_cmd("emv scan -s 2")


@pytest.mark.parametrize("command", ["emv load -f {} -s 2", "emv scan -s 2"])
def test_lost_save_reply_still_saves_after_switching_back(cli, tmp_path, command):
    card = {"UID": "01020304", "ATQA": "0004", "SAK": "20", "ATS": "0278"}
    path = tmp_path / "card.json"
    path.write_text(json.dumps({"Card": {"Contactless": card}}))
    cli.device_com.lost = Command.SLOT_DATA_CONFIG_SAVE
    cli.exec_cmd(command.format(path))

    writes = cli.device_com.writes()
    assert [cmd for cmd, _ in writes].count(Command.SLOT_DATA_CONFIG_SAVE) == 2
    assert writes[-2] == (Command.SET_ACTIVE_SLOT, b"\x00")
    assert writes[-1][0] == Command.SLOT_DATA_CONFIG_SAVE


@pytest.mark.parametrize("end", [{"response": object()}, {"is_timeout": True}])
def test_wait_idle_waits_for_reply_or_timeout(end, capsys):
    com = ChameleonCom()
    com.transport_type = TransportType.SOCKET
    task = {"response": None, "is_timeout": False}
    com.wait_response_map[Command.HF14A_4_EMV_SCAN] = task
    with socket.socket() as com.transport:
        threading.Timer(0.1, task.update, [end]).start()
        start = time.monotonic()
        com.wait_idle()
        assert time.monotonic() - start >= 0.09
    assert capsys.readouterr().out.count("Waiting for the device") == 1
