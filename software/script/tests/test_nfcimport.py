"""Offline regression tests for the Flipper NFC importer restored from #357."""

import argparse
import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import main
from unittest.mock import Mock, call

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_unit import HFMFUNfcImport, hf_mfu  # noqa: E402
from chameleon_cmd import ChameleonCMD  # noqa: E402
from chameleon_enum import SlotNumber, TagSenseType, TagSpecificType  # noqa: E402
from chameleon_utils import UnexpectedResponseError  # noqa: E402


class NfcImportTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name) / "synthetic tag.nfc"
        self.unit = HFMFUNfcImport()
        self.unit.slot_num = SlotNumber.SLOT_8
        self.cmd = Mock(spec=ChameleonCMD)
        self.cmd.mfu_get_emu_pages_count.return_value = 135
        self.unit._device_cmd = self.cmd

    def fixture(
        self,
        device_type="NTAG215",
        uid="04 01 02 03 04 05 06",
        count=135,
        file_version=2,
    ):
        # All payload bytes are generated here, not taken from a physical tag.
        lines = [
            "Filetype: Flipper NFC device",
            f"Version: {file_version}",
            "Device type: NTAG/Ultralight"
            if file_version >= 4
            else f"Device type: {device_type}",
            f"UID: {uid}",
            "ATQA: 00 44" if file_version >= 3 else "ATQA: 44 00",
            "SAK: 00",
        ]
        if file_version >= 4:
            lines.extend(
                ["Data format version: 2", f"NTAG/Ultralight type: {device_type}"]
            )
        lines += [
            "Mifare version: 00 04 04 02 01 00 11 03",
            "Signature: " + " ".join(["00"] * 32),
            "Counter 2: 123",
            "Tearing 2: BD",
            f"Pages total: {count}",
        ]
        if file_version >= 4:
            lines.append(f"Pages read: {count}")
        lines += [f"Page {p}: " + bytes([p % 256] * 4).hex(" ") for p in range(count)]
        self.path.write_text("\n".join(lines), encoding="utf-8")

    def run_import(self, amiibo=False):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.unit.on_exec(argparse.Namespace(file=str(self.path), amiibo=amiibo))
        return output.getvalue()

    def test_command_registered_and_amiibo_flag_parses(self):
        node = next(c for c in hf_mfu.children if c.name == "nfcimport")
        self.assertIs(node.cls, HFMFUNfcImport)
        args = self.unit.args_parser().parse_args(
            ["-s", "8", "-f", str(self.path), "--amiibo"]
        )
        self.assertTrue(args.amiibo)
        self.assertEqual(args.file, str(self.path))

    def test_amiibo_overrides_pwd_and_pack_after_import(self):
        self.fixture()
        self.run_import(amiibo=True)
        writes = self.cmd.mfu_write_emu_page_data.call_args_list
        self.assertEqual(
            writes[-2:],
            [
                call(133, bytes.fromhex("a853ac57")),
                call(134, bytes.fromhex("80800000")),
            ],
        )
        self.cmd.set_slot_tag_type.assert_called_once_with(
            SlotNumber.SLOT_8, TagSpecificType.NTAG_215
        )
        self.cmd.set_slot_enable.assert_called_once_with(
            SlotNumber.SLOT_8, TagSenseType.HF, True
        )

    def test_normal_import_preserves_pages_and_batches(self):
        self.fixture()
        self.run_import()
        writes = self.cmd.mfu_write_emu_page_data.call_args_list
        self.assertEqual([c.args[0] for c in writes], list(range(0, 135, 16)))
        self.assertTrue(all(len(c.args[1]) <= 64 for c in writes))
        actual = b"".join(c.args[1] for c in writes)
        self.assertEqual(actual, b"".join(bytes([p] * 4) for p in range(135)))
        self.cmd.hf14a_set_anti_coll_data.assert_called_once_with(
            bytes.fromhex("04010203040506"), bytes.fromhex("4400"), b"\x00"
        )
        self.cmd.mf0_ntag_set_version_data.assert_called_once_with(
            bytes.fromhex("0004040201001103")
        )
        self.cmd.mf0_ntag_set_signature_data.assert_called_once_with(bytes(32))
        self.cmd.mfu_write_emu_counter_data.assert_called_once_with(0, 123, True)

    def test_amiibo_ignored_for_other_tag_type(self):
        self.fixture(device_type="NTAG213", count=45)
        self.cmd.mfu_get_emu_pages_count.return_value = 45
        self.assertIn("--amiibo flag ignored", self.run_import(amiibo=True))
        self.assertTrue(
            all(c.args[0] < 45 for c in self.cmd.mfu_write_emu_page_data.call_args_list)
        )

    def test_amiibo_ignored_for_wrong_uid_length(self):
        self.fixture(uid="01 02 03 04")
        self.assertIn("UID is not 7 bytes", self.run_import(amiibo=True))
        self.assertEqual(self.cmd.mfu_write_emu_page_data.call_count, 9)

    def test_missing_file_does_not_write_device(self):
        self.assertIn("File not found", self.run_import())
        self.assertEqual(self.cmd.mock_calls, [])

    def test_unsupported_tag_does_not_write_device(self):
        self.fixture(device_type="Unknown tag")
        self.assertIn("Unsupported Flipper device type", self.run_import())
        self.assertEqual(self.cmd.mock_calls, [])

    def test_missing_uid_does_not_write_device(self):
        self.path.write_text("Device type: NTAG215\n", encoding="utf-8")
        self.assertIn("No 'UID'", self.run_import())
        self.assertEqual(self.cmd.mock_calls, [])

    def run_command(self, slot=None):
        # Exercise both hooks: the regular slot helper switches in before_exec.
        self.unit._device_com = Mock()
        self.unit._device_com.isOpen.return_value = True
        self.cmd.get_active_slot.return_value = 0
        argv = ["-f", str(self.path)]
        if slot is not None:
            argv.extend(["-s", str(slot)])
        args = self.unit.args_parser().parse_args(argv)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertTrue(self.unit.before_exec(args))
            try:
                self.unit.on_exec(args)
            finally:
                self.unit.after_exec(args)
        return output.getvalue()

    def test_v4_resolves_subtype_and_imports_pages(self):
        self.fixture(file_version=4)
        self.assertIn("Import complete", self.run_import())
        self.cmd.set_slot_tag_type.assert_called_once_with(
            SlotNumber.SLOT_8, TagSpecificType.NTAG_215
        )
        self.assertEqual(
            self.cmd.hf14a_set_anti_coll_data.call_args.args[1], b"\x44\x00"
        )
        writes = self.cmd.mfu_write_emu_page_data.call_args_list
        self.assertEqual(
            b"".join(c.args[1] for c in writes),
            b"".join(bytes([i]) * 4 for i in range(135)),
        )

    def test_v3_swaps_atqa_without_changing_mifare_version(self):
        self.fixture(file_version=3)
        self.run_import()
        self.assertEqual(
            self.cmd.hf14a_set_anti_coll_data.call_args.args[1], b"\x44\x00"
        )
        self.cmd.mf0_ntag_set_version_data.assert_called_once_with(
            bytes.fromhex("0004040201001103")
        )

    def test_ultralight_and_c_skip_unsupported_metadata(self):
        for name, count in (("Mifare Ultralight", 16), ("Mifare Ultralight C", 48)):
            with self.subTest(name=name):
                self.cmd.reset_mock()
                self.fixture(device_type=name, count=count)
                self.cmd.mfu_get_emu_pages_count.return_value = count
                self.cmd.mf0_ntag_set_version_data.side_effect = (
                    UnexpectedResponseError("Invalid slot type")
                )
                self.cmd.mf0_ntag_set_signature_data.side_effect = (
                    UnexpectedResponseError("Invalid slot type")
                )
                self.assertIn("Import complete", self.run_import())
                self.cmd.mf0_ntag_set_version_data.assert_not_called()
                self.cmd.mf0_ntag_set_signature_data.assert_not_called()
                self.cmd.mfu_write_emu_counter_data.assert_not_called()
                writes = self.cmd.mfu_write_emu_page_data.call_args_list
                self.assertEqual(sum(len(c.args[1]) for c in writes), count * 4)

    def test_enable_hf_before_reactivating_empty_current_slot(self):
        self.fixture()
        self.run_command()
        self.assertEqual(
            self.cmd.method_calls[:5],
            [
                call.get_active_slot(),
                call.set_slot_tag_type(SlotNumber.SLOT_1, TagSpecificType.NTAG_215),
                call.set_slot_data_default(SlotNumber.SLOT_1, TagSpecificType.NTAG_215),
                call.set_slot_enable(SlotNumber.SLOT_1, TagSenseType.HF, True),
                call.set_active_slot(SlotNumber.SLOT_1),
            ],
        )
        self.cmd.set_active_slot.assert_called_once()

    def test_explicit_slot_restored_after_success_or_write_error(self):
        self.fixture()
        for fail in (False, True):
            with self.subTest(fail=fail):
                self.cmd.reset_mock()
                if fail:
                    self.cmd.mfu_write_emu_page_data.side_effect = TimeoutError
                    with self.assertRaises(TimeoutError):
                        self.run_command(slot=8)
                else:
                    self.assertIn("Import complete", self.run_command(slot=8))
                self.assertEqual(
                    self.cmd.set_active_slot.call_args_list,
                    [
                        call(SlotNumber.SLOT_8),
                        call(SlotNumber.SLOT_8),
                        call(SlotNumber.SLOT_1),
                    ],
                )
                self.assertEqual(
                    self.cmd.method_calls[-1], call.set_active_slot(SlotNumber.SLOT_1)
                )

    def test_invalid_file_never_switches_or_changes_slot(self):
        self.fixture(file_version=4)
        content = self.path.read_text(encoding="utf-8")
        cases = [
            ("Version: 4", "Version: xx"),
            ("Data format version: 2", "Data format version: xxx"),
            ("Device type: NTAG/Ultralight", "Device type: NTAG216"),
            ("Counter 2: 123", "Counter 2: 123\nCounter 02: 456"),
            ("Tearing 2: BD", "Tearing 2: BD\nTearing 02: 00"),
            ("Pages read: 135", "Pages read: 0"),
            ("NTAG/Ultralight type: NTAG215", ""),
            ("UID: 04 01 02 03 04 05 06", "UID: 04 01 02"),
            ("ATQA: 00 44", "ATQA: 00"),
            ("SAK: 00", "SAK: 00 01"),
            ("SAK: 00", "SAK: gg"),
            ("Signature: 00", "Signature: ZZ"),
            ("Mifare version: 00", "Mifare version:"),
            ("Page 20: 14 14 14 14", "Page 20: 14 14 14"),
            ("Page 20: 14 14 14 14", ""),
            ("Page 20:", "Page 19:"),
            ("Page 20:", "Page 135:"),
            ("Pages total: 135", "Pages total: 134"),
            ("Pages total: 135", "Pages total: bad"),
            ("Counter 2: 123", "Counter 2: -1"),
            ("Counter 2: 123", "Counter 2: 16777216"),
            ("Pages read: 135", "Pages read: 136"),
            ("Tearing 2: BD", "Tearing 2: xy"),
        ]
        for old, new in cases:
            with self.subTest(old=old, new=new):
                self.cmd.reset_mock()
                self.assertIn(old, content)
                self.path.write_text(content.replace(old, new), encoding="utf-8")
                self.assertIn("Invalid .nfc file", self.run_command(slot=8))
                self.assertEqual(self.cmd.method_calls, [call.get_active_slot()])

    def test_empty_dump_is_rejected(self):
        self.fixture(count=0)
        self.assertIn("Invalid .nfc file", self.run_import())
        self.assertEqual(self.cmd.mock_calls, [])

    def test_i2c_names_and_capacity(self):
        for name, count in (
            ("NTAG I2C 1K", 231),
            ("NTAGI2C1K", 231),
            ("NTAG I2C 2K", 485),
            ("NTAG I2C Plus 1K", 236),
            ("NTAG I2C Plus 2K", 492),
        ):
            with self.subTest(name=name):
                self.cmd.reset_mock()
                self.fixture(device_type=name, count=count, file_version=4)
                self.cmd.mfu_get_emu_pages_count.return_value = 231
                output = self.run_import()
                if count > 231:
                    self.assertIn(f"Cannot import {count} pages", output)
                    self.assertEqual(self.cmd.mock_calls, [])
                else:
                    self.assertIn("Import complete", output)
                    self.cmd.set_slot_tag_type.assert_called_once_with(
                        SlotNumber.SLOT_8, TagSpecificType.NTAG_216
                    )

    def test_other_slot_selected_before_shared_buffer_is_loaded(self):
        self.fixture(file_version=4)
        self.run_command(slot=8)
        self.assertEqual(
            self.cmd.method_calls[:6],
            [
                call.get_active_slot(),
                call.set_active_slot(SlotNumber.SLOT_8),
                call.set_slot_tag_type(SlotNumber.SLOT_8, TagSpecificType.NTAG_215),
                call.set_slot_data_default(SlotNumber.SLOT_8, TagSpecificType.NTAG_215),
                call.set_slot_enable(SlotNumber.SLOT_8, TagSenseType.HF, True),
                call.set_active_slot(SlotNumber.SLOT_8),
            ],
        )

    def test_restore_previous_slot_if_setup_fails(self):
        self.fixture()
        self.cmd.set_slot_data_default.side_effect = UnexpectedResponseError(
            "setup failed"
        )
        with self.assertRaises(UnexpectedResponseError):
            self.run_command(slot=8)
        self.assertEqual(
            self.cmd.set_active_slot.call_args_list,
            [call(SlotNumber.SLOT_8), call(SlotNumber.SLOT_1)],
        )
        self.cmd.hf14a_set_anti_coll_data.assert_not_called()
        self.cmd.mfu_write_emu_page_data.assert_not_called()

    def test_ntag203_mapping_does_not_enable_amiibo(self):
        self.fixture(device_type="NTAG203", count=42, file_version=4)
        self.assertIn("--amiibo flag ignored", self.run_import(amiibo=True))
        self.assertEqual(
            [c.args[0] for c in self.cmd.mfu_write_emu_page_data.call_args_list],
            [0, 16, 32],
        )

    def test_smaller_device_capacity_stops_before_payload_writes(self):
        self.fixture()
        self.cmd.mfu_get_emu_pages_count.return_value = 45
        output = self.run_command(slot=8)
        self.assertIn("Import stopped", output)
        self.assertNotIn("Import complete", output)
        self.cmd.hf14a_set_anti_coll_data.assert_not_called()
        self.cmd.mfu_write_emu_page_data.assert_not_called()
        self.assertEqual(
            self.cmd.method_calls[-1], call.set_active_slot(SlotNumber.SLOT_1)
        )

    def test_complete_page_list_with_partial_read_warns(self):
        self.fixture(file_version=4)
        content = self.path.read_text(encoding="utf-8")
        self.path.write_text(
            content.replace("Pages read: 135", "Pages read: 133"), encoding="utf-8"
        )
        self.assertIn("Flipper read only 133/135", self.run_import())
        self.assertEqual(self.cmd.mfu_write_emu_page_data.call_count, 9)

    def test_empty_capacity_response_stops_and_restores_slot(self):
        self.fixture()
        self.cmd.mfu_get_emu_pages_count.side_effect = IndexError("empty payload")
        output = self.run_command(slot=8)
        self.assertIn("Could not read slot capacity", output)
        self.assertNotIn("Import complete", output)
        self.cmd.hf14a_set_anti_coll_data.assert_not_called()
        self.cmd.mfu_write_emu_page_data.assert_not_called()
        self.assertEqual(
            self.cmd.method_calls[-1], call.set_active_slot(SlotNumber.SLOT_1)
        )

    def test_short_dump_still_needs_full_capacity_for_amiibo(self):
        self.fixture(count=133, file_version=4)
        self.cmd.mfu_get_emu_pages_count.return_value = 133
        self.assertIn("Import stopped", self.run_import(amiibo=True))
        self.cmd.mfu_write_emu_page_data.assert_not_called()


if __name__ == "__main__":
    main()
