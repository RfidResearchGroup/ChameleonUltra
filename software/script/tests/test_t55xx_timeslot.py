"""Compile the firmware T55xx writer for the host and check what it sends and the radio time it reserves."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parents[3] / "firmware/application/src"
CC = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")

STUBS = {
    "nrf_gpio.h": "",
    "nrf_log.h": "#define NRF_LOG_MODULE_REGISTER()\n",
    "nrf_log_ctrl.h": "",
    "nrf_log_default_backends.h": "",
    "lf_125khz_radio.h": "#include <stddef.h>\nvoid start_lf_125khz_radio(void);\nvoid stop_lf_125khz_radio(void);\n",
}

# Prints the reserved slot, then each delay made inside it: negative with the field off, positive with it on.
HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp_delay.h"
#include "lf_125khz_radio.h"
#include "protocols/t55xx.h"
#include "timeslot.h"

static int field = 1, in_slot = 0;
void start_lf_125khz_radio(void) { field = 1; }
void stop_lf_125khz_radio(void) { field = 0; }
void bsp_delay_us(uint32_t us) { if (in_slot) printf("%d\n", field ? (int)us : -(int)us); }
void bsp_delay_ms(uint16_t ms) { bsp_delay_us(ms * 1000u); }
void request_timeslot(uint32_t us, timeslot_callback_t callback) {
    printf("%u\n", (unsigned)us);
    in_slot = 1;
    callback();
    in_slot = 0;
}

int main(int argc, char **argv) {  // opcode password|- data|- block
    (void)argc;
    uint32_t passwd = strtoul(argv[2], NULL, 16), data = strtoul(argv[3], NULL, 16);
    t55xx_send_cmd(atoi(argv[1]), strcmp(argv[2], "-") ? &passwd : NULL, 0,
                   strcmp(argv[3], "-") ? &data : NULL, atoi(argv[4]));
    return 0;
}
"""

RESET, PAGE0, PAGE1 = 0b00, 0b10, 0b11
SETTLE_US = 6000
# Worst case for the PWM to stop at the end of its 8 us period and start again
SWITCH_US = 12


def expected_waveform(bits: str) -> list[int]:
    """Start gap 30 Tc, then 24 Tc (0) or 54 Tc (1) with the field on and a 9 Tc gap per bit; Tc = 8 us."""
    wave = [-30 * 8]
    for bit in bits:
        wave += [(54 if bit == "1" else 24) * 8, -9 * 8]
    return wave + [SETTLE_US]


@unittest.skipUnless(CC, "needs a C compiler")
class TestT55xxTimeslot(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        build = Path(tmp.name)
        for name, text in STUBS.items():
            (build / name).write_text(text)
        (build / "main.c").write_text(HARNESS)
        # Copied so that its quoted includes find the stubs, not the real headers beside it
        shutil.copy(SRC / "rfid/reader/lf/lf_t55xx_data.c", build)
        cls.exe = build / "t55xx"
        includes = [
            build,
            *(SRC / d for d in ("rfid", "utils", "bsp", "rfid/nfctag/lf")),
        ]
        subprocess.run(
            [str(CC), "-std=c11", "-Wall", "-Werror", "-fsanitize=address,undefined"]
            + ["-DPROJECT_CHAMELEON_ULTRA"]
            + [f"-I{path}" for path in includes]
            + [str(build / "main.c"), str(build / "lf_t55xx_data.c")]
            + ["-o", str(cls.exe)],
            check=True,
        )

    def check(
        self, opcode: int, passwd: int | None, data: int | None, block: int
    ) -> int:
        """Send one command, check its waveform and slot, and return the slot length."""
        args = ["-" if v is None else f"{v:08x}" for v in (passwd, data)]
        out = subprocess.run(
            [str(self.exe), str(opcode), *args, str(block)],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.split()
        slot, wave = int(out[0]), [int(v) for v in out[1:]]

        bits = f"{opcode:02b}"
        if opcode != RESET:
            bits += "" if passwd is None else f"{passwd:032b}"
            bits += "0"  # lock bit
            bits += "" if data is None else f"{data:032b}"
            bits += f"{block:03b}"
        self.assertEqual(wave, expected_waveform(bits))

        needed = sum(abs(us) for us in wave) + SWITCH_US * (len(bits) + 1)
        self.assertGreaterEqual(slot, needed + 1000)
        self.assertLessEqual(slot, needed + 2000)
        return slot

    def test_writes(self):
        words = (0x00000000, 0xFFFFFFFF, 0x51243648, 0x80000001)
        for opcode in (PAGE0, PAGE1):
            for passwd in (None, *words):
                for data in words:
                    for block in (0, 7):
                        with self.subTest(op=opcode, pwd=passwd, data=data, blk=block):
                            self.check(opcode, passwd, data, block)

    def test_read_without_data(self):
        self.check(PAGE0, 0x51243648, None, 1)

    def test_reset_is_short(self):
        self.assertLess(self.check(RESET, None, None, 0), 10_000)


if __name__ == "__main__":
    unittest.main()
