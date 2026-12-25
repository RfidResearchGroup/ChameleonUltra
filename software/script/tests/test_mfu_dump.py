#!/usr/bin/env python3
"""`hf mfu dump` against a fake Ultralight / NTAG tag."""

import argparse
import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from chameleon_cli_unit import HFMFUDUMP  # noqa: E402

READ, PWD_AUTH, GET_VERSION = 0x30, 0x1B, 0x60
PWD, PACK = b"\x11\x22\x33\x44", b"\xaa\xbb"
NAK = b""  # hf14a_raw returns no data for a NAK or a lost tag

EV1_48 = bytes.fromhex("0004030101000b03")
EV1_128 = bytes.fromhex("0004030101000e03")
NTAG213 = bytes.fromhex("0004040201000f03")
NTAG215 = bytes.fromhex("0004040201001103")
NTAG216 = bytes.fromhex("0004040201001303")


class FakeTag:
    """The hf14a commands of the device, with one tag following the NXP datasheets.

    READ wraps to page 0 at the end of memory, or at AUTH0 when not authenticated. Any
    refused command drops the tag to idle, where it needs a select and a new PWD_AUTH.
    """

    def __init__(
        self, pages, version=None, auth0=0xFF, authlim=0, remove_after=None, glitch=None
    ):
        self.memory = [bytes([0x80 | (p >> 4), p, p ^ 0x5A, 7]) for p in range(pages)]
        self.version = version
        self.auth0 = auth0
        self.authlim = authlim
        self.remove_after = remove_after  # tag leaves after this many READs
        self.glitch = glitch  # number of one READ that fails for no reason
        self.active = self.authenticated = self.field_on = False
        self.reads = self.auths = self.failed_auths = self.commands = 0

    def hf14a_scan(self):
        return [{"uid": bytes(7), "atqa": b"\x44\x00", "sak": b"\x00", "ats": b""}]

    def hf14a_raw(self, options, resp_timeout_ms=100, data=b""):
        self.commands += 1
        removed = self.remove_after is not None and self.reads >= self.remove_after
        self.field_on = self.field_on or bool(options["auto_select"] or data)
        if options["auto_select"]:
            self.active, self.authenticated = not removed, False
            if removed:
                self.field_on = False
                return NAK
        resp = self.answer(data) if data and self.active and not removed else NAK
        if data and not resp:
            self.active = self.authenticated = False
        if not options["keep_rf_field"]:
            self.field_on = self.active = self.authenticated = False
        return resp

    def answer(self, data):
        if data[0] == READ:
            self.reads += 1
            end = len(self.memory)
            if not self.authenticated:
                end = min(end, self.auth0)
            if data[1] >= end or self.reads == self.glitch:
                return NAK
            return b"".join(self.memory[(data[1] + n) % end] for n in range(4))
        if data[0] == GET_VERSION and self.version:
            return self.version
        if data[0] == PWD_AUTH and self.version:
            self.auths += 1
            locked = self.authlim and self.failed_auths >= self.authlim
            if data[1:] == PWD and not locked:
                self.authenticated, self.failed_auths = True, 0
                return PACK
            self.failed_auths += 1
        return NAK


def dump(tag, unit=HFMFUDUMP, suffix=".bin", key=None, page=0, qty=None):
    """Returns the printed output and the dump file of one `hf mfu dump`."""
    command = unit()
    command._device_cmd = tag
    output = io.StringIO()
    with tempfile.TemporaryDirectory() as directory:
        file = Path(directory) / f"dump{suffix}"
        args = argparse.Namespace(
            key=key, swap_endian=False, page=page, qty=qty, file=str(file), type=None
        )
        with contextlib.redirect_stdout(output):
            command.on_exec(args)
        return output.getvalue().replace(directory, ""), file.read_bytes()


class TestMfuDump(unittest.TestCase):
    def check(self, tag, readable, first=0, **args):
        """The dump holds exactly the readable pages, in both file formats."""
        output, data = dump(tag, **args)
        pages = tag.memory[first:readable]
        self.assertEqual(data, b"".join(pages))
        self.assertEqual(
            [line for line in output.splitlines() if line.startswith(" - Page")],
            [f" - Page {first + n:2}: {page.hex()}" for n, page in enumerate(pages)],
        )
        self.assertFalse(tag.field_on)
        return output

    def test_whole_tag_is_read_in_batches(self):
        for name, version, pages, reads in [
            # a NAK to every probe looks like an NTAG 20x, which is read until an error
            ("Ultralight", None, 16, 9),
            ("EV1 48b", EV1_48, 20, 6),
            ("EV1 128b", EV1_128, 41, 11),
            ("NTAG213", NTAG213, 45, 12),
            ("NTAG215", NTAG215, 135, 35),
            ("NTAG216", NTAG216, 231, 59),
        ]:
            with self.subTest(name):
                tag = FakeTag(pages, version)
                output = self.check(tag, pages)
                self.assertNotIn("shorter", output)
                self.assertEqual(tag.reads, reads)

    def test_eml_has_one_page_per_line(self):
        tag = FakeTag(45, NTAG213)
        _, data = dump(tag, suffix=".eml")
        self.assertEqual(data.decode().split(), [page.hex() for page in tag.memory])

    def test_unknown_size_never_dumps_wrapped_pages(self):
        for pages in range(40, 44):  # each position of the end within a READ
            with self.subTest(pages=pages):
                tag = FakeTag(pages, version=bytes(8))
                self.assertNotIn("shorter", self.check(tag, pages))

    def test_stops_at_auth0_without_a_password(self):
        for auth0 in [0, *range(38, 45)]:
            with self.subTest(auth0=auth0):
                tag = FakeTag(45, NTAG213, auth0=auth0)
                self.assertIn("shorter", self.check(tag, auth0))
                self.assertEqual(tag.auths, 0)

    def test_page_range_ending_past_auth0(self):
        tag = FakeTag(45, NTAG213, auth0=42)
        self.assertIn("shorter", self.check(tag, 42, first=37, page=37, qty=7))

    def test_authenticates_once(self):
        tag = FakeTag(231, NTAG216, auth0=4, authlim=1)
        self.assertIn("PACK: aabb", self.check(tag, 231, key=PWD))
        self.assertEqual(tag.auths, 1)

    def test_authenticates_again_after_reading_past_the_end(self):
        tag = FakeTag(47, version=bytes(8), auth0=4, authlim=1)
        self.check(tag, 47, key=PWD)
        self.assertEqual((tag.auths, tag.failed_auths), (2, 0))

    def test_wrong_password_is_tried_once(self):
        tag = FakeTag(45, NTAG213, auth0=4, authlim=3)
        self.assertIn("Auth failed", self.check(tag, 0, key=bytes(4)))
        self.assertEqual((tag.auths, tag.reads), (1, 0))

    def test_one_failed_read_does_not_end_the_dump(self):
        tag = FakeTag(45, NTAG213, auth0=4, glitch=5)
        self.check(tag, 45, key=PWD)
        self.assertEqual(tag.auths, 2)

    def test_removed_tag_keeps_the_confirmed_pages(self):
        tag = FakeTag(45, NTAG213, auth0=4, remove_after=5)
        self.assertIn("shorter", self.check(tag, 17, key=PWD))
        self.assertEqual(tag.auths, 1)


if __name__ == "__main__":
    unittest.main()
