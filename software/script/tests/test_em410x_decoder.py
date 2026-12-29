"""Check the firmware EM410x decoder at every half-bit starting position."""

import os
import subprocess
from pathlib import Path


PWM_HEADER = """
#pragma once
#include <stdint.h>
typedef struct {
    uint16_t channel_0, channel_1, channel_2, counter_top;
} nrf_pwm_values_wave_form_t;
typedef struct {
    union { const nrf_pwm_values_wave_form_t *p_wave_form; } values;
    uint16_t length;
    uint32_t repeats, end_delay;
} nrf_pwm_sequence_t;
#define NRF_PWM_VALUES_LENGTH(a) (sizeof(a) / (sizeof(uint16_t)))
"""

HOST_TEST = r"""
#include <stdio.h>
#include <string.h>
#include "em410x.h"
#include "nordic_common.h"

static bool level(uint64_t frame, unsigned half_bit) {
    unsigned bit = (half_bit / 2) % 64;
    return ((frame >> (63 - bit)) & 1) ^ (half_bit & 1);
}

static bool read_id(const protocol *reader, uint8_t *id, unsigned clock,
                    unsigned phase, bool saturated) {
    uint32_t blocks[3];
    em410x_t55xx_writer(id, blocks);
    uint64_t frame = ((uint64_t)blocks[1] << 32) | blocks[2];
    void *codec = reader->alloc();
    reader->decoder.start(codec, 0);

    // Feed rising-edge intervals for one 500 ms scan at 125 kHz.
    bool previous = level(frame, phase);
    unsigned last = 0;
    bool matched = false;
    unsigned half_period = clock / 2;
    for (unsigned step = 1; step * half_period < 62500; step++) {
        bool current = level(frame, phase + step);
        if (current && !previous) {
            unsigned now = step * half_period;
            unsigned interval = (last == 0 && saturated) ? UINT8_MAX : now - last;
            last = now;
            if (reader->decoder.feed(codec, interval)) {
                matched = memcmp(reader->get_data(codec), id, 5) == 0;
                break;
            }
        }
        previous = current;
    }
    reader->free(codec);
    return matched;
}

int main(void) {
    const struct { const protocol *reader; unsigned clock; } modes[] = {
        {&em410x_16, 16}, {&em410x_32, 32}, {&em410x_64, 64},
    };
    uint8_t ids[][5] = {
        {0x10, 0x20, 0x30, 0x40, 0x50},
        {0x02, 0xb7, 0xd3, 0xe4, 0x05},
        {0xa1, 0xb2, 0xc3, 0xd4, 0xe5},
    };
    unsigned passed = 0, total = 0;
    for (unsigned mode = 0; mode < ARRAY_SIZE(modes); mode++) {
        const protocol *reader = modes[mode].reader;
        unsigned clock = modes[mode].clock;
        for (unsigned tag = 0; tag < ARRAY_SIZE(ids); tag++) {
            for (unsigned phase = 0; phase < 128; phase++) {
                // The first interval can be clipped if the reader was idle.
                for (unsigned clipped = 0; clipped < 2; clipped++) {
                    if (read_id(reader, ids[tag], clock, phase, clipped)) {
                        passed++;
                    } else if (passed == total) {
                        fprintf(stderr, "First failure: RF/%u tag %u phase %u clipped %u\n",
                                clock, tag, phase, clipped);
                    }
                    total++;
                }
            }
        }
    }
    printf("EM410x phase recovery: %u/%u passed\n", passed, total);
    return passed != total;
}
"""


def test_em410x_phase_recovery(tmp_path: Path):
    firmware = Path(__file__).resolve().parents[3] / "firmware"
    rfid = firmware / "application/src/rfid"
    lf = rfid / "nfctag/lf"
    (tmp_path / "nrf_pwm.h").write_text(PWM_HEADER)
    (tmp_path / "nrf_log.h").write_text("#define NRF_LOG_MODULE_REGISTER()\n")
    (tmp_path / "nrf_log_ctrl.h").touch()
    (tmp_path / "nrf_log_default_backends.h").touch()
    source = tmp_path / "test.c"
    source.write_text(HOST_TEST)
    binary = tmp_path / "test_em410x"
    subprocess.run(
        [
            os.environ.get("CC", "cc"),
            "-std=c11",
            "-O2",
            "-Wall",
            "-Werror",
            f"-I{tmp_path}",
            f"-I{firmware / 'nrf52_sdk/components/libraries/util'}",
            f"-I{rfid}",
            f"-I{rfid / 'nfctag'}",
            f"-I{lf}",
            f"-I{lf / 'protocols'}",
            source,
            lf / "protocols/em410x.c",
            lf / "utils/manchester.c",
            rfid / "parity.c",
            "-o",
            binary,
        ],
        check=True,
    )
    subprocess.run([binary], check=True)
