"""Offline tests for MIFARE Classic dumps, with and without the MF1_READ_SECTOR command."""

import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_unit import HFMFAutopwn, HFMFDump  # noqa: E402
from chameleon_com import ChameleonCom, Response  # noqa: E402
from chameleon_enum import Command, MfcKeyType, Status  # noqa: E402

A, B = MfcKeyType.A, MfcKeyType.B
KEY_A = bytes.fromhex("A0A1A2A3A4A5")
KEY_B = bytes.fromhex("B0B1B2B3B4B5")
WRONG = bytes.fromhex("010203040506")
OLD_FIRMWARE = [Command.MF1_READ_ONE_BLOCK, Command.MF1_CHECK_KEYS_OF_SECTORS]
NEW_FIRMWARE = OLD_FIRMWARE + [Command.MF1_READ_SECTOR]
# access bits C1C2C3 of a data block, and the keys that can read it
READERS = {0b000: (A, B), 0b011: (B,), 0b111: ()}


def layout(sector: int) -> tuple[int, int]:
    return (sector * 4, 4) if sector < 32 else (sector * 16 - 384, 16)


class FakeCard(ChameleonCom):
    """A Chameleon with a genuine card on it: a readable key B can't read any block."""

    def __init__(self, sectors: int, commands: list[Command]):
        super().__init__()
        self.commands = commands
        self.calls: list[int] = []
        self.sectors = sectors
        self.access: dict[int, int] = {}  # block -> C1C2C3
        self.key_b_readable: set[int] = set()
        first, count = layout(sectors - 1)
        self.memory = [bytes([b, 0xD0] * 8) for b in range(first + count)]
        for s in range(sectors):
            first, count = layout(s)
            self.memory[first + count - 1] = KEY_A + b"\x7f\x07\x88\x69" + KEY_B

    def isOpen(self) -> bool:
        return True

    def trailer(self, sector: int) -> bytes:
        return self.memory[sum(layout(sector)) - 1]

    def auth(self, sector: int, key_type: int, key: bytes) -> bool:
        if sector >= self.sectors:
            return False
        trailer = self.trailer(sector)
        return key == (trailer[:6] if key_type == A else trailer[10:])

    def read(self, sector: int, block: int, key_type: int):
        if key_type == B and sector in self.key_b_readable:
            return None
        if block == sum(layout(sector)) - 1:
            data = self.memory[block]
            key_b = data[10:] if sector in self.key_b_readable else bytes(6)
            return bytes(6) + data[6:10] + key_b
        readable = key_type in READERS[self.access.get(block, 0)]
        return self.memory[block] if readable else None

    def send_cmd_sync(self, cmd, data=b"", status=0, timeout=3) -> Response:
        assert cmd in self.commands and data is not None
        self.calls.append(cmd)
        if cmd == Command.MF1_CHECK_KEYS_OF_SECTORS:
            return self.check_keys(cmd, data)
        key_type, index, key = data[0], data[1], data[2:]
        if cmd == Command.MF1_READ_ONE_BLOCK:
            sector = index // 4 if index < 128 else index // 16 + 24
            blocks = [index]
        else:
            sector = index
            first, count = layout(sector)
            blocks = list(range(first, first + count))
        if not self.auth(sector, key_type, key):
            return Response(cmd, Status.MF_ERR_AUTH)
        read = [self.read(sector, block, key_type) for block in blocks]
        if cmd == Command.MF1_READ_ONE_BLOCK:
            if read[0] is None:
                return Response(cmd, Status.HF_ERR_STAT)
            return Response(cmd, Status.HF_TAG_OK, read[0])
        out = b"".join(
            bytes([Status.HF_ERR_STAT]) + bytes(16)
            if block is None
            else bytes([Status.HF_TAG_OK]) + block
            for block in read
        )
        return Response(cmd, Status.HF_TAG_OK, out)

    def check_keys(self, cmd: int, data: bytes) -> Response:
        """Like mf1_toolbox_check_keys_of_sectors, which takes a readable key B as found."""
        skip = int.from_bytes(data[:10], "big")
        keys = [data[i : i + 6] for i in range(10, len(data), 6)]
        found, out = 0, [bytes(6)] * 80
        for i in range(80):
            sector, key_type = i // 2, (A, B)[i % 2]
            bit = 1 << (79 - i)
            for key in [] if (skip | found) & bit else keys:
                if self.auth(sector, key_type, key):
                    found |= bit
                    out[i] = key
                    if key_type == A and sector in self.key_b_readable:
                        found |= bit >> 1
                        out[i + 1] = self.trailer(sector)[10:]
                    break
        return Response(
            cmd, Status.HF_TAG_OK, found.to_bytes(10, "big") + b"".join(out)
        )


class TestReadSector(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)

    def dump(self, card: FakeCard, keys: list[bytes], suffix: str = "bin") -> bytes:
        dic, out = self.temp / "keys.dic", self.temp / f"dump.{suffix}"
        dic.write_text("".join(key.hex() + "\n" for key in keys))
        unit = HFMFDump()
        unit.device_com = card
        args = unit.args_parser().parse_args(["-f", str(out), "-d", str(dic)])
        with args.dump_file, args.dic:
            unit.on_exec(args)
        return out.read_bytes()

    def autopwn_dump(self, card: FakeCard, keys: dict[int, bytes]) -> tuple[bytes, str]:
        unit = HFMFAutopwn()
        unit.device_com = card
        output = io.StringIO()
        answers = ["y", str(self.temp / "autopwn")]
        with patch("builtins.input", side_effect=answers):
            with contextlib.redirect_stdout(output):
                unit.dump_card_to_file(keys, card.sectors)
        return (self.temp / "autopwn.bin").read_bytes(), output.getvalue()

    def test_dump_fills_known_keys_into_trailers(self):
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            card = FakeCard(16, firmware)
            image = b"".join(card.memory)
            with self.subTest(new=firmware is NEW_FIRMWARE):
                # 25 wrong keys: the right ones are in the second request
                keys = [bytes([i] * 6) for i in range(25)] + [KEY_A, KEY_B]
                self.assertEqual(self.dump(card, keys), image)
                self.assertEqual(self.dump(card, keys, "eml"), image.hex().encode())
                # without key B its place in the trailer stays zero, as the card sends it
                blank = b"".join(
                    b[:10] + bytes(6) if i % 4 == 3 else b
                    for i, b in enumerate(card.memory)
                )
                self.assertEqual(self.dump(card, [KEY_A]), blank)

    def test_dump_uses_key_b_where_key_a_cannot_read(self):
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            card = FakeCard(16, firmware)
            card.access = {8: 0b011}
            image = bytearray(b"".join(card.memory))
            image[11 * 16 : 11 * 16 + 6] = bytes(6)  # key A counts as unknown here
            with self.subTest(new=firmware is NEW_FIRMWARE):
                self.assertEqual(self.dump(card, [KEY_A, KEY_B]), image)

    def test_dump_stops_on_missing_key_and_unreadable_block(self):
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            card = FakeCard(16, firmware)
            card.access = {21: 0b111}
            with self.subTest(new=firmware is NEW_FIRMWARE):
                with self.assertRaisesRegex(Exception, "No key found for sector 0"):
                    self.dump(card, [WRONG])
                with self.assertRaisesRegex(Exception, "Block 21 could not be read"):
                    self.dump(card, [KEY_A, KEY_B])

    def test_autopwn_dump_merges_keys_and_reports_unreadable_blocks(self):
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            card = FakeCard(40, firmware)
            card.access = {5: 0b011, 130: 0b111, 200: 0b011}
            keys = {i: (KEY_A, KEY_B)[i % 2] for i in range(80)}
            keys[3] = WRONG  # sector 1 is left with key A, which can't read block 5
            del keys[78], keys[79]  # sector 39 has no key
            expected = [
                bytes(16) if b in (5, 130) or b >= 240 else data
                for b, data in enumerate(card.memory)
            ]
            for s in range(39):  # the card hides both keys
                expected[sum(layout(s)) - 1] = bytes(6) + b"\x7f\x07\x88\x69" + bytes(6)
            with self.subTest(new=firmware is NEW_FIRMWARE):
                dump, output = self.autopwn_dump(card, keys)
                self.assertEqual(dump, b"".join(expected))
                for block in (5, 130, 240, 255):
                    self.assertIn(f"Block {block} unreadable", output)
                self.assertEqual(output.count("unreadable"), 18)

    def test_new_firmware_needs_one_command_per_sector(self):
        card = FakeCard(16, NEW_FIRMWARE)
        self.dump(card, [KEY_A, KEY_B])
        self.assertEqual(
            card.calls,
            [Command.MF1_CHECK_KEYS_OF_SECTORS] + [Command.MF1_READ_SECTOR] * 16,
        )


if __name__ == "__main__":
    unittest.main()
