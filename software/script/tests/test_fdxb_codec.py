#!/usr/bin/env python3
"""Compile the FDX-B firmware codec for the host and exercise it as its reader does."""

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
#define BIT_CYCLES (32)     /* carrier cycles in a bit at RF/32 */
#define FOLD_CYCLES (2 * BIT_CYCLES * FRAME_BITS)

/* As the reader takes them: see lf_fdxb_data.c. */
#define ADC_BUFFER (1928)
#define ADC_GUARD (384)
#define SCAN_BUFFERS (34)   /* buffers in the 500 ms of a scan */
#define FILLED_AFTER (9)    /* buffers until every cell of the fold has a sample */

/* Country code 999, national code 112233, animal flag set. */
static const uint8_t tag[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x00,
};

/*
 * The same tag with other trailers. The CRC does not cover the trailer. With
 * 0x01 the frame has an odd number of zeros, and comes back upside down.
 */
static const uint8_t tag_trailer_01[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x01,
};
static const uint8_t tag_trailer_5a[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x5A, 0x00, 0xC3,
};

/* Country code 0 and national code 0: the frame with the most zeros. */
static const uint8_t zero[FDXB_DATA_SIZE] = {0};

/* Every field at its highest value: the frame with the most ones. */
static const uint8_t full[FDXB_DATA_SIZE] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xB0, 0x57, 0xFF, 0xFF, 0xFF,
};

/* The same with an odd number of zeros. */
static const uint8_t full_trailer_fe[FDXB_DATA_SIZE] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xB0, 0x57, 0xFF, 0xFF, 0xFE,
};

#define TAGS (6)
static const uint8_t *const tags[TAGS] = {tag, tag_trailer_01, tag_trailer_5a, zero, full, full_trailer_fe};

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
 * The signal of a tag as the reader gets it: a sample of the envelope at
 * every carrier cycle, handed over a buffer at a time with the count of
 * carrier cycles at its first sample. Each bit starts with a change of level,
 * and a 0 has another one in its middle. As the reader does, the line leaves
 * out the first samples of each buffer and looks for a frame after each one.
 */
typedef struct {
    bool high[FOLD_CYCLES]; /* the level of the tag at each carrier cycle of two frames */
    int16_t amplitude;      /* the samples of the tag are the base plus or minus this */
    int16_t base;
    uint32_t place;         /* the count of carrier cycles at the next sample */
    uint32_t sent;          /* carrier cycles since the tag started on its frame */

    /* What the signal goes through. */
    uint32_t random;
    int16_t noise;          /* each sample gets up to twice this added or taken off */
    uint8_t burst_blocks;   /* in each buffer, this many stretches of 64 samples */
    int16_t burst;          /* get up to this much added or taken off each sample */
    int16_t wander;         /* the base goes up and down by this much, */
    uint16_t wander_period; /* once in so many carrier cycles */
    uint8_t lost;           /* samples lost at each change of buffer */
    uint16_t buffer;        /* samples in a buffer, ADC_BUFFER unless set */
    bool count_16_bits;     /* the count of carrier cycles wraps at 65536 */

    fdxb_fold fold;
    uint32_t buffers;       /* buffers that went into the fold */
    bool reported;
    uint32_t reported_after;
    uint8_t data[FDXB_DATA_SIZE];
} line_t;

static line_t m_line;

static void line_set_bits(line_t *line, const uint8_t *bits, bool level) {
    for (uint16_t cycle = 0; cycle < FOLD_CYCLES; cycle++) {
        uint8_t bit = bits[cycle / BIT_CYCLES % FRAME_BITS];
        if (cycle % BIT_CYCLES == 0 || (cycle % BIT_CYCLES == BIT_CYCLES / 2 && !bit)) {
            level = !level;
        }
        line->high[cycle] = level;
    }
}

/*
 * A tag that sends `data`, and has sent `sent` carrier cycles of it when the
 * count of carrier cycles is `place`.
 */
static line_t *line_start_bits(const uint8_t *bits, int16_t amplitude, bool level, uint32_t sent, uint32_t place) {
    line_t *line = &m_line;
    memset(line, 0, sizeof(*line));
    line_set_bits(line, bits, level);
    line->amplitude = amplitude;
    line->base = 7000;
    line->sent = sent;
    line->place = place;
    line->buffer = ADC_BUFFER;
    line->random = 1;
    fdxb_fold_start(&line->fold);
    return line;
}

static line_t *line_start_at(const uint8_t *data, int16_t amplitude, bool level, uint32_t sent, uint32_t place) {
    uint8_t bits[FRAME_BITS];
    frame_bits(data, bits);
    return line_start_bits(bits, amplitude, level, sent, place);
}

static line_t *line_start(const uint8_t *data, int16_t amplitude) {
    return line_start_at(data, amplitude, false, 0, 0);
}

static uint32_t line_random(line_t *line) {
    line->random = line->random * 1103515245u + 12345u;
    return line->random >> 16;
}

/* Up to `most` either way. */
static int16_t line_random_in(line_t *line, int16_t most) {
    return (int16_t)((int32_t)(line_random(line) % (2u * (uint32_t)most + 1u)) - most);
}

/* One buffer of samples, and a look for a frame. Without a tag if `silent`. */
static void line_buffer_of(line_t *line, bool silent) {
    static int16_t samples[2048];
    assert(line->buffer <= 2048);
    for (uint16_t i = 0; i < line->buffer; i++) {
        int32_t sample = line->base;
        if (line->wander != 0) {
            int32_t at = (int32_t)((line->sent + i) % line->wander_period);
            int32_t half = line->wander_period / 2;
            sample += line->wander * (2 * (at < half ? at : line->wander_period - at) - half) / half;
        }
        if (!silent) {
            sample += line->high[(line->sent + i) % FOLD_CYCLES] ? line->amplitude : -line->amplitude;
        }
        if (line->noise != 0) {
            sample += line_random_in(line, line->noise) + line_random_in(line, line->noise);
        }
        samples[i] = (int16_t)sample;
    }
    for (uint8_t burst = 0; burst < line->burst_blocks; burst++) {
        uint16_t at = (uint16_t)(ADC_GUARD + line_random(line) % (uint32_t)(line->buffer - ADC_GUARD - 64));
        for (uint16_t i = at; i < at + 64; i++) {
            samples[i] = (int16_t)(samples[i] + line_random_in(line, line->burst));
        }
    }

    uint32_t place = line->count_16_bits ? (uint16_t)line->place : line->place;
    fdxb_fold_add(&line->fold, &samples[ADC_GUARD], (uint16_t)(line->buffer - ADC_GUARD), place + ADC_GUARD);
    line->buffers++;
    line->place += line->buffer + line->lost;
    line->sent += line->buffer + line->lost;

    uint8_t data[FDXB_DATA_SIZE];
    if (!line->reported && fdxb_fold_frame(&line->fold, data)) {
        line->reported = true;
        line->reported_after = line->buffers;
        memcpy(line->data, data, sizeof(data));
    }
}

/* Up to `buffers` more buffers, until a frame is reported. */
static void line_send(line_t *line, uint32_t buffers) {
    for (uint32_t i = 0; i < buffers && !line->reported; i++) {
        line_buffer_of(line, false);
    }
}

static bool line_reported(const line_t *line, const uint8_t *data) {
    return line->reported && memcmp(line->data, data, FDXB_DATA_SIZE) == 0;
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
    const uint32_t zero_blocks[FDXB_T55XX_BLOCK_COUNT] = {
        0x00098090, 0x00201008, 0x04020100, 0x80402010, 0x08040201,
    };
    /* lf fdxb clone --country 1023 --national 274877906943 --animal --extended FFFFFF */
    const uint32_t full_blocks[FDXB_T55XX_BLOCK_COUNT] = {
        0x00098090, 0x003FFFFF, 0xFFFFFFFF, 0xC0407615, 0x7FFFFFFF,
    };

    assert(T5577_FDXB_CONFIG == 0x00098090);
    check_blocks(tag, tag_blocks);
    check_blocks(zero, zero_blocks);
    check_blocks(full, full_blocks);
}

/*
 * A tag with a clean signal is read as soon as every cell of the fold has a
 * sample, and not before: whatever it is sending when the scan starts,
 * whichever way up, whatever the count of carrier cycles is then, and whether
 * its signal is large or small.
 */
static void test_read_from_any_start(void) {
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint8_t level = 0; level < 2; level++) {
            for (uint16_t start = 0; start < 64; start++) {
                /* Every carrier cycle of a bit, in a few bits of either frame. */
                uint32_t sent = (uint32_t)(start % 4) * 1500 + start % 32 + 16 * (start / 32);
                uint32_t place = 3 * start;
                int16_t amplitude = start % 2 ? 6000 : 20;
                line_t *line = line_start_at(tags[which], amplitude, level != 0, sent, place);
                line_send(line, SCAN_BUFFERS);
                assert(line_reported(line, tags[which]));
                assert(line->reported_after == FILLED_AFTER);
            }
        }
    }
}

/* A count of carrier cycles that wraps, at 16 bits or at 32, changes nothing. */
static void test_count_wraps(void) {
    line_t *line = line_start_at(tag_trailer_01, 500, false, 777, 0xFFFFE000u);
    line_send(line, SCAN_BUFFERS);
    assert(line_reported(line, tag_trailer_01));
    assert(line->reported_after == FILLED_AFTER);

    line = line_start_at(tag_trailer_01, 500, false, 777, 60000);
    line->count_16_bits = true;
    line_send(line, SCAN_BUFFERS);
    assert(line_reported(line, tag_trailer_01));
    assert(line->reported_after == FILLED_AFTER);
}

/*
 * The ADC can lose a sample where it changes buffer. The count of carrier
 * cycles at the first sample of each buffer tells where it belongs all the
 * same.
 */
static void test_samples_lost_between_buffers(void) {
    for (uint8_t lost = 1; lost < 4; lost++) {
        line_t *line = line_start(tag_trailer_5a, 500);
        line->lost = lost;
        line_send(line, SCAN_BUFFERS);
        assert(line_reported(line, tag_trailer_5a));
    }
}

/*
 * With buffers of 2048 samples the samples left out at the start of each one
 * are the same cells of the fold every time. No frame is reported from a fold
 * with empty cells, however strong the tag.
 */
static void test_empty_cells_show_no_frame(void) {
    line_t *line = line_start(tag, 6000);
    line->buffer = 2048;
    line_send(line, 4 * SCAN_BUFFERS);
    assert(!line->reported);
    assert(line->fold.empty != 0);
}

/*
 * A tag far weaker than the noise is read once enough samples are in, and
 * what is reported on the way is never anything else.
 */
static void test_weak_tag_in_noise(void) {
    uint32_t read = 0;
    for (uint32_t seed = 1; seed <= 40; seed++) {
        const uint8_t *data = tags[seed % TAGS];
        line_t *line = line_start_at(data, 20, seed & 1, 97 * seed, 1000 * seed);
        line->noise = 40;
        line->random = seed;
        line_send(line, SCAN_BUFFERS);
        if (line->reported) {
            assert(line_reported(line, data));
            assert(line->reported_after > FILLED_AFTER);
            read++;
        }
    }
    assert(read >= 38);
}

/*
 * The level under the signal of the tag is not steady. Its slow changes, far
 * larger than a weak tag, are taken out block by block.
 */
static void test_slow_changes_are_taken_out(void) {
    uint32_t read = 0;
    for (uint32_t seed = 1; seed <= 20; seed++) {
        const uint8_t *data = tags[seed % TAGS];
        line_t *line = line_start_at(data, 22, seed & 1, 41 * seed, 0);
        line->noise = 40;
        line->wander = 600;
        line->wander_period = (uint16_t)(5000 + 331 * seed);
        line->random = seed;
        line_send(line, SCAN_BUFFERS);
        if (line->reported) {
            assert(line_reported(line, data));
            read++;
        }
    }
    assert(read >= 18);
}

/*
 * Something else on the air, a Bluetooth packet for one, shakes the samples
 * for a short while, by far more than a weak tag does. The blocks it falls in
 * are left out, and the tag is read from the others.
 */
static void test_disturbed_blocks_are_left_out(void) {
    uint32_t read = 0;
    for (uint32_t seed = 1; seed <= 20; seed++) {
        const uint8_t *data = tags[seed % TAGS];
        line_t *line = line_start_at(data, 30, seed & 1, 61 * seed, 0);
        line->noise = 40;
        line->burst_blocks = 3;
        line->burst = 8000;
        line->random = seed;
        line_send(line, SCAN_BUFFERS);
        if (line->reported) {
            assert(line_reported(line, data));
            read++;
        }
    }
    assert(read >= 18);
}

/*
 * A strong tag has a large spread in every block. The limit follows, so its
 * blocks are not taken for disturbed ones.
 */
static void test_strong_tag_in_noise(void) {
    line_t *line = line_start(full_trailer_fe, 6500);
    line->noise = 40;
    line_send(line, SCAN_BUFFERS);
    assert(line_reported(line, full_trailer_fe));
    assert(line->reported_after == FILLED_AFTER);
}

/* Noise alone is no tag. */
static void test_noise_is_no_tag(void) {
    for (uint32_t seed = 1; seed <= 300; seed++) {
        line_t *line = line_start(tag, 0);
        line->noise = (int16_t)(5 + 20 * (seed % 5));
        line->random = seed;
        if (seed % 3 == 0) {
            line->burst_blocks = 2;
            line->burst = 5000;
        }
        line_send(line, SCAN_BUFFERS);
        assert(!line->reported);
    }
}

/* Neither is a level that does not change, or one that changes as no frame does. */
static void test_other_signals_are_no_tag(void) {
    uint8_t bits[FRAME_BITS];

    /* No signal at all. */
    line_t *line = line_start(tag, 0);
    line_send(line, SCAN_BUFFERS);
    assert(!line->reported);

    /* All zeros, all ones, and bits that come again every frame but hold no header. */
    for (uint8_t kind = 0; kind < 3; kind++) {
        for (uint8_t i = 0; i < FRAME_BITS; i++) {
            bits[i] = kind == 0 ? 0 : kind == 1 ? 1 : (i * 7 + i / 5) % 3 == 0;
        }
        line = line_start_bits(bits, 3000, false, 0, 0);
        line_send(line, SCAN_BUFFERS);
        assert(!line->reported);
    }
}

/* The CRC covers the identification code: a frame with one of its bits turned over is none. */
static void test_crc_covers_identification_code(void) {
    for (uint8_t bit = 0; bit < PROTECTED_BITS; bit++) {
        uint8_t data[FDXB_DATA_SIZE];
        memcpy(data, tag, sizeof(data));
        data[bit / 8] ^= (uint8_t)(0x80 >> (bit % 8));
        line_t *line = line_start(data, 3000);
        line_send(line, 2 * FILLED_AFTER);
        assert(!line->reported);
    }
}

/* A frame needs its header and all its control bits. */
static void test_control_bits_and_header(void) {
    uint8_t bits[FRAME_BITS];
    for (uint8_t wrong = 0; wrong < FRAME_BITS; wrong++) {
        bool control = wrong >= HEADER_BITS && (wrong - HEADER_BITS) % 9 == 8;
        if (wrong >= HEADER_BITS && !control) {
            continue;
        }
        frame_bits(tag, bits);
        bits[wrong] ^= 1;
        line_t *line = line_start_bits(bits, 3000, false, 0, 0);
        line_send(line, 2 * FILLED_AFTER);
        assert(!line->reported);
    }
}

/*
 * Nothing checks the trailer, so its bits need larger steps than the others.
 * Tags at the limit of what is read are read with the right trailer or not
 * at all.
 */
static void test_trailer_is_right_or_not_read(void) {
    uint32_t read = 0;
    for (uint32_t seed = 1; seed <= 400; seed++) {
        uint8_t data[FDXB_DATA_SIZE];
        memcpy(data, tag, sizeof(data));
        line_t *line = line_start_at(data, 0, false, 0, 0);
        data[10] = (uint8_t)line_random(line);
        data[11] = (uint8_t)(seed * 37);
        data[12] = (uint8_t)(seed * 101 >> 3);
        line = line_start_at(data, (int16_t)(12 + 2 * (seed % 4)), seed & 1, 53 * seed, 0);
        line->noise = 40;
        line->random = seed;
        line_send(line, SCAN_BUFFERS);
        if (line->reported) {
            assert(line_reported(line, data));
            read++;
        }
    }
    assert(read >= 200);
}

/*
 * The counts of the cells are 8 bits wide and are all halved when one is
 * full. The fold goes on telling the tag, and none of its cells gets empty.
 */
static void test_counts_are_halved(void) {
    line_t *line = line_start(tag_trailer_01, 30);
    line->noise = 40;
    for (uint32_t i = 0; i < 4000; i++) {
        line->reported = false;
        line_buffer_of(line, false);
        if (i >= SCAN_BUFFERS) {
            assert(line_reported(line, tag_trailer_01));
            assert(line->fold.empty == 0);
        }
    }
    uint8_t most = 0;
    for (uint16_t cell = 0; cell < FDXB_FOLD_CELLS; cell++) {
        assert(line->fold.count[cell] != 0);
        if (line->fold.count[cell] > most) {
            most = line->fold.count[cell];
        }
    }
    /* 4000 buffers add to each cell some 750 times. */
    assert(most >= 128);
}

/*
 * A fold made by hand, so that the size of every step is known: one sample in
 * each cell, the tag at plus or minus 1000, and its frame starting at bit
 * `first` of the fold. In the half of the fold that holds no tag every step
 * is 400. The step where bit `weak` of the frame starts is `step` instead of
 * the 8000 of the others, unless `weak` is negative.
 */
#define FOLD_BIT_CELLS (8)

static void fold_by_hand(fdxb_fold *fold, const uint8_t *data, uint8_t first, int16_t weak, int32_t step) {
    uint8_t bits[FRAME_BITS];
    frame_bits(data, bits);
    uint16_t zeros = 0;
    for (uint8_t i = 0; i < FRAME_BITS; i++) {
        zeros += !bits[i];
    }
    /* Whether the frame comes back upside down. */
    bool turned = zeros % 2;

    fdxb_fold_start(fold);
    bool level = false;
    for (uint16_t bit = 0; bit < 2 * FRAME_BITS; bit++) {
        uint16_t cell = (uint16_t)((first + bit) % (2 * FRAME_BITS) * FOLD_BIT_CELLS);
        /* The second time, the noise is the other way up than the tag is. */
        int32_t noise = (bit < FRAME_BITS || turned) ? 100 : -100;
        level = !level;
        for (uint8_t i = 0; i < FOLD_BIT_CELLS; i++) {
            if (i == FOLD_BIT_CELLS / 2 && !bits[bit % FRAME_BITS]) {
                level = !level;
            }
            int32_t value = level ? 1000 : -1000;
            if (i < 2) {
                /* The two cells after the start of a bit. */
                value += noise;
            }
            fold->sum[(cell + i) % FDXB_FOLD_CELLS] = 256 * value;
        }
    }
    if (weak >= 0) {
        for (uint8_t half = 0; half < 2; half++) {
            uint16_t cell = (uint16_t)((first + weak + half * FRAME_BITS) % (2 * FRAME_BITS) * FOLD_BIT_CELLS);
            /* The level after the change, from the cell that follows the two. */
            bool up = fold->sum[(cell + 2) % FDXB_FOLD_CELLS] > 0;
            int32_t noise = (half == 0 || turned) ? 100 : -100;
            for (uint8_t i = 0; i < 4; i++) {
                int32_t value = (i < 2) == up ? -step / 8 : step / 8;
                fold->sum[(cell + FDXB_FOLD_CELLS - 2 + i) % FDXB_FOLD_CELLS] = 256 * (value + (i < 2 ? 0 : noise));
            }
        }
    }
    memset(fold->count, 1, sizeof(fold->count));
    fold->empty = 0;
}

static bool fold_shows(const fdxb_fold *fold, const uint8_t *data) {
    uint8_t found[FDXB_DATA_SIZE];
    if (!fdxb_fold_frame(fold, found)) {
        return false;
    }
    assert(memcmp(found, data, FDXB_DATA_SIZE) == 0);
    return true;
}

/*
 * Every step has to stand out of the noise: its square more than twice the
 * mean square of the steps in the half without the tag, which are 400 here,
 * so more than 565. The steps at both ends of each bit of the trailer need 9
 * times that mean square, more than 1200: the 28 steps from the start of bit
 * 101 of the frame to the start of the next frame.
 */
static void test_steps_must_stand_out(void) {
    static fdxb_fold fold;
    static const uint8_t firsts[4] = {0, 1, 77, 255};
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint8_t i = 0; i < 4; i++) {
            fold_by_hand(&fold, tags[which], firsts[i], -1, 0);
            assert(fold_shows(&fold, tags[which]));

            for (int16_t weak = 0; weak < FRAME_BITS; weak++) {
                bool trailer = weak == 0 || weak >= 101;
                fold_by_hand(&fold, tags[which], firsts[i], weak, trailer ? 1200 : 560);
                assert(!fold_shows(&fold, tags[which]));
                fold_by_hand(&fold, tags[which], firsts[i], weak, trailer ? 1208 : 568);
                assert(fold_shows(&fold, tags[which]));
            }
        }
    }
}

/*
 * No frame is reported from a fold with an empty cell, also where the cell
 * is one that no step is made from.
 */
static void test_empty_cell_by_hand(void) {
    static fdxb_fold fold;
    fold_by_hand(&fold, tag, 0, -1, 0);
    assert(fold_shows(&fold, tag));
    fold.sum[3] = 0;
    fold.count[3] = 0;
    fold.empty = 1;
    assert(!fold_shows(&fold, tag));
}

/*
 * When a count is full all are halved, a count of 1 stays, and each cell
 * keeps its mean.
 */
static void test_halving_keeps_the_means(void) {
    static fdxb_fold fold;
    static const int16_t samples[64] = {0};
    fold_by_hand(&fold, tag_trailer_01, 9, -1, 0);
    for (uint16_t cell = 0; cell < FDXB_FOLD_CELLS; cell++) {
        uint8_t count = (uint8_t)(1 + cell % 7);
        fold.sum[cell] *= count;
        fold.count[cell] = count;
    }
    fold.sum[32] = fold.sum[32] / fold.count[32] * 255;
    fold.count[32] = 255;
    assert(fold_shows(&fold, tag_trailer_01));

    /* A block of 64 samples, all the same, on cells 32 to 47: the full one first. */
    fdxb_fold before = fold;
    fdxb_fold_add(&fold, samples, 64, 4 * 32);
    assert(fold.empty == 0);
    for (uint16_t cell = 0; cell < FDXB_FOLD_CELLS; cell++) {
        bool added = cell >= 32 && cell < 48;
        uint8_t half = (uint8_t)((before.count[cell] + 1) / 2);
        assert(fold.count[cell] == half + (added ? 1 : 0));
        assert(fold.sum[cell] / half == before.sum[cell] / before.count[cell]);
    }
    assert(fold.count[32] == 129);
    assert(fold_shows(&fold, tag_trailer_01));
}

/* A new scan starts from nothing: what the last one saw is gone. */
static void test_fold_start_drops_samples(void) {
    line_t *line = line_start(tag_trailer_5a, 3000);
    line_send(line, SCAN_BUFFERS);
    assert(line_reported(line, tag_trailer_5a));
    for (uint8_t i = 0; i < 20; i++) {
        line_buffer_of(line, false);
    }

    fdxb_fold fold = line->fold;
    line = line_start(zero, 20);
    line->fold = fold;
    fdxb_fold_start(&line->fold);
    assert(line->fold.empty == FDXB_FOLD_CELLS);
    line_send(line, SCAN_BUFFERS);
    assert(line_reported(line, zero));
    assert(line->reported_after == FILLED_AFTER);
}

/* Fewer samples than a block, or none, add nothing. */
static void test_short_buffers(void) {
    static const int16_t samples[70] = {0};
    fdxb_fold fold;
    fdxb_fold_start(&fold);
    for (uint16_t length = 0; length < 64; length++) {
        fdxb_fold_add(&fold, samples, length, length);
    }
    assert(fold.empty == FDXB_FOLD_CELLS);
    /* 64 samples from a place 3 cycles before a cell are one block short of a whole one. */
    fdxb_fold_add(&fold, samples, 66, 1);
    assert(fold.empty == FDXB_FOLD_CELLS);
    fdxb_fold_add(&fold, samples, 67, 1);
    assert(fold.empty == FDXB_FOLD_CELLS - 16);

    uint8_t data[FDXB_DATA_SIZE];
    assert(!fdxb_fold_frame(&fold, data));
}

int main(void) {
    test_t55xx_blocks();
    test_read_from_any_start();
    test_count_wraps();
    test_samples_lost_between_buffers();
    test_empty_cells_show_no_frame();
    test_weak_tag_in_noise();
    test_slow_changes_are_taken_out();
    test_disturbed_blocks_are_left_out();
    test_strong_tag_in_noise();
    test_noise_is_no_tag();
    test_other_signals_are_no_tag();
    test_crc_covers_identification_code();
    test_control_bits_and_header();
    test_trailer_is_right_or_not_read();
    test_counts_are_halved();
    test_steps_must_stand_out();
    test_empty_cell_by_hand();
    test_halving_keeps_the_means();
    test_fold_start_drops_samples();
    test_short_buffers();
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
                "-o",
                str(binary),
            ]
            subprocess.run(command, cwd=root, check=True)
            subprocess.run([str(binary)], cwd=root, check=True)


if __name__ == "__main__":
    main()
