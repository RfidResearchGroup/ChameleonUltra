#!/usr/bin/env python3
"""Run the firmware's EM410x reader on generated signals and check the cards it reports."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

RFID = Path(__file__).resolve().parents[3] / "firmware/application/src/rfid"

STUBS = r"""
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define IS_SET(value, bit) (((value) >> (bit)) & 1)
#define NRF_LOG_MODULE_REGISTER() struct unused
#define NRF_PWM_VALUES_LENGTH(a) (sizeof(a) / (sizeof(uint16_t)))
#define NO_TIMEOUT_1MS(timer, ms) ((timer)->time <= (ms))

typedef struct { uint16_t channel_0, channel_1, channel_2, counter_top; } nrf_pwm_values_wave_form_t;
typedef struct {
    union { const nrf_pwm_values_wave_form_t *p_wave_form; } values;
    uint16_t length;
    uint32_t repeats, end_delay;
} nrf_pwm_sequence_t;
typedef struct { uint32_t time; } autotimer;
typedef struct { int unused; } circular_buffer;

autotimer *bsp_obtain_timer(uint32_t start);
void bsp_return_timer(autotimer *timer);
bool cb_init(circular_buffer *cb, size_t capacity, size_t size);
void cb_free(circular_buffer *cb);
bool cb_push_back(circular_buffer *cb, const void *item);
bool cb_pop_front(circular_buffer *cb, void *item);
void register_rio_callback(void (*callback)(void));
void unregister_rio_callback(void);
void lf_125khz_radio_gpiote_enable(void);
void lf_125khz_radio_gpiote_disable(void);
void start_lf_125khz_radio(void);
void stop_lf_125khz_radio(void);
uint32_t get_lf_counter_value(void);
void clear_lf_counter_value(void);
"""

STUBBED_HEADERS = (
    "bsp_delay.h",
    "bsp_time.h",
    "circular_buffer.h",
    "lf_125khz_radio.h",
    "lf_reader_data.h",
    "nordic_common.h",
    "nrf_log.h",
    "nrf_log_ctrl.h",
    "nrf_log_default_backends.h",
    "nrf_pwm.h",
)

# Arguments: clock, Electra (0 or 1), kind of ID, jitter in carrier cycles, missing edges per 1000,
# extra edges per 100000 cycles. Prints how many of the scans gave the full ID, the EM410x ID, a wrong card or no card.
SOURCE = r"""
#include <stdio.h>
#include "stubs.h"
#include "em410x.h"

#define SCANS (400)
#define SCAN_CYCLES (80000)

bool em410x_read(uint8_t *data, uint32_t timeout_ms);

static uint8_t intervals[SCAN_CYCLES];
static int count, next;
static uint32_t cycles;
static autotimer timer;

static uint32_t rnd(uint32_t below) {
    static uint64_t state = 88172645463325252ULL;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (uint32_t)(state >> 16) % below;
}

// The firmware's timer steps in 10 ms, and the carrier is 125 kHz.
static void advance(uint32_t n) { cycles += n; timer.time = cycles / 1250 * 10; }
autotimer *bsp_obtain_timer(uint32_t start) { timer.time = start; return &timer; }
void bsp_return_timer(autotimer *t) {}
bool cb_init(circular_buffer *cb, size_t capacity, size_t size) { return true; }
void cb_free(circular_buffer *cb) {}
bool cb_push_back(circular_buffer *cb, const void *item) { return true; }
bool cb_pop_front(circular_buffer *cb, void *item) {
    if (next == count) {
        advance(1250);
        return false;
    }
    *(uint16_t *)item = intervals[next];
    advance(intervals[next++]);
    return true;
}
void register_rio_callback(void (*callback)(void)) {}
void unregister_rio_callback(void) {}
void lf_125khz_radio_gpiote_enable(void) {}
void lf_125khz_radio_gpiote_disable(void) {}
void start_lf_125khz_radio(void) {}
void stop_lf_125khz_radio(void) {}
uint32_t get_lf_counter_value(void) { return 0; }
void clear_lf_counter_value(void) {}

static bool level(const uint32_t *words, int bits, int clock, int time) {
    int bit = time / clock % bits;
    return ((words[bit / 32] >> (31 - bit % 32)) & 1) ^ (time / (clock / 2) & 1);
}

static void make_signal(const uint32_t *words, int bits, int clock, int jitter, int missing, int extra) {
    int start = rnd(bits * clock), last = 0;
    count = next = 0;
    cycles = rnd(1250);
    for (int time = 1; time < SCAN_CYCLES; time++) {
        bool edge = level(words, bits, clock, start + time) && !level(words, bits, clock, start + time - 1);
        int at = time;
        if (edge) {
            edge = (int)rnd(1000) >= missing;
            at += (int)rnd(2 * jitter + 1) - jitter;
        } else {
            edge = extra && (int)rnd(100000) < extra;
        }
        if (edge && at > last) {
            intervals[count++] = at - last > 255 ? 255 : at - last;
            last = at;
        }
    }
}

int main(int argc, char **argv) {
    int clock = atoi(argv[1]), electra = atoi(argv[2]);
    bool same_bytes = strcmp(argv[3], "same") == 0;
    int full = 0, part = 0, wrong = 0, none = 0;
    for (int scan = 0; scan < SCANS; scan++) {
        uint8_t id[13], data[16] = {0}, byte = rnd(256);
        for (int i = 0; i < 13; i++) id[i] = same_bytes ? byte : rnd(256);
        uint32_t blocks[5];
        em410x_electra_t55xx_writer(id, blocks);
        make_signal(blocks + 1, electra ? 128 : 64, clock, atoi(argv[4]), atoi(argv[5]), atoi(argv[6]));
        if (!em410x_read(data, 500)) {
            none++;
            continue;
        }
        int type = data[0] << 8 | data[1];
        const protocol *plain = clock == 64 ? &em410x_64 : clock == 32 ? &em410x_32 : &em410x_16;
        if (electra && type == em410x_electra.tag_type && memcmp(data + 2, id, 13) == 0) full++;
        else if (type == plain->tag_type && memcmp(data + 2, id, 5) == 0) part++;
        else wrong++;
    }
    printf("%d %d %d %d\n", full, part, wrong, none);
    return 0;
}
"""


class TestEm410xReader(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        tmp = Path(cls.directory.name)
        (tmp / "stubs.h").write_text(STUBS)
        for name in STUBBED_HEADERS:
            (tmp / name).write_text('#pragma once\n#include "stubs.h"\n')
        (tmp / "test.c").write_text(SOURCE)
        # A copy, because the reader's own folder holds the real headers and would win over the stubs
        reader = tmp / "lf_em410x_data.c"
        reader.write_text((RFID / "reader/lf/lf_em410x_data.c").read_text())
        cls.program = tmp / "test"
        lf = RFID / "nfctag/lf"
        includes = [tmp, RFID, RFID / "nfctag", lf, lf / "protocols", lf / "utils"]
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-O2"]
            + [f"-I{path}" for path in includes]
            + [
                str(tmp / "test.c"),
                str(reader),
                str(lf / "protocols/em410x.c"),
                str(lf / "utils/manchester.c"),
                str(RFID / "parity.c"),
                "-o",
                str(cls.program),
            ],
            check=True,
        )

    def scan(self, clock, electra=0, ids="random", jitter=0, missing=0, extra=0):
        arguments = [clock, electra, ids, jitter, missing, extra]
        result = subprocess.run(
            [str(self.program), *map(str, arguments)],
            capture_output=True,
            text=True,
            check=True,
        )
        return dict(
            zip(("full", "part", "wrong", "none"), map(int, result.stdout.split()))
        )

    def test_fast_tag_never_reads_as_another_card(self):
        for clock in (16, 32):
            for ids in ("random", "same"):
                for noise in (
                    {"jitter": 1},
                    {"jitter": 2},
                    {"missing": 20},
                    {"extra": 60},
                ):
                    with self.subTest(clock=clock, ids=ids, **noise):
                        result = self.scan(clock, ids=ids, **noise)
                        self.assertEqual(0, result["wrong"])
                        self.assertGreater(result["part"], 100)

    def test_plain_tag_is_not_electra(self):
        for noise in ({}, {"jitter": 2}, {"missing": 5}, {"extra": 15}, {"extra": 100}):
            with self.subTest(**noise):
                result = self.scan(64, **noise)
                self.assertEqual(0, result["wrong"])
                self.assertGreater(result["part"], 390)

    def test_electra_tag_gives_its_full_id(self):
        for noise, least in (
            ({}, 395),
            ({"jitter": 2}, 395),
            ({"extra": 15}, 380),
            ({"extra": 100}, 50),
        ):
            with self.subTest(**noise):
                result = self.scan(64, electra=1, **noise)
                self.assertEqual(0, result["wrong"])
                self.assertGreater(result["full"], least)


if __name__ == "__main__":
    unittest.main()
