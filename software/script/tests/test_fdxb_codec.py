#!/usr/bin/env python3
"""Compile and exercise FDX-B firmware codec through its public protocol API."""

import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import main


HOST_PWM_HEADER = r"""
#pragma once
#include <stdint.h>

typedef struct {
    uint16_t channel_0;
    uint16_t channel_1;
    uint16_t channel_2;
    uint16_t counter_top;
} nrf_pwm_values_wave_form_t;

typedef union {
    nrf_pwm_values_wave_form_t *p_wave_form;
} nrf_pwm_values_t;

typedef struct {
    nrf_pwm_values_t values;
    uint16_t length;
    uint32_t repeats;
    uint32_t end_delay;
} nrf_pwm_sequence_t;
"""


HOST_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "protocols/fdxb.h"
#include "protocols/t55xx.h"

#define FRAME_BITS (128)
#define HEADER_BITS (11)
#define PROTECTED_BITS (80) /* identification code and CRC */
#define HALF_BIT (16)       /* carrier cycles in half a bit at RF/32 */

/* Country code 999, national code 112233, animal flag set. */
static const uint8_t tag[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x00,
};

/* The same tag with another trailer. The CRC does not cover the trailer. */
static const uint8_t tag_other_trailer[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x01,
};

/* Ten zeros, a one, then each byte, top bit first, followed by a one. */
static void frame_bits(const uint8_t *data, uint8_t *bits) {
    uint16_t n = 0;
    for (; n < HEADER_BITS - 1; n++) {
        bits[n] = 0;
    }
    bits[n++] = 1;
    for (uint8_t byte = 0; byte < FDXB_DATA_SIZE; byte++) {
        for (uint8_t bit = 0; bit < 8; bit++) {
            bits[n++] = (data[byte] >> (7 - bit)) & 1;
        }
        bits[n++] = 1;
    }
    assert(n == FRAME_BITS);
}

/*
 * The signal of a tag as the reader gets it. Each bit starts with a change of
 * level, and a 0 has another one in its middle. The decoder is given the
 * number of carrier cycles between two rising edges, at most 255 as in the
 * reader.
 */
typedef struct {
    void *codec;
    bool level;
    bool seen_rise;
    uint16_t since_rise;
    uint16_t bit;          /* the bit being sent, counted from the first one given */
    uint8_t jitter;        /* each interval is off by up to this many cycles */
    uint32_t jitter_state;
    bool misread;          /* the interval ending in misread_bit is read one bit period too long */
    uint16_t misread_bit;
    int misreads;
    int reports;
    uint8_t reported[FDXB_DATA_SIZE];
} line_t;

static line_t line_start(bool level) {
    line_t line = {.level = level};
    line.codec = fdxb.alloc();
    assert(line.codec != NULL);
    fdxb.decoder.start(line.codec, 0);
    return line;
}

static void line_end(line_t *line) {
    fdxb.free(line->codec);
}

static int16_t line_jitter(line_t *line) {
    if (line->jitter == 0) {
        return 0;
    }
    line->jitter_state = line->jitter_state * 1103515245u + 12345u;
    return (int16_t)((line->jitter_state >> 16) % (2u * line->jitter + 1u)) - line->jitter;
}

static void line_half_bit(line_t *line, bool level) {
    if (level && !line->level) {
        if (line->seen_rise) {
            int16_t interval = (int16_t)line->since_rise + line_jitter(line);
            if (line->misread && line->bit == line->misread_bit) {
                interval += 2 * HALF_BIT;
                line->misreads++;
            }
            if (interval > 0xFF) {
                interval = 0xFF;
            }
            if (fdxb.decoder.feed(line->codec, (uint16_t)interval)) {
                line->reports++;
                memcpy(line->reported, fdxb.get_data(line->codec), FDXB_DATA_SIZE);
            }
        }
        line->seen_rise = true;
        line->since_rise = 0;
    }
    line->level = level;
    line->since_rise += HALF_BIT;
}

static void line_send_bits(line_t *line, const uint8_t *bits, uint16_t count) {
    for (uint16_t i = 0; i < count; i++) {
        line->bit = i;
        line_half_bit(line, !line->level);
        line_half_bit(line, bits[i] ? line->level : !line->level);
    }
}

static void line_send(line_t *line, const uint8_t *data, uint8_t frames) {
    uint8_t bits[FRAME_BITS];
    frame_bits(data, bits);
    for (uint8_t i = 0; i < frames; i++) {
        line_send_bits(line, bits, FRAME_BITS);
    }
}

/* A spike that the reader takes for a rising edge, 8 carrier cycles after the last one. */
static void line_spike(line_t *line) {
    assert(line->seen_rise && line->since_rise > 8);
    bool found = fdxb.decoder.feed(line->codec, 8);
    assert(!found);
    line->since_rise -= 8;
}

static bool line_reported(const line_t *line, const uint8_t *data) {
    return memcmp(line->reported, data, FDXB_DATA_SIZE) == 0;
}

static void check_blocks(const uint8_t *data, const uint32_t *expected) {
    uint8_t frame[FDXB_DATA_SIZE];
    uint32_t blocks[FDXB_T55XX_BLOCK_COUNT] = {0};
    memcpy(frame, data, sizeof(frame));
    assert(fdxb_t55xx_writer(frame, blocks) == FDXB_T55XX_BLOCK_COUNT);
    assert(memcmp(blocks, expected, sizeof(blocks)) == 0);
}

/*
 * Blocks 1-4 are those of Proxmark3's `lf fdxb clone`. Block 0 is its
 * 0x00098080 with the password bit, which the T55xx writers here all set.
 */
static void test_t55xx_blocks(void) {
    /* lf fdxb clone --country 999 --national 112233 --animal */
    const uint32_t tag_blocks[FDXB_T55XX_BLOCK_COUNT] = {
        0x00098090, 0x0032D6DC, 0x0402079F, 0x80406253, 0xB8040201,
    };
    /* lf fdxb clone --country 0 --national 0 */
    const uint8_t zero[FDXB_DATA_SIZE] = {0};
    const uint32_t zero_blocks[FDXB_T55XX_BLOCK_COUNT] = {
        0x00098090, 0x00201008, 0x04020100, 0x80402010, 0x08040201,
    };
    /* lf fdxb clone --country 1023 --national 274877906943 --animal --extended FFFFFF */
    const uint8_t full[FDXB_DATA_SIZE] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xB0, 0x57, 0xFF, 0xFF, 0xFF,
    };
    const uint32_t full_blocks[FDXB_T55XX_BLOCK_COUNT] = {
        0x00098090, 0x003FFFFF, 0xFFFFFFFF, 0xC0407615, 0x7FFFFFFF,
    };

    assert(T5577_FDXB_CONFIG == 0x00098090);
    check_blocks(tag, tag_blocks);
    check_blocks(zero, zero_blocks);
    check_blocks(full, full_blocks);
}

/* A frame is known to be whole once the header of the next one has come. */
static void test_read_needs_two_frames(void) {
    line_t line = line_start(false);
    line_send(&line, tag, 2);
    assert(line.reports == 0);
    line_send(&line, tag, 1);
    assert(line.reports == 1);
    assert(line_reported(&line, tag));
    line_end(&line);
}

static void test_frame_with_other_trailer_is_not_reported(void) {
    line_t line = line_start(false);
    line_send(&line, tag, 1);
    line_send(&line, tag_other_trailer, 1);
    line_send(&line, tag, 2);
    /* No two frames in a row were the same before these last two. */
    assert(line.reports == 0);
    line_send(&line, tag, 1);
    assert(line.reports == 1);
    assert(line_reported(&line, tag));
    line_end(&line);

    /* A tag that sends this trailer in every frame is read with it. */
    line = line_start(false);
    line_send(&line, tag_other_trailer, 3);
    assert(line.reports == 1);
    assert(line_reported(&line, tag_other_trailer));
    line_end(&line);
}

static void test_crc_covers_identification_code(void) {
    for (uint8_t bit = 0; bit < PROTECTED_BITS; bit++) {
        uint8_t damaged[FDXB_DATA_SIZE];
        memcpy(damaged, tag, sizeof(damaged));
        damaged[bit / 8] ^= (uint8_t)(0x80 >> (bit % 8));

        line_t line = line_start(false);
        line_send(&line, damaged, 4);
        assert(line.reports == 0);
        line_end(&line);
    }
}

static void test_control_bits_and_header(void) {
    uint8_t bits[FRAME_BITS];

    for (uint8_t group = 0; group < FDXB_DATA_SIZE; group++) {
        frame_bits(tag, bits);
        bits[HEADER_BITS + 9 * group + 8] = 0;

        line_t line = line_start(false);
        for (uint8_t frame = 0; frame < 4; frame++) {
            line_send_bits(&line, bits, FRAME_BITS);
        }
        assert(line.reports == 0);
        line_end(&line);
    }

    /* Nine zeros before the one, then eleven. */
    for (uint8_t position = 0; position < HEADER_BITS; position += HEADER_BITS - 1) {
        frame_bits(tag, bits);
        bits[position] ^= 1;

        line_t line = line_start(false);
        for (uint8_t frame = 0; frame < 4; frame++) {
            line_send_bits(&line, bits, FRAME_BITS);
        }
        assert(line.reports == 0);
        line_end(&line);
    }
}

/*
 * The interval that ends in the last data bit is read as two bit periods
 * instead of one, in every frame: the 0 before that bit comes out as two 1s.
 * Each frame then has a header and 13 groups with a good CRC, where the last
 * byte is 0x07 instead of 0x05, and one bit more before the next header.
 */
static void test_extra_bit_at_end_of_trailer(void) {
    static const uint8_t tag_trailer_5[FDXB_DATA_SIZE] = {
        0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x05,
    };

    line_t line = line_start(false);
    line_send(&line, tag_trailer_5, 3);
    assert(line.reports == 1);
    assert(line_reported(&line, tag_trailer_5));
    line_end(&line);

    line = line_start(false);
    line.misread = true;
    line.misread_bit = FRAME_BITS - 2;
    line_send(&line, tag_trailer_5, 6);
    assert(line.misreads == 6);
    assert(line.reports == 0);
    line_end(&line);
}

/*
 * An interval that fits no bit starts a new window, also when the bits on both
 * sides of it are right: here a spike splits the interval of a 0.
 */
static void test_bad_interval_starts_new_window(void) {
    uint8_t bits[FRAME_BITS];
    uint16_t sent = 0;
    frame_bits(tag, bits);

    line_t line = line_start(false);
    /* A 0 in the second half of the frame that starts with a rising edge. */
    while (sent < FRAME_BITS / 2 || line.level || bits[sent]) {
        line_send_bits(&line, bits + sent, 1);
        sent++;
    }
    assert(sent < FRAME_BITS - 1);
    line_send_bits(&line, bits + sent, 1);
    sent++;
    line_spike(&line);
    line_send_bits(&line, bits + sent, FRAME_BITS - sent);

    /* The first frame does not count, so two more are not enough. */
    line_send(&line, tag, 2);
    assert(line.reports == 0);
    line_send(&line, tag, 1);
    assert(line.reports == 1);
    assert(line_reported(&line, tag));
    line_end(&line);
}

static void test_decoder_start_drops_candidate(void) {
    line_t line = line_start(false);
    line_send(&line, tag, 2);
    assert(line.reports == 0);
    void *codec = line.codec;

    /* The first frame alone would confirm a frame kept from before. */
    line = (line_t){.codec = codec};
    fdxb.decoder.start(codec, 0);
    line_send(&line, tag, 2);
    assert(line.reports == 0);
    line_send(&line, tag, 1);
    assert(line.reports == 1);
    assert(line_reported(&line, tag));
    line_end(&line);
}

/* The reader starts anywhere in a frame, with the signal either way up. */
static void test_any_start(void) {
    uint8_t bits[FRAME_BITS];
    frame_bits(tag, bits);

    for (uint8_t level = 0; level < 2; level++) {
        for (uint16_t start = 0; start < FRAME_BITS; start++) {
            line_t line = line_start(level != 0);
            line_send_bits(&line, bits + start, FRAME_BITS - start);
            for (uint8_t frame = 0; frame < 5 && line.reports == 0; frame++) {
                line_send(&line, tag, 1);
            }
            assert(line.reports == 1);
            assert(line_reported(&line, tag));
            line_end(&line);
        }
    }
}

static void test_edge_jitter(void) {
    for (uint32_t seed = 1; seed <= 200; seed++) {
        line_t line = line_start(false);
        line.jitter = 7;
        line.jitter_state = seed;
        for (uint8_t frame = 0; frame < 3; frame++) {
            line_send(&line, tag, 1);
        }
        assert(line.reports == 1);
        assert(line_reported(&line, tag));
        line_end(&line);
    }
}

int main(void) {
    assert(fdxb.data_size == FDXB_DATA_SIZE);
    test_t55xx_blocks();
    test_read_needs_two_frames();
    test_frame_with_other_trailer_is_not_reported();
    test_crc_covers_identification_code();
    test_control_bits_and_header();
    test_extra_bit_at_end_of_trailer();
    test_bad_interval_starts_new_window();
    test_decoder_start_drops_candidate();
    test_any_start();
    test_edge_jitter();
    return 0;
}
"""


class TestFdxbCodec(unittest.TestCase):
    def test_firmware_codec(self):
        root = Path(__file__).resolve().parents[3]
        source_root = root / "firmware" / "application" / "src"
        lf_root = source_root / "rfid" / "nfctag" / "lf"
        with tempfile.TemporaryDirectory() as temp_name:
            temp = Path(temp_name)
            (temp / "nrf_pwm.h").write_text(HOST_PWM_HEADER)
            harness = temp / "fdxb_host_test.c"
            harness.write_text(HOST_TEST)
            binary = temp / "fdxb_host_test"
            command = [
                "gcc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{temp}",
                f"-I{source_root / 'rfid' / 'nfctag'}",
                f"-I{lf_root}",
                f"-I{source_root}",
                str(harness),
                str(lf_root / "protocols" / "fdxb.c"),
                str(lf_root / "utils" / "diphase.c"),
                "-o",
                str(binary),
            ]
            subprocess.run(command, cwd=root, check=True)
            subprocess.run([str(binary)], cwd=root, check=True)


if __name__ == "__main__":
    main()
