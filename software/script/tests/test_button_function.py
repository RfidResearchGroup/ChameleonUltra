#!/usr/bin/env python3

import argparse
import sys
from pathlib import Path
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_unit import HWButtonSettingsGet  # noqa: E402
from chameleon_enum import ButtonPressFunction, ButtonType  # noqa: E402


def make_unit():
    unit = HWButtonSettingsGet()
    unit._device_cmd = Mock()
    return unit


def parse(unit, *args) -> argparse.Namespace:
    return unit.args_parser().parse_args(list(args))


def test_slot_functions_match_firmware_values():
    # Firmware: 8 selects slot 1, ... 15 selects slot 8 (4-bit field)
    for slot in range(1, 9):
        function = ButtonPressFunction[f"SLOT{slot}"]
        assert function == 7 + slot
        assert str(function) == f"Always select slot {slot}"


def test_set_button_to_fixed_slot():
    unit = make_unit()
    unit.on_exec(parse(unit, "-a", "-f", "SLOT1"))
    unit.cmd.set_button_press_config.assert_called_once_with(ButtonType.A, 8)
    unit.cmd.set_long_button_press_config.assert_not_called()


def test_show_fixed_slot(capsys):
    unit = make_unit()
    unit.cmd.get_button_press_config.return_value = 8
    unit.on_exec(parse(unit, "-a", "-s"))
    assert "Always select slot 1" in capsys.readouterr().out
