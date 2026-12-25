"""Compile the Pyramid firmware reader and read a tag from every position within a bit."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

RFID = Path(__file__).resolve().parents[3] / "firmware/application/src/rfid"
LF = RFID / "nfctag/lf"

# Stands in for every SDK and BSP header the reader and the decoder include.
HOST_HEADER = r"""
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NRF_LOG_MODULE_REGISTER() struct host_log
#define NRF_PWM_VALUES_LENGTH(array) (sizeof(array) / (sizeof(uint16_t)))
#define NO_TIMEOUT_1MS(timer, ms) host_poll(ms)

typedef struct { uint16_t channel_0, channel_1, channel_2, counter_top; } nrf_pwm_values_wave_form_t;
typedef struct {
    union { nrf_pwm_values_wave_form_t *p_wave_form; } values;
    uint16_t length;
    uint32_t repeats, end_delay;
} nrf_pwm_sequence_t;
typedef int16_t nrf_saadc_value_t;
typedef void (*lf_adc_callback_t)(nrf_saadc_value_t *, size_t);
typedef int autotimer;

bool host_poll(uint32_t timeout_ms);
autotimer *bsp_obtain_timer(uint32_t start);
void bsp_return_timer(autotimer *timer);
void bsp_delay_ms(uint16_t ms);
void start_lf_125khz_radio(void);
void stop_lf_125khz_radio(void);
void lf_125khz_radio_saadc_enable(lf_adc_callback_t callback);
void lf_125khz_radio_saadc_disable(void);
"""

HOST_HEADERS = [
    "bsp_delay", "bsp_time", "lf_125khz_radio", "lf_reader_data", "lf_reader_main", "nordic_common", "nrf_log",
    "nrf_log_ctrl", "nrf_log_default_backends", "nrf_pwm", "nrfx_saadc", "rfid_main",
]  # fmt: skip

HOST_TEST = r"""
#include <math.h>
#include <stdio.h>
#include "host.h"

#define BATCH (2048)  /* samples per SAADC callback */

bool pyramid_read(uint8_t *data, uint32_t timeout_ms);

static const uint8_t frame[16] = {
    0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x6e, 0xb3, 0x5e, 0x5d, 0xa4,
};
static lf_adc_callback_t adc_callback;
static uint32_t polls, position;
static double phase;

/* The reader polls about once per sample, so a batch every BATCH polls keeps pace with it. */
bool host_poll(uint32_t timeout_ms) {
    if (polls++ % BATCH == 0) {
        nrf_saadc_value_t batch[BATCH];
        for (int i = 0; i < BATCH; i++, position++) {
            uint32_t bit = position / 50 % 128;
            phase += 2 * 3.14159265358979 / ((frame[bit / 8] >> (7 - bit % 8)) & 1 ? 10 : 8);
            batch[i] = (nrf_saadc_value_t)(4000 + 100 * sin(phase));
        }
        adc_callback(batch, BATCH);
    }
    return polls <= timeout_ms * 125;
}
autotimer *bsp_obtain_timer(uint32_t start) { (void)start; return NULL; }
void bsp_return_timer(autotimer *timer) { (void)timer; }
void bsp_delay_ms(uint16_t ms) { (void)ms; }
void start_lf_125khz_radio(void) {}
void stop_lf_125khz_radio(void) {}
void lf_125khz_radio_saadc_enable(lf_adc_callback_t callback) { adc_callback = callback; }
void lf_125khz_radio_saadc_disable(void) {}

int main(void) {
    int failed = 0;
    for (uint32_t start = 0; start < 50; start++) {
        uint8_t data[16] = {0};
        polls = 0;
        position = 40 * 50 + start;  /* partway through a frame */
        if (!pyramid_read(data, 500) || memcmp(data, frame, sizeof(frame)) != 0) {
            printf("no read when starting %u samples into a bit\n", (unsigned)start);
            failed = 1;
        }
    }
    return failed;
}
"""


class TestPyramidReader(unittest.TestCase):
    def test_reads_from_every_position_within_a_bit(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "host.h").write_text(HOST_HEADER)
            for name in HOST_HEADERS:
                (build / f"{name}.h").write_text('#include "host.h"\n')
            (build / "test.c").write_text(HOST_TEST)
            # Copied so that its includes find the stubs before the real headers next to it.
            shutil.copy(RFID / "reader/lf/lf_pyramid_data.c", build)
            subprocess.run(
                [
                    "cc", "-std=gnu11", "-Wall", "-Werror", f"-I{build}", f"-I{LF}", f"-I{LF / 'protocols'}",
                    f"-I{LF / 'utils'}", f"-I{RFID / 'nfctag'}", build / "test.c", build / "lf_pyramid_data.c",
                    LF / "protocols/pyramid.c", LF / "utils/fskdemod.c", LF / "utils/circular_buffer.c",
                    "-lm", "-o", build / "test",
                ],
                check=True,
            )  # fmt: skip
            result = subprocess.run(
                [build / "test"], check=False, capture_output=True, text=True
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
