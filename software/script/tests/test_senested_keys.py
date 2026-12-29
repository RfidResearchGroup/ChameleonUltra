#!/usr/bin/env python3
"""The key checks of hf mf senested, with stubbed recovery tools and a made-up card."""

import os
import sys
import tempfile
import unittest
from typing import Any, cast
from unittest import mock

sys.path.append(os.path.join(os.path.dirname(__file__), ".."))

import chameleon_cli_unit as cli  # noqa: E402

KEY_A = bytes.fromhex("a1b2c3d4e5f6")
KEY_B = bytes.fromhex("0f1e2d3c4b5a")
WRONG = [bytes([9, 9, 9, 9, i >> 8, i & 0xFF]) for i in range(300)]
MAX_KEYS = 83


class FakeCard:
    """Knows its keys for the sector under attack only."""

    def __init__(self, sector, key_a, same_nonce):
        self.sector = sector
        self.same_nonce = same_nonce
        self.keys = {0x60: key_a, 0x61: KEY_B}
        self.checked = []

    def mf1_static_encrypted_nested_acquire(self, key, sectors, start):
        nonce = {"nt": 0x01200145, "nt_enc": 0x12345678, "parity": "0000"}
        other = nonce if self.same_nonce else dict(nonce, nt=0x81200145)
        return {
            "uid": 0xDEADBEEF,
            "nts": {"a": [nonce] * sectors, "b": [other] * sectors},
        }

    def mf1_check_keys_on_block(self, block, key_type, keys):
        if not 1 <= len(keys) <= MAX_KEYS:
            raise ValueError("Invalid len(keys)")
        self.checked.append((block, key_type, list(keys)))
        key = self.keys[key_type]
        sector = block // 4 if block < 128 else 32 + (block - 128) // 16
        return key if sector == self.sector and key in keys else None


class TestSenestedKeys(unittest.TestCase):
    def recover(self, sector, candidates, key_a=KEY_A, same_nonce=False):
        """Run senested on one sector. candidates are the fast path's keys for key A."""
        card = FakeCard(sector, key_a, same_nonce)
        unit = cli.HFMFStaticEncryptedNested.__new__(cli.HFMFStaticEncryptedNested)
        unit._device_cmd = cast(Any, card)

        def execute_tool(name, args):
            if name == "staticnested_1nt":
                # Lists both keys, as the tool does when the two share a nonce
                path = os.path.join(folder, f"keys_{args[0]}_{args[1]}_{args[2]}.dic")
                with open(path, "w") as file:
                    file.write(KEY_B.hex() + "\n" + KEY_A.hex() + "\n")
            if name == "staticnested_2x1nt_rf08s":
                for dic, key in zip(args, (KEY_A, KEY_B)):
                    path = os.path.join(folder, dic.replace(".dic", "_filtered.dic"))
                    with open(path, "w") as file:
                        file.write(key.hex() + "\n")
            if name == "staticnested_2x1nt_rf08s_1key":
                return "".join(key.hex() + "\n" for key in candidates)
            return ""

        with (
            tempfile.TemporaryDirectory() as folder,
            mock.patch.object(cli, "execute_tool", execute_tool),
            mock.patch.object(tempfile, "gettempdir", lambda: folder),
        ):
            keys = unit.senested("A396EFA4E24F", sector, sector + 1)
        return keys, card

    def test_fast_path_checks_only_the_tools_keys(self):
        keys, card = self.recover(0, [KEY_A])
        self.assertEqual(keys["A"], {0: KEY_A.hex()})
        self.assertEqual([k for _, t, k in card.checked if t == 0x60], [[KEY_A]])

    def test_fast_path_with_more_keys_than_one_command_takes(self):
        for candidates in ([*WRONG, KEY_A], [KEY_A, *WRONG]):
            with self.subTest(first=candidates[0].hex()):
                keys, card = self.recover(0, candidates)
                self.assertEqual(keys["A"], {0: KEY_A.hex()})
                self.assertEqual(keys["B"], {0: KEY_B.hex()})
                self.assertNotIn([KEY_A], [k for _, t, k in card.checked if t == 0x60])

    def test_fast_path_without_keys_falls_back(self):
        keys, card = self.recover(0, [])
        self.assertEqual(keys["A"], {0: KEY_A.hex()})
        self.assertEqual([k for _, t, k in card.checked if t == 0x60], [[KEY_A]])

    def test_trailer_of_each_sector(self):
        for sector, trailer in ((0, 3), (31, 127), (32, 143), (33, 159), (39, 255)):
            for candidates, key_a, same_nonce in (
                ([KEY_A], KEY_A, False),
                ([], KEY_A, False),
                ([], KEY_B, True),
                ([], KEY_A, True),
            ):
                with self.subTest(
                    sector=sector,
                    fast_path=bool(candidates),
                    same_key=key_a == KEY_B,
                    same_nonce=same_nonce,
                ):
                    keys, card = self.recover(sector, candidates, key_a, same_nonce)
                    self.assertEqual({b for b, _, _ in card.checked}, {trailer})
                    self.assertEqual(keys["A"], {sector: key_a.hex()})
                    self.assertEqual(keys["B"], {sector: KEY_B.hex()})


if __name__ == "__main__":
    unittest.main()
