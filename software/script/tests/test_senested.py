#!/usr/bin/env python3
"""hf mf senested's key recovery, with a made-up card and the helper tools stubbed."""

import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.append(os.path.join(os.path.dirname(__file__), ".."))

import chameleon_cli_unit as cli  # noqa: E402
from chameleon_cmd import ChameleonCMD  # noqa: E402
from chameleon_com import ChameleonCom, Response  # noqa: E402
from chameleon_enum import Command, Status  # noqa: E402

UID = 0x0A2B3C4D  # first hex digit 0
SECTORS = [
    ("a1b2c3d4e5f6", "0f1e2d3c4b5a"),
    ("c0ffee123456", "c0ffee123456"),  # key A equals key B
    ("112233445566", "665544332211"),
]
DECOY = "deadbeef0000"


def nonce(sector, key_type):
    # Equal keys give equal nonces on the card. The value only has to be unique per key.
    # nt_enc picks the key: the real tool's dictionary depends on it.
    nt = int(SECTORS[sector][key_type][:8], 16)
    return {"nt": nt, "nt_enc": key_type, "parity": "0000"}


class FakeCmd(ChameleonCMD):
    def __init__(self):
        pass

    def mf1_static_encrypted_nested_acquire(
        self, backdoor_key, sector_count, starting_sector
    ):
        return {
            "uid": UID,
            "nts": {
                "a": [nonce(s, 0) for s in range(sector_count)],
                "b": [nonce(s, 1) for s in range(sector_count)],
            },
        }

    def mf1_check_keys_on_block(self, block, key_type, keys):
        want = bytes.fromhex(SECTORS[block // 4][0 if key_type == 0x60 else 1])
        return want if want in keys else None


def fake_tool(fail_sector=None):
    """Writes and reads the helpers' files the way the real tools do."""

    def run(name, args):
        tmp = tempfile.gettempdir()
        if name == "staticnested_1nt":
            uid, sector, nt = int(args[0], 16), int(args[1]), args[2]
            keys = [DECOY, SECTORS[sector][int(args[3], 16)]]
            with open(
                os.path.join(tmp, f"keys_{uid:08x}_{sector:02}_{nt}.dic"), "w"
            ) as f:
                f.write("\n".join(keys) + "\n")
            return ""
        if name == "staticnested_2x1nt_rf08s":
            if args[0] == args[1]:
                raise Exception(
                    "Failed to execute tool: Error: Files must belong to different nonces.\n"
                )
            if int(args[0].split("_")[2]) == fail_sector:
                raise Exception("Failed to execute tool: made-up failure\n")
            for dic in args:
                with open(os.path.join(tmp, dic)) as src:
                    keys = src.read()
                with open(
                    os.path.join(tmp, dic.replace(".dic", "_filtered.dic")), "w"
                ) as dst:
                    dst.write(keys)
            return ""
        if name == "staticnested_2x1nt_rf08s_1key":
            sector = int(args[2].split("_")[2])
            return SECTORS[sector][0] + "\n"
        raise AssertionError(name)

    return run


class TestSenested(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        patcher = mock.patch.object(tempfile, "tempdir", self.tmp.name)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.addCleanup(self.tmp.cleanup)
        self.unit = cli.HFMFStaticEncryptedNested.__new__(cli.HFMFStaticEncryptedNested)
        self.unit._device_cmd = FakeCmd()

    def run_senested(self, cmd=None, fail_sector=None):
        if cmd is not None:
            self.unit._device_cmd = cmd
        with mock.patch.object(cli, "execute_tool", fake_tool(fail_sector)):
            return self.unit.senested("A396EFA4E24F", 0, len(SECTORS))

    def test_recovers_every_sector(self):
        key_map = self.run_senested()
        self.assertEqual(key_map["A"], {s: SECTORS[s][0] for s in range(3)})
        self.assertEqual(key_map["B"], {s: SECTORS[s][1] for s in range(3)})

    def test_keeps_other_sectors_when_one_fails(self):
        key_map = self.run_senested(fail_sector=0)
        self.assertEqual(sorted(key_map["A"]), [1, 2])
        self.assertEqual(sorted(key_map["B"]), [1, 2])

    def test_different_keys_with_one_nonce(self):
        # Both keys start with the same 8 digits, so the stub gives them one nonce.
        # Key B's dictionary then overwrites key A's, as with the real tool.
        sectors = SECTORS[:1] + [("c0ffee12aaaa", "c0ffee12bbbb")]
        with mock.patch(f"{__name__}.SECTORS", sectors):
            key_map = self.run_senested()
        self.assertEqual(key_map["A"][1], "c0ffee12aaaa")
        self.assertEqual(key_map["B"][1], "c0ffee12bbbb")

    def test_key_a_not_found_when_nonces_are_equal(self):
        check = FakeCmd.mf1_check_keys_on_block

        def refuse_key_a(self, block, key_type, keys):
            if block // 4 == 1 and key_type == 0x60:
                return None
            return check(self, block, key_type, keys)

        with mock.patch.object(FakeCmd, "mf1_check_keys_on_block", refuse_key_a):
            key_map = self.run_senested()
        self.assertNotIn(1, key_map["A"])
        self.assertEqual(key_map["B"][1], SECTORS[1][1])

    def test_asks_from_sector_0_when_starting_later(self):
        reply = FakeCmd().mf1_static_encrypted_nested_acquire(b"", 3, 0)
        with (
            mock.patch.object(
                FakeCmd, "mf1_static_encrypted_nested_acquire", return_value=reply
            ) as acquire,
            mock.patch.object(cli, "execute_tool", fake_tool()),
        ):
            key_map = self.unit.senested("A396EFA4E24F", 2, 3)
        acquire.assert_called_once_with(bytes.fromhex("A396EFA4E24F"), 3, 0)
        self.assertEqual(key_map, {"A": {2: SECTORS[2][0]}, "B": {2: SECTORS[2][1]}})

    def run_command(self, *argv):
        """Returns the first sector and the end that on_exec() asks senested() for."""
        empty = {"A": {}, "B": {}}
        with mock.patch.object(self.unit, "senested", return_value=empty) as senested:
            self.unit.on_exec(self.unit.args_parser().parse_args(argv))
        return senested.call_args.args[1:]

    def test_sector_range(self):
        self.assertEqual(self.run_command(), (0, 16))
        self.assertEqual(self.run_command("--starting-sector", "4"), (4, 16))
        self.assertEqual(
            self.run_command("--starting-sector", "20", "--sectors", "3"), (20, 23)
        )
        with self.assertRaises(cli.ArgsParserError):
            self.run_command("--starting-sector", "16")

    def test_no_nonces(self):
        with mock.patch.object(
            FakeCmd, "mf1_static_encrypted_nested_acquire", return_value=None
        ):
            self.assertEqual(self.run_senested(), {"A": {}, "B": {}})

    def test_autopwn_keeps_keys_if_card_refuses_backdoor_key(self):
        device = mock.Mock(spec=ChameleonCom)
        device.send_cmd_sync.return_value = Response(
            Command.MF1_ENC_NESTED_ACQUIRE, Status.MF_ERR_AUTH, bytes(4)
        )
        unit = cli.HFMFAutopwn.__new__(cli.HFMFAutopwn)
        unit._device_cmd = ChameleonCMD(device)
        known = {0: bytes.fromhex(SECTORS[0][0])}
        with mock.patch("builtins.input", return_value="y"):
            self.assertEqual(unit.run_senested(dict(known), len(SECTORS)), known)

    def test_autopwn_keeps_keys_if_the_device_stops_answering(self):
        calls = []

        def acquire(self, backdoor_key, sector_count, starting_sector):
            calls.append(sector_count)
            if len(calls) == 2:
                raise TimeoutError("made-up timeout")
            nts = {
                t: [nonce(s, k) for s in range(sector_count)]
                for k, t in enumerate("ab")
            }
            return {"uid": UID, "nts": nts}

        unit = cli.HFMFAutopwn.__new__(cli.HFMFAutopwn)
        unit._device_cmd = FakeCmd()
        with (
            mock.patch.object(FakeCmd, "mf1_static_encrypted_nested_acquire", acquire),
            mock.patch.object(
                FakeCmd,
                "mf1_check_keys_of_sectors",
                return_value={"sectorKeys": {}},
            ),
            mock.patch.object(cli, "execute_tool", fake_tool()),
            mock.patch("builtins.input", return_value="y"),
        ):
            found = unit.run_senested({}, len(SECTORS))
        self.assertEqual(
            {k: v.hex() for k, v in found.items()}, dict(enumerate(SECTORS[0]))
        )

    def test_key_table_with_missing_keys(self):
        with mock.patch("builtins.print") as printed:
            cli.print_key_table({"A": {0: "a" * 12, 2: "c" * 12}, "B": {2: "d" * 12}})
        rows = [
            c.args[0] for c in printed.call_args_list if c.args[0].startswith("[=]  0")
        ]
        self.assertEqual(
            rows,
            [
                "[=]  00  | aaaaaaaaaaaa | ------------",
                "[=]  02  | cccccccccccc | dddddddddddd",
            ],
        )


if __name__ == "__main__":
    unittest.main()
