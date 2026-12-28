"""Run the firmware's ISO 14443-4 reader command (6004) on the host against a card model, and check that a card that asks
for more time with S(WTX) gets it."""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[3] / "firmware" / "application" / "src"

HOST_START = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app_status.h"
#include "bsp_time.h"
#include "crc_utils.h"

#define NRF_LOG_INFO(...) ((void)0)
#define U8ARR_BIT_LEN(a) (sizeof(a) * 8)
#define DEF_COM_TIMEOUT 25
#define PCD_TRANSCEIVE 0x0C
typedef struct { uint8_t sak, ats_len; } picc_14a_tag_t;
typedef struct { uint16_t status, length; uint8_t data[600]; } data_frame_tx_t;
static data_frame_tx_t *data_frame_make(uint16_t cmd, uint16_t status, uint16_t length, uint8_t *data) {
    static data_frame_tx_t frame;
    (void)cmd;
    frame.status = status;
    frame.length = length;
    if (length) memcpy(frame.data, data, length);
    return &frame;
}
static void crc_14a_calculate(uint8_t *data, size_t length, uint8_t *crc) { calc_14a_crc_lut(data, length, crc); }
static void crc_14a_append(uint8_t *data, size_t length) { calc_14a_crc_lut(data, length, data + length); }

// Time, in ms. It passes only while the reader waits for the card.
static uint32_t now;
static autotimer timer;
static void pass(uint32_t ms) {
    now += ms;
    timer.time += ms;
    if (now > 5000) {  // nothing in the command feeds the watchdog
        printf("the card held the reader until the watchdog restarted the device\n");
        exit(1);
    }
}
autotimer *bsp_obtain_timer(uint32_t start) { timer.time = start; timer.busy = 1; return &timer; }
void bsp_return_timer(autotimer *t) { t->busy = 0; }
static void bsp_delay_ms(uint16_t ms) { (void)ms; }

// The card model. Its answer is split into blocks of 8 bytes. It asks for more time before the answer's block wtx_at.
static int wtx_count, wtx_at;     // S(WTX) requests left, and the block they come before
static uint8_t wtxm = 1;          // the byte that the card sends with S(WTX)
static uint32_t answer_ms = 1;    // how long the card needs after each block it receives
static uint32_t extended_ms;      // how long the card needs after the reader's S(WTX), if not answer_ms
static int bad_from = -1;         // the block from which on every CRC is wrong
static bool every_block;          // the card asks for time before each block
static bool stubborn;             // the card answers every block with S(WTX)
static bool endless;              // the card sets the chaining bit in every block
static int other_at = -1;         // the card sends the block other_pcb in place of this block
static uint8_t other_pcb;
static int empty_at = -1;         // the reader receives 8 bits in place of this block
static uint8_t answer[600];
static int answer_length = 10, block;
static bool waiting;              // the card has sent S(WTX) and needs the reader's copy of it
static int lost_from = -1;        // the block from which on the card is gone
static uint16_t timeout_ms = DEF_COM_TIMEOUT;
static uint8_t card_reply[16];

// The card's reply to one block, without its CRC. Returns 0 if the card stays silent.
static int card(const uint8_t *in, int length) {
    if (lost_from >= 0 && block >= lost_from) return 0;
    if (waiting && !stubborn) {
        // The reader has to send back S(WTX) with the same WTXM and b8 and b7 clear
        if (length != 2 || in[0] != 0xF2 || in[1] != (wtxm & 0x3F)) return 0;
        waiting = false;
    } else if (!stubborn) {
        if (in[0] == 0x02 && block == 0) {
            // the command
        } else if (length == 1 && in[0] == (0xA2 | (block & 1)) && block > 0 &&
                   (endless || block * 8 < answer_length)) {
            // R(ACK) for the next block
        } else {
            return 0;
        }
    }
    if (stubborn || (wtx_count > 0 && block == wtx_at)) {
        wtx_count--;
        waiting = true;
        card_reply[0] = 0xF2;
        card_reply[1] = wtxm;
        return 2;
    }
    if (block == other_at) {
        card_reply[0] = other_pcb;
        return 1;
    }
    if (endless) {
        card_reply[0] = 0x12 | (block++ & 1);
        card_reply[1] = 0;
        return 2;
    }
    int left = answer_length - block * 8, n = left > 8 ? 8 : left;
    card_reply[0] = 0x02 | (block & 1) | (left > 8 ? 0x10 : 0);
    memcpy(card_reply + 1, answer + block * 8, n);
    block++;
    if (every_block) { wtx_at++; wtx_count = 1; }
    return n + 1;
}

static void pcd_14a_reader_antenna_on(void) {}
static void pcd_14a_reader_antenna_off(void) {}
static void pcd_14a_reader_reset(void) {}
static void pcd_14a_reader_timeout_set(uint16_t ms) { timeout_ms = ms; }
static uint8_t pcd_14a_reader_scan_auto(picc_14a_tag_t *tag) { memset(tag, 0, sizeof(*tag)); return STATUS_HF_TAG_OK; }
static uint8_t pcd_14a_reader_bytes_transfer(uint8_t command, uint8_t *in, uint8_t in_length, uint8_t *out,
                                             uint16_t *out_bits, uint16_t out_bits_max) {
    (void)command;
    uint8_t crc[2];
    crc_14a_calculate(in, in_length - 2, crc);
    uint32_t needs = in[0] == 0xF2 && extended_ms ? extended_ms : answer_ms;
    int n = memcmp(crc, in + in_length - 2, 2) ? 0 : card(in, in_length - 2);
    *out_bits = 0;
    if (n == 0 || needs > timeout_ms) {
        pass(timeout_ms);
        return STATUS_HF_TAG_NO;
    }
    pass(needs);
    if (block == empty_at) {
        *out_bits = 8;
        return STATUS_HF_TAG_OK;
    }
    crc_14a_append(card_reply, n);
    if (bad_from >= 0 && block >= bad_from) card_reply[n] ^= 1;
    n += 2;
    if (n * 8 > out_bits_max) return STATUS_HF_ERR_STAT;
    memcpy(out, card_reply, n);
    *out_bits = n * 8;
    return STATUS_HF_TAG_OK;
}
"""

HOST_TEST = r"""
static data_frame_tx_t *run(void) {
    uint8_t apdu[] = {0x90, 0x60, 0x00, 0x00, 0x00};
    return cmd_processor_hf14a_4_reader_apdu(6004, 0, sizeof(apdu), apdu);
}
static int expect_answer(void) {
    data_frame_tx_t *r = run();
    if (r->status == STATUS_HF_TAG_OK && r->length == answer_length && !memcmp(r->data, answer, answer_length) &&
            timeout_ms == DEF_COM_TIMEOUT && !timer.busy) return 0;
    printf("status %02x, %d bytes instead of %d\n", r->status, r->length, answer_length);
    return 1;
}
static int expect_error(void) {
    data_frame_tx_t *r = run();
    if (r->status != STATUS_HF_TAG_OK && timeout_ms == DEF_COM_TIMEOUT && !timer.busy) return 0;
    printf("status %02x, %d bytes\n", r->status, r->length);
    return 1;
}
int main(int argc, char **argv) {
    (void)argc;
    const char *test = argv[1];
    for (int i = 0; i < (int)sizeof(answer); i++) answer[i] = i + 0x40;
    if (!strcmp(test, "plain")) { answer_length = 6; return expect_answer(); }
    if (!strcmp(test, "chained")) { answer_length = 40; return expect_answer(); }
    if (!strcmp(test, "first")) { answer_length = 6; wtx_count = 1; return expect_answer(); }
    if (!strcmp(test, "repeated")) { wtx_count = 25; answer_ms = 40; return expect_answer(); }
    if (!strcmp(test, "slow")) { wtx_count = 1; wtxm = 20; extended_ms = 1500; return expect_answer(); }
    if (!strcmp(test, "in_chain")) { answer_length = 40; wtx_at = 2; wtx_count = 3; return expect_answer(); }
    if (!strcmp(test, "other")) {
        answer_length = 40;
        other_pcb = strtol(argv[2], NULL, 16);
        other_at = atoi(argv[3]);
        return expect_error();
    }
    if (!strcmp(test, "longest")) { answer_length = 512; return expect_answer(); }
    if (!strcmp(test, "too_long")) { answer_length = 513; return expect_error(); }
    if (!strcmp(test, "endless")) { endless = true; answer_ms = 5; return expect_error() || now >= 3000; }
    if (!strcmp(test, "chain_crc")) { answer_length = 40; bad_from = 3; return expect_error(); }
    // The reader waits 600 ms for the next block of a chain
    if (!strcmp(test, "chain_lost")) { answer_length = 40; lost_from = 3; return expect_error() || now >= 700; }
    if (!strcmp(test, "chain_empty")) { answer_length = 40; empty_at = 3; return expect_error(); }
    if (!strcmp(test, "every_block")) {
        // Each request is short enough, but not all of them together
        answer_length = 40;
        every_block = true;
        wtx_count = 1;
        extended_ms = 700;
        return expect_error() || now >= 3000;
    }
    if (!strcmp(test, "power_level")) { wtx_count = 1; wtxm = 0xC0 | 59; return expect_answer(); }
    if (!strcmp(test, "bad_crc")) { wtx_count = 1; bad_from = 0; return expect_error(); }
    if (!strcmp(test, "stubborn")) {
        stubborn = true;
        answer_ms = atoi(argv[2]);
        int failed = expect_error();
        // The client waits 3 s for the reply
        if (now >= 3000) printf("the command took %u ms\n", now);
        return failed || now >= 3000;
    }
    return 2;
}
"""


def c_function(source: str, name: str) -> str:
    """The definition of a static function, from its first line to the closing brace in column 0"""
    match = re.search(
        rf"^static [^;{{]*\b{name}\([^;{{]*\{{\n.*?^\}}\n", source, re.M | re.S
    )
    assert match, name
    return match.group()


class ReaderApduTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        build = Path(cls.directory.name)
        source = (SOURCE / "app_cmd.c").read_text()
        firmware = re.findall(r"^#define READER_APDU_\w+ .*\n", source, re.M)
        firmware.append(c_function(source, "cmd_processor_hf14a_4_reader_apdu"))
        (build / "test.c").write_text(HOST_START + "".join(firmware) + HOST_TEST)
        cls.program = build / "reader_apdu"
        subprocess.run(
            [
                "cc",
                "-std=gnu11",
                "-I",
                SOURCE,
                "-I",
                SOURCE / "bsp",
                "-I",
                SOURCE / "rfid",
                build / "test.c",
                SOURCE / "rfid" / "crc_utils.c",
                "-o",
                cls.program,
            ],
            check=True,
        )

    def run_case(self, *case: str) -> None:
        result = subprocess.run(
            [self.program, *case], capture_output=True, text=True, timeout=20
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_answer_without_a_time_request(self):
        self.run_case("plain")
        self.run_case("chained")

    def test_time_request_before_the_answer(self):
        self.run_case("first")

    def test_card_that_asks_for_time_again_and_again(self):
        self.run_case("repeated")

    def test_card_that_needs_longer_than_the_normal_timeout(self):
        self.run_case("slow")

    def test_time_request_inside_a_chained_answer(self):
        self.run_case("in_chain")

    def test_chained_answer_that_ends_early_is_an_error(self):
        for case in ("chain_crc", "chain_lost", "chain_empty"):
            with self.subTest(case):
                self.run_case(case)

    def test_blocks_of_an_answer_share_the_time_limit(self):
        self.run_case("every_block")

    def test_reply_repeats_the_multiplier_without_the_power_level(self):
        self.run_case("power_level")

    def test_other_block_in_place_of_the_answer_is_an_error(self):
        for pcb in ("A3", "B2", "C2"):  # R(ACK), R(NAK), S(DESELECT)
            for block in ("0", "3"):
                with self.subTest(pcb=pcb, block=block):
                    self.run_case("other", pcb, block)

    def test_answer_that_does_not_fit_is_an_error(self):
        self.run_case("longest")
        self.run_case("too_long")

    def test_answer_that_never_ends_is_an_error(self):
        self.run_case("endless")

    def test_time_request_with_a_wrong_crc_is_an_error(self):
        self.run_case("bad_crc")

    def test_card_that_never_answers_cannot_hold_the_reader(self):
        for answer_ms in ("1", "300", "590"):
            with self.subTest(answer_ms):
                self.run_case("stubborn", answer_ms)


if __name__ == "__main__":
    unittest.main()
