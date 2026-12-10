#!/usr/bin/env python3

import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPT_DIR))

import chameleon_cmd  # noqa: E402
from chameleon_com import ChameleonCom, Response  # noqa: E402
from chameleon_enum import Command, Status  # noqa: E402

SETTINGS_13 = (
    bytes([chameleon_cmd.CURRENT_VERSION_SETTINGS, 0, 1, 2, 3, 4, 1]) + b"123456"
)


class FakeDevice(ChameleonCom):
    def __init__(self, reply: bytes):
        super().__init__()
        self.reply = reply

    def send_cmd_sync(self, cmd, data=None, status=0, timeout=3) -> Response:
        assert cmd == Command.GET_DEVICE_SETTINGS
        return Response(cmd, Status.SUCCESS, self.reply)


def get_settings(data):
    return chameleon_cmd.ChameleonCMD(FakeDevice(data)).get_device_settings()


def test_reply_with_wake_timeout():
    settings = get_settings(SETTINGS_13 + bytes([8]))

    assert settings["btn_long_press_B"] == 4
    assert settings["ble_pairing_key"] == b"123456"
    assert settings["sleep_timeout"] == 8


def test_reply_from_v2_3_0_firmware():
    settings = get_settings(SETTINGS_13)

    assert settings["ble_pairing_key"] == b"123456"
    assert settings["sleep_timeout"] is None
