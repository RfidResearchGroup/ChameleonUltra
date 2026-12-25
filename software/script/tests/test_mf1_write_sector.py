"""Offline tests for hf mf clone, with and without the MF1_WRITE_SECTOR command."""

import re
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_unit import HFMFClone  # noqa: E402
from chameleon_com import Response  # noqa: E402
from chameleon_enum import Command, MfcKeyType, Status  # noqa: E402
from chameleon_utils import UnexpectedResponseError  # noqa: E402
from tests.test_mf1_read_sector import KEY_A, KEY_B, FakeCard, layout  # noqa: E402

A, B = MfcKeyType.A, MfcKeyType.B
OLD_FIRMWARE = [Command.MF1_READ_ONE_BLOCK, Command.MF1_WRITE_ONE_BLOCK]
NEW_FIRMWARE = OLD_FIRMWARE + [Command.MF1_WRITE_SECTOR]
# a dump with new keys and access bits, and a user byte that has to survive in the trailer
NEW_TRAILER = bytes.fromhex("111111111111" + "787788" + "42" + "222222222222")
DUMP = b"".join(NEW_TRAILER if b % 4 == 3 else bytes([b, 0x5A] * 8) for b in range(64))


class WritableCard(FakeCard):
    """Key A and key B can write each block unless `writers` says otherwise."""

    def __init__(self, commands: list[Command]):
        super().__init__(16, commands)
        self.writers: dict[int, tuple[MfcKeyType, ...]] = {}
        self.written: list[tuple[int, int]] = []  # block and key type, in order

    def write(self, block: int, key_type: int, data: bytes) -> int:
        sector = block // 4
        if key_type == B and sector in self.key_b_readable:
            return Status.HF_ERR_STAT
        if key_type not in self.writers.get(block, (A, B)):
            return Status.HF_ERR_STAT
        self.memory[block] = data
        self.written.append((block, key_type))
        return Status.HF_TAG_OK

    def send_cmd_sync(self, cmd, data=b"", status=0, timeout=3) -> Response:
        if cmd == Command.MF1_WRITE_ONE_BLOCK:
            self.calls.append(cmd)
            key_type, block, key, block_data = struct.unpack("!BB6s16s", data)
            if not self.auth(block // 4, key_type, key):
                return Response(cmd, Status.MF_ERR_AUTH)
            return Response(cmd, self.write(block, key_type, block_data))
        if cmd != Command.MF1_WRITE_SECTOR:
            return super().send_cmd_sync(cmd, data, status, timeout)

        self.calls.append(cmd)
        key_type, sector, key, mask, stop, *blocks = struct.unpack(
            "!BB6sH?16s16s16s16s", data
        )
        assert stop and 0 < mask < 16
        if not self.auth(sector, key_type, key):
            return Response(cmd, Status.MF_ERR_AUTH)
        out = bytearray(b"\xff" * 4)
        for i in range(4):
            if mask >> i & 1:
                out[i] = self.write(layout(sector)[0] + i, key_type, blocks[i])
                if out[i] != Status.HF_TAG_OK:
                    break
        return Response(cmd, Status.HF_TAG_OK, bytes(out))


class TestClone(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)

    def clone(self, card: WritableCard, keys: list[bytes], *options: str):
        dic, dump = self.temp / "keys.dic", self.temp / "dump.bin"
        dic.write_text("".join(key.hex() + "\n" for key in keys))
        dump.write_bytes(DUMP)
        unit = HFMFClone()
        unit.device_com = card
        args = unit.args_parser().parse_args(
            ["-f", str(dump), "-d", str(dic), *options]
        )
        with args.dump_file, args.dic:
            unit.on_exec(args)

    def test_trailer_access_bits(self):
        generic = NEW_TRAILER[:6] + bytes.fromhex("ff0780") + NEW_TRAILER[9:]
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            for options, trailer in (((), generic), (("-a", "1"), NEW_TRAILER)):
                card = WritableCard(firmware)
                with self.subTest(new=firmware is NEW_FIRMWARE, options=options):
                    self.clone(card, [KEY_A, KEY_B], *options)
                    expected = DUMP.replace(NEW_TRAILER, trailer)
                    self.assertEqual(b"".join(card.memory), expected)

    def test_key_a_writes_only_what_key_b_cannot(self):
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            card = WritableCard(firmware)
            card.writers = {1: (A,), 3: (A,), 4: (A,), 5: (A,)}
            with self.subTest(new=firmware is NEW_FIRMWARE):
                self.clone(card, [KEY_A, KEY_B])
                expected = [(b, A if b in card.writers else B) for b in range(64)]
                self.assertEqual(card.written, expected)

    def test_stops_at_the_first_block_no_key_can_write(self):
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            for block in (0, 5, 7):  # block 0 of a normal card, a data block, a trailer
                card = WritableCard(firmware)
                card.writers = {block: ()}
                with self.subTest(new=firmware is NEW_FIRMWARE, block=block):
                    with self.assertRaisesRegex(
                        UnexpectedResponseError, re.escape(str(Status.HF_ERR_STAT))
                    ):
                        self.clone(card, [KEY_A, KEY_B])
                    self.assertEqual(card.written, [(b, B) for b in range(block)])

    def test_missing_key_b_writes_nothing(self):
        # a readable key B authenticates but can't read, so it is not found
        for firmware in (OLD_FIRMWARE, NEW_FIRMWARE):
            card = WritableCard(firmware)
            card.key_b_readable = {0}
            with self.subTest(new=firmware is NEW_FIRMWARE):
                with self.assertRaises(struct.error):
                    self.clone(card, [KEY_A, KEY_B])
                self.assertEqual(card.written, [])

    def test_new_firmware_needs_one_write_command_per_sector(self):
        card = WritableCard(NEW_FIRMWARE)
        self.clone(card, [KEY_A, KEY_B])
        writes = [cmd for cmd in card.calls if cmd != Command.MF1_READ_ONE_BLOCK]
        self.assertEqual(writes, [Command.MF1_WRITE_SECTOR] * 16)


if __name__ == "__main__":
    unittest.main()
