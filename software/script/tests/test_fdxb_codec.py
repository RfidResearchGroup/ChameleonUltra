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
#define FRAME_CYCLES (2 * HALF_BIT * FRAME_BITS)
#define SCAN_FRAMES (16)    /* frames in the 500 ms of a scan */

/* Country code 999, national code 112233, animal flag set. */
static const uint8_t tag[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x00,
};

/* The same tag with other trailers. The CRC does not cover the trailer. */
static const uint8_t tag_trailer_01[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x01,
};
static const uint8_t tag_trailer_03[FDXB_DATA_SIZE] = {
    0x96, 0x6D, 0x80, 0x00, 0x03, 0x9F, 0x00, 0x01, 0x12, 0x3B, 0x00, 0x00, 0x03,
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

#define TAGS (5)
static const uint8_t *const tags[TAGS] = {tag, tag_trailer_01, tag_trailer_5a, zero, full};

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
 * carrier cycles between two rising edges as the reader counts them: the
 * difference of a count that runs on, in 16 bits. The count starts when the
 * line does, so the first value is the time of the first edge. As in the
 * reader, the line ends with the first frame that is reported.
 */
typedef struct {
    void *codec;
    bool level;
    uint32_t now;         /* carrier cycles since the line started */
    uint32_t last_edge;   /* when the last edge came that the decoder was given */
    uint32_t frame;       /* frames sent */
    uint32_t bits_sent;

    /* What the signal goes through. */
    uint32_t random;
    uint8_t jitter;        /* each edge comes up to this many cycles early or late */
    uint8_t early;         /* an edge two bits after the last one comes this many cycles early */
    uint8_t late;          /* an edge one bit after the last one comes this many cycles late */
    uint32_t last_rise;    /* when the level last rose */
    uint8_t step;          /* the reader tells the time of an edge in steps of this many cycles */
    uint8_t noise_every;   /* after every so many edges of the tag comes one of noise, */
    uint8_t noise_first;   /* noise_first carrier cycles after the bit or half bit started, */
    uint8_t noise_span;    /* then one cycle more each time, noise_span cycles in turn */
    uint32_t tag_edges;
    uint32_t noise_at;     /* one edge of noise comes at this time */
    uint16_t lose_one_in;  /* each edge is lost with a chance of one in this many */
    uint32_t quiet_period; /* every quiet_period cycles, edges are lost for quiet_length */
    uint32_t quiet_length;
    uint32_t noise_given;  /* edges of noise so far, three in each quiet stretch */
    uint32_t gap_start;    /* no edge is seen from gap_start to gap_end */
    uint32_t gap_end;
    bool lose_bit_start;   /* the edge where lose_bit starts is lost in the first lose_frames frames */
    uint8_t lose_bit;
    uint32_t lose_frames;
    int lost;              /* edges lost that way */

    bool reported;
    uint32_t reported_after; /* bits sent when the frame was reported */
    uint8_t data[FDXB_DATA_SIZE];
} line_t;

/* The first edge of noise comes before the first edge of the tag. */
#define LINE_START (1000)

/* The tag starts `cycles` carrier cycles after LINE_START. */
static line_t line_start_at(bool level, uint32_t cycles) {
    line_t line = {.level = level, .now = LINE_START + cycles};
    line.codec = fdxb.alloc();
    assert(line.codec != NULL);
    fdxb.decoder.start(line.codec, 0);
    return line;
}

static line_t line_start(bool level) {
    return line_start_at(level, 0);
}

static void line_end(line_t *line) {
    fdxb.free(line->codec);
}

static uint32_t line_random(line_t *line) {
    line->random = line->random * 1103515245u + 12345u;
    return line->random >> 16;
}

static void line_edge(line_t *line, uint32_t time) {
    if (line->reported) {
        return;
    }
    if (line->step != 0) {
        time -= time % line->step;
    }
    if (fdxb.decoder.feed(line->codec, (uint16_t)(time - line->last_edge))) {
        line->reported = true;
        line->reported_after = line->bits_sent;
        memcpy(line->data, fdxb.get_data(line->codec), FDXB_DATA_SIZE);
    }
    line->last_edge = time;
}

/* The edges of noise in the quiet stretches that come before `time`. */
static void line_noise(line_t *line, uint32_t time) {
    static const uint16_t noise[3] = {20, 127, 231};
    while (line->quiet_period != 0) {
        uint32_t stretch = line->noise_given / 3;
        uint32_t at = LINE_START + stretch * line->quiet_period + noise[line->noise_given % 3];
        if (at >= time) {
            return;
        }
        line_edge(line, at);
        line->noise_given++;
    }
}

static void line_half_bit(line_t *line, bool level, bool lose) {
    if (level && !line->level) {
        uint32_t time = line->now;
        if (lose) {
            line->lost++;
        }
        if (line->lose_one_in != 0 && line_random(line) % line->lose_one_in == 0) {
            lose = true;
        }
        if (line->quiet_period != 0 && (time - LINE_START) % line->quiet_period < line->quiet_length) {
            lose = true;
        }
        if (time >= line->gap_start && time < line->gap_end) {
            lose = true;
        }
        line_noise(line, time);
        if (line->noise_at != 0 && line->noise_at < time) {
            line_edge(line, line->noise_at);
            line->noise_at = 0;
        }
        if (!lose) {
            if (line->jitter != 0) {
                time += line_random(line) % (2u * line->jitter + 1u);
                time -= line->jitter;
            }
            if (line->now - line->last_rise == 4 * HALF_BIT) {
                time -= line->early;
            } else if (line->now - line->last_rise == 2 * HALF_BIT) {
                time += line->late;
            }
            line_edge(line, time);
            line->tag_edges++;
            if (line->noise_every != 0 && line->tag_edges % line->noise_every == 0) {
                line_edge(line, line->now + line->noise_first + line->tag_edges / line->noise_every % line->noise_span);
            }
        }
        line->last_rise = line->now;
    }
    line->level = level;
    line->now += HALF_BIT;
}

static void line_send_bits(line_t *line, const uint8_t *bits, uint16_t first, uint16_t count) {
    for (uint16_t i = first; i < first + count; i++) {
        bool lose = line->lose_bit_start && i == line->lose_bit && line->frame < line->lose_frames;
        line_half_bit(line, !line->level, lose);
        line_half_bit(line, bits[i] ? line->level : !line->level, false);
        line->bits_sent++;
    }
}

static void line_send(line_t *line, const uint8_t *data, uint8_t frames) {
    uint8_t bits[FRAME_BITS];
    frame_bits(data, bits);
    for (uint8_t i = 0; i < frames; i++) {
        line_send_bits(line, bits, 0, FRAME_BITS);
        line->frame++;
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
 * A bit of the trailer needs five votes and gets one from each pass of the
 * frame, so no tag is reported within four frames. It is reported within six,
 * wherever in the frame the line starts, whichever way up the signal is and
 * whatever the count of carrier cycles is at the first edge.
 */
static void test_read_from_any_start(void) {
    for (uint8_t which = 0; which < TAGS; which++) {
        uint8_t bits[FRAME_BITS];
        frame_bits(tags[which], bits);

        for (uint8_t level = 0; level < 2; level++) {
            for (uint16_t start = 0; start < FRAME_BITS; start++) {
                line_t line = line_start_at(level != 0, 5 * start);
                line_send_bits(&line, bits, start, FRAME_BITS - start);
                line_send(&line, tags[which], 6);
                assert(line_reported(&line, tags[which]));
                assert(line.reported_after > 4 * FRAME_BITS);
                assert(line.reported_after <= 6 * FRAME_BITS);
                line_end(&line);
            }
        }
    }
}

/*
 * The count of carrier cycles starts 2 half bits before the first edge here.
 * That start is no edge: the first edge shows no bit.
 */
static void test_first_edge_shows_no_bit(void) {
    line_t line = line_start(false);
    line.now = 2 * HALF_BIT + 8;
    line_send(&line, tag, 6);
    assert(line_reported(&line, tag));
    line_end(&line);
}

/*
 * A bit is taken once it has three more votes for one value than for the
 * other. `tag` and `zero` have the same trailer, which gets a vote from every
 * frame here, and differ in other bits.
 */
static void test_bit_needs_three_votes(void) {
    /* Never more than one vote apart. */
    line_t line = line_start(false);
    for (uint8_t i = 0; i < SCAN_FRAMES; i++) {
        line_send(&line, tag, 1);
        line_send(&line, zero, 1);
    }
    assert(!line.reported);
    line_end(&line);

    /* Two more votes for `tag`, then three. */
    line = line_start(false);
    line_send(&line, tag, 1);
    line_send(&line, zero, 1);
    line_send(&line, tag, 1);
    line_send(&line, zero, 1);
    line_send(&line, tag, 2);
    assert(!line.reported);
    line_send(&line, tag, 1);
    assert(line_reported(&line, tag));
    line_end(&line);
}

/*
 * No more than seven votes are counted for a bit, so that a signal that
 * changes is followed: after any number of frames with a bit the other way,
 * ten frames give the three votes. The first frames have a bad CRC here.
 */
static void test_votes_are_counted_up_to_seven(void) {
    /* The first bit of `tag` is 1 and the second is 0. */
    for (uint8_t bit = 0; bit < 2; bit++) {
        uint8_t other[FDXB_DATA_SIZE];
        memcpy(other, tag, sizeof(other));
        other[0] ^= (uint8_t)(0x80 >> bit);
        assert(((tag[0] >> (7 - bit)) & 1) != bit);

        line_t line = line_start(false);
        line_send(&line, other, 12);
        line_send(&line, tag, 9);
        assert(!line.reported);
        line_send(&line, tag, 1);
        assert(line_reported(&line, tag));
        line_end(&line);
    }
}

/* Nothing but the votes tells what the trailer is. */
static void test_trailer_bit_needs_five_votes(void) {
    /* A bit of the trailer is 1 in the first frame, then 0. */
    for (uint8_t bit = PROTECTED_BITS; bit < 8 * FDXB_DATA_SIZE; bit++) {
        uint8_t other[FDXB_DATA_SIZE];
        memcpy(other, tag, sizeof(other));
        other[bit / 8] ^= (uint8_t)(0x80 >> (bit % 8));

        line_t line = line_start(false);
        line_send(&line, other, 1);
        /* Five votes for 0 and one for 1: enough for a bit before the trailer. */
        line_send(&line, tag, 5);
        assert(!line.reported);
        line_send(&line, tag, 2);
        assert(line_reported(&line, tag));
        line_end(&line);
    }

    /* The last data bit is 1 in more frames: each 1 takes a 0 to make up for. */
    for (uint8_t ones = 2; ones <= 4; ones++) {
        line_t line = line_start(false);
        line_send(&line, tag_trailer_01, ones);
        line_send(&line, tag, ones + 4);
        assert(!line.reported);
        line_send(&line, tag, 2);
        assert(line_reported(&line, tag));
        line_end(&line);
    }
}

/*
 * The edge where the last data bit of the trailer starts is lost. The two 0s
 * at the end of the trailer data then look like two 1s, in a frame with a
 * header, 13 groups and a good CRC: the same tag with a trailer that ends in
 * 0x03.
 */
static void test_lost_edge_in_trailer(void) {
    for (uint8_t passes = 1; passes <= 4; passes++) {
        line_t line = line_start(true);
        line.lose_bit_start = true;
        line.lose_bit = FRAME_BITS - 2;
        line.lose_frames = passes;
        line_send(&line, tag, 2 * passes + 4);
        assert(line.lost == passes);
        assert(!line.reported);
        line_send(&line, tag, 2);
        assert(line_reported(&line, tag));
        line_end(&line);
    }

    /*
     * A signal that loses this edge in every pass has the rising edges of the
     * tag with that other trailer, so it is read as that tag.
     */
    line_t line = line_start(true);
    line.lose_bit_start = true;
    line.lose_bit = FRAME_BITS - 2;
    line.lose_frames = SCAN_FRAMES;
    line_send(&line, tag, 6);
    assert(line_reported(&line, tag_trailer_03));
    line_end(&line);
}

/*
 * Two edges of the tag are 2, 3 or 4 half bits apart. Two that are 5 apart
 * because the edge between them was lost, or 1 apart because one of them is
 * noise, show no bits. The bits there go without a vote in those frames and
 * get no wrong one, so each such frame takes one more to make up for, not two.
 */
static void test_other_intervals_show_no_bits(void) {
    for (uint8_t passes = 1; passes <= 3; passes++) {
        /*
         * The edge where bit 118 starts, in the trailer, comes 2 half bits
         * after the last edge and 3 before the next. The last edge comes 3
         * carrier cycles late, so the two are 77 cycles apart, fewer than the
         * 80 of 5 half bits.
         */
        line_t line = line_start(false);
        line.late = 3;
        line.lose_bit_start = true;
        line.lose_bit = 118;
        line.lose_frames = passes;
        line_send(&line, tag, passes + 4);
        assert(line.lost == passes);
        assert(!line.reported);
        line_send(&line, tag, 2);
        assert(line_reported(&line, tag));
        line_end(&line);

        /*
         * An edge of noise in the middle of bit 101, half a bit after the
         * edge where it starts and half a bit before the next one.
         */
        line = line_start(true);
        for (uint8_t frame = 0; frame < passes; frame++) {
            line.noise_at = line.now + (2 * 101 + 1) * HALF_BIT;
            line_send(&line, tag, 1);
            assert(line.noise_at == 0);
        }
        line_send(&line, tag, 4);
        assert(!line.reported);
        line_send(&line, tag, 2);
        assert(line_reported(&line, tag));
        line_end(&line);
    }
}

static void test_crc_covers_identification_code(void) {
    for (uint8_t bit = 0; bit < PROTECTED_BITS; bit++) {
        uint8_t damaged[FDXB_DATA_SIZE];
        memcpy(damaged, tag, sizeof(damaged));
        damaged[bit / 8] ^= (uint8_t)(0x80 >> (bit % 8));

        line_t line = line_start(false);
        line_send(&line, damaged, SCAN_FRAMES);
        assert(!line.reported);
        line_end(&line);
    }
}

static void test_control_bits_and_header(void) {
    uint8_t bits[FRAME_BITS];

    for (uint8_t group = 0; group < FDXB_DATA_SIZE; group++) {
        frame_bits(tag, bits);
        bits[HEADER_BITS + 9 * group + 8] = 0;

        line_t line = line_start(false);
        for (uint8_t frame = 0; frame < SCAN_FRAMES; frame++) {
            line_send_bits(&line, bits, 0, FRAME_BITS);
        }
        assert(!line.reported);
        line_end(&line);
    }

    /* Nine zeros before the one, then eleven. */
    for (uint8_t position = 0; position < HEADER_BITS; position += HEADER_BITS - 1) {
        frame_bits(tag, bits);
        bits[position] ^= 1;

        line_t line = line_start(false);
        for (uint8_t frame = 0; frame < SCAN_FRAMES; frame++) {
            line_send_bits(&line, bits, 0, FRAME_BITS);
        }
        assert(!line.reported);
        line_end(&line);
    }
}

/* Edges are lost here and there, as from a tag that is far away. */
static void test_lost_edges(void) {
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint32_t seed = 1; seed <= 40; seed++) {
            line_t line = line_start(seed % 2 != 0);
            line.random = seed;
            line.lose_one_in = 64;
            line_send(&line, tags[which], SCAN_FRAMES);
            assert(line_reported(&line, tags[which]));
            line_end(&line);

            /*
             * With one edge in eight lost not every scan reads the tag. Those
             * here that do read it right.
             */
            line = line_start(seed % 2 != 0);
            line.random = seed;
            line.lose_one_in = 8;
            line_send(&line, tags[which], SCAN_FRAMES);
            assert(!line.reported || line_reported(&line, tags[which]));
            line_end(&line);
        }
    }
}

/*
 * Every 3000 carrier cycles the signal is lost for 430, and three edges of
 * noise come instead, as with Bluetooth advertising on but more often. No
 * pass of the frame, which is 4096 cycles, gets through whole.
 */
static void test_quiet_stretches(void) {
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint8_t level = 0; level < 2; level++) {
            line_t line = line_start(level != 0);
            line.quiet_period = 3000;
            line.quiet_length = 430;
            line_send(&line, tags[which], 10);
            assert(line_reported(&line, tags[which]));
            line_end(&line);
        }
    }
}

/*
 * Each edge comes up to 6 carrier cycles early or late, so the edges of a grid
 * point spread over 13 of the 16 cycles between two grid points.
 */
static void test_edge_jitter(void) {
    for (uint32_t seed = 1; seed <= 200; seed++) {
        line_t line = line_start_at(false, seed);
        line.random = seed;
        line.jitter = 6;
        line_send(&line, tag_trailer_5a, 10);
        assert(line_reported(&line, tag_trailer_5a));
        line_end(&line);
    }
}

/*
 * When an edge comes depends on the bits before it. Here it comes 5 carrier
 * cycles early after the longest time without an edge, and 5 late after the
 * shortest: the edges of a grid point come in three cycles that are 5 apart,
 * and 6 from those of the next grid point. Each tag has its own share of the
 * three, and the count of carrier cycles is anything at the first edge.
 */
static void test_edge_delay_depends_on_bits(void) {
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint8_t level = 0; level < 2; level++) {
            for (uint8_t cycles = 0; cycles < 2 * HALF_BIT; cycles++) {
                line_t line = line_start_at(level != 0, cycles);
                line.early = 5;
                line.late = 5;
                line_send(&line, tags[which], 6);
                assert(line_reported(&line, tags[which]));
                line_end(&line);
            }
        }
    }

    /*
     * With that, each edge comes up to 1 cycle early or late. The cycles on
     * either side of the three have few edges at first, the 3 cycles between
     * the edges of two grid points none.
     */
    for (uint32_t seed = 1; seed <= 200; seed++) {
        line_t line = line_start_at(false, seed);
        line.random = seed;
        line.early = 5;
        line.late = 5;
        line.jitter = 1;
        line_send(&line, tag, 10);
        assert(line_reported(&line, tag));
        line_end(&line);
    }
}

/*
 * A reader that looks at the signal once in four carrier cycles tells the
 * time of an edge in steps of four. Here each edge comes up to 5 cycles early
 * or late as well: there are edges in each of the four cycles of a half bit
 * that such a reader can tell, the fewest on either side of the bound.
 */
static void test_edge_times_in_steps_of_four(void) {
    for (uint32_t seed = 1; seed <= 200; seed++) {
        line_t line = line_start_at(false, seed);
        line.random = seed;
        line.step = 4;
        line.jitter = 5;
        line_send(&line, tag_trailer_5a, 10);
        assert(line_reported(&line, tag_trailer_5a));
        line_end(&line);
    }
}

/*
 * After every twelfth edge of the tag comes an edge of noise, each in another
 * carrier cycle of the half bit than the last. The tag has no edges in those
 * cycles, so the noise is left out and the tag is read as fast as without it.
 */
static void test_noise_between_edges_is_left_out(void) {
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint8_t cycles = 0; cycles < HALF_BIT; cycles++) {
            line_t line = line_start_at(false, cycles);
            line_send(&line, tags[which], 1);
            line.noise_every = 12;
            line.noise_first = 3;
            line.noise_span = 11;
            line_send(&line, tags[which], 5);
            assert(line_reported(&line, tags[which]));
            line_end(&line);
        }
    }

    /*
     * The edges of a grid point come in three cycles that are 5 apart, as in
     * test_edge_delay_depends_on_bits, and the noise in the 5 cycles between
     * them and the edges of the next grid point. Those cycles still count as
     * having no edges when the bound is placed.
     */
    for (uint8_t which = 0; which < TAGS; which++) {
        for (uint8_t cycles = 0; cycles < HALF_BIT; cycles++) {
            line_t line = line_start_at(false, cycles);
            line.early = 5;
            line.late = 5;
            line_send(&line, tags[which], 1);
            line.noise_every = 48;
            line.noise_first = 6;
            line.noise_span = 5;
            line_send(&line, tags[which], 5);
            assert(line_reported(&line, tags[which]));
            line_end(&line);
        }
    }
}

/*
 * The place in the frame comes from the count of carrier cycles, so the
 * passes need not follow each other: three before a gap and two after it
 * make five. The gap is longer than the 65536 cycles a 16-bit count holds.
 */
static void test_place_is_kept_over_a_gap(void) {
    line_t line = line_start(false);
    line.gap_start = LINE_START + 3 * FRAME_CYCLES + 700;
    line.gap_end = line.gap_start + 20 * FRAME_CYCLES + 1234;
    line_send(&line, tag_trailer_5a, 3 + 21);
    assert(!line.reported);
    line_send(&line, tag_trailer_5a, 3);
    assert(line_reported(&line, tag_trailer_5a));
    line_end(&line);
}

/*
 * The grid points come again in every frame, so two edges can be 2 to 4 of
 * them apart with a frame between them, and show nothing. This tag has an odd
 * number of zeros: its signal is the other way up in every other frame, and
 * such a pair would vote for the wrong bits.
 */
static void test_edges_a_frame_apart_show_no_bits(void) {
    /* Then with an edge of noise shortly before the second one, which is left out. */
    for (uint8_t noise = 0; noise < 2; noise++) {
        line_t line = line_start(false);
        line.gap_start = LINE_START + 3 * FRAME_CYCLES + 8;
        line.gap_end = line.gap_start + FRAME_CYCLES - 4 * HALF_BIT;
        line.noise_at = noise != 0 ? line.gap_end - 4 : 0;
        line_send(&line, tag_trailer_01, 7);
        assert(line.noise_at == 0);
        assert(!line.reported);
        line_send(&line, tag_trailer_01, 1);
        assert(line_reported(&line, tag_trailer_01));
        line_end(&line);
    }
}

static void test_noise_is_no_tag(void) {
    static const uint8_t bit_times[3] = {2 * HALF_BIT, 3 * HALF_BIT, 4 * HALF_BIT};

    for (uint8_t kind = 0; kind < 4; kind++) {
        for (uint32_t seed = 1; seed <= 5; seed++) {
            line_t line = line_start(false);
            line.random = seed;
            for (uint32_t i = 0; i < 100000; i++) {
                uint32_t random = line_random(&line);
                uint16_t interval;
                if (kind == 0) {
                    /* Any time. */
                    interval = (uint16_t)(1 + random % 120);
                } else if (kind == 1) {
                    /* On the grid. */
                    interval = (uint16_t)(HALF_BIT * (1 + random % 6));
                } else {
                    /* The times between the edges of a tag, in any order. */
                    interval = bit_times[random % 3];
                    if (kind == 3) {
                        interval = (uint16_t)(interval + (random >> 8) % 9 - 4);
                    }
                }
                assert(!fdxb.decoder.feed(line.codec, interval));
            }
            line_end(&line);
        }
    }
}

static void test_decoder_start_drops_votes(void) {
    line_t line = line_start(false);
    line_send(&line, tag_trailer_01, 4);
    assert(!line.reported);
    void *codec = line.codec;

    /* With the votes of those four frames, six more would not be enough. */
    line = (line_t){.codec = codec, .now = LINE_START};
    fdxb.decoder.start(codec, 0);
    line_send(&line, tag, 6);
    assert(line_reported(&line, tag));
    line_end(&line);
}

int main(void) {
    assert(fdxb.data_size == FDXB_DATA_SIZE);
    test_t55xx_blocks();
    test_read_from_any_start();
    test_first_edge_shows_no_bit();
    test_bit_needs_three_votes();
    test_votes_are_counted_up_to_seven();
    test_trailer_bit_needs_five_votes();
    test_lost_edge_in_trailer();
    test_other_intervals_show_no_bits();
    test_crc_covers_identification_code();
    test_control_bits_and_header();
    test_lost_edges();
    test_quiet_stretches();
    test_edge_jitter();
    test_edge_delay_depends_on_bits();
    test_edge_times_in_steps_of_four();
    test_noise_between_edges_is_left_out();
    test_place_is_kept_over_a_gap();
    test_edges_a_frame_apart_show_no_bits();
    test_noise_is_no_tag();
    test_decoder_start_drops_votes();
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
