#include "fdxb.h"

#include <stdlib.h>
#include <string.h>

#include "t55xx.h"
#include "tag_base_type.h"

/*
 * FDX-B animal tag protocol (ISO 11784/11785)
 * Differential Biphase (inverted), RF/32, 128 bits total, 134.2 kHz carrier
 *
 * Frame layout, in the order sent:
 *   Bits   0-10  : Header, ten zeros then a one
 *   Bits  11-127 : 13 groups of 8 data bits and a control bit that is always 1
 *
 * The control bits keep ten zeros in a row from showing up anywhere but in
 * the header. See fdxb.h for the 13 data bytes.
 *
 * Reference: Proxmark3 cmdlffdxb.c
 */

#define FDXB_RAW_SIZE (128)
#define FDXB_HEADER_BITS (11)
#define FDXB_HEADER_MASK (0x7FF)
#define FDXB_HEADER (0x001)
#define FDXB_GROUPS (13)
// The trailer is groups 10 to 12: 27 bits from bit 90 of the groups.
#define FDXB_TRAILER_START (90)
#define FDXB_TRAILER_BITS (27)

// A bit lasts 32 carrier cycles, at 134.2 kHz as at 125 kHz. A place in the
// frame is kept in 1/16 of a carrier cycle: the 4096 cycles of a frame make
// 65536, so a uint16_t wraps after exactly one frame.
#define FDXB_CYCLE (16)
// Half a bit, the distance between two grid points, in carrier cycles.
#define FDXB_HALF_BIT (16)
// Edges are counted by the carrier cycle of the half bit they come in. Once
// twice this many are counted, every count is halved: what the signal did more
// than a few frames ago no longer tells where the grid lies.
#define FDXB_EDGES_KEPT (120)
// The tag has no edge in a cycle that has at most one edge in this many.
#define FDXB_EDGES_FEW (64)
// Two edges show bits if they are 2, 3 or 4 half bits apart, and less than 5
// half bits in carrier cycles: the grid points come again in every frame.
#define FDXB_INTERVAL_END (5 * 16)
// Votes for one value of a bit above those for the other: to look for a
// frame, for a bit of the trailer, and the most that is counted.
#define FDXB_VOTES_BIT (3)
#define FDXB_VOTES_TRAILER (5)
#define FDXB_VOTES_MAX (7)
// Votes to let pass before looking for a frame again.
#define FDXB_VOTES_WAIT (8)

typedef struct {
    uint8_t data[FDXB_DATA_SIZE];
    // Where the last edge lies in the frame, see FDXB_CYCLE.
    uint16_t place;
    // Edges counted in each carrier cycle of the half bit, and in all.
    uint8_t seen[FDXB_HALF_BIT];
    uint8_t seen_all;
    // Where the edges of one grid point end and those of the next start: here
    // and every half bit from here, in the unit of place.
    uint16_t bound;
    // The grid point of the last edge of the tag, and the carrier cycles
    // since then, up to FDXB_INTERVAL_END.
    uint8_t edge;
    uint8_t since;
    // Votes for 1 less votes for 0, for each bit of the frame. Set 0 takes
    // the bits to start on the even grid points, set 1 on the odd ones.
    int8_t votes[2][FDXB_RAW_SIZE];
    // Bits of a set with fewer than FDXB_VOTES_BIT votes either way.
    uint8_t open[2];
    // Votes to let pass before a set is searched for a frame again.
    uint8_t wait[2];
} fdxb_codec;

/*
 * CRC-16 with polynomial 0x1021 and initial value 0x0000, over the bytes as
 * they are stored: in the order sent, first bit on top. The tag sends the
 * result top bit first, so it is the big-endian value of bytes 8-9.
 *
 * Proxmark3's crc16_fdxb() returns the same value with its bits reversed, and
 * its client then sends that LSB first.
 */
static uint16_t fdxb_crc16(const uint8_t *data, size_t length) {
    uint16_t crc = 0x0000;
    for (size_t i = 0; i < length; i++) {
        crc ^= (uint16_t)(data[i] << 8);
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void fdxb_push_bit(uint64_t *raw_hi, uint64_t *raw_lo, bool bit) {
    *raw_hi = (*raw_hi << 1) | (*raw_lo >> 63);
    *raw_lo = (*raw_lo << 1) | (bit ? 1 : 0);
}

// Position 0 is the top bit of raw_hi.
static bool fdxb_get_bit(uint64_t raw_hi, uint64_t raw_lo, uint8_t position) {
    if (position < 64) {
        return (raw_hi >> (63 - position)) & 0x01;
    }
    return (raw_lo >> (127 - position)) & 0x01;
}

/*
 * Build the 128-bit frame for 13 data bytes. raw_hi gets bits 0-63 and raw_lo
 * bits 64-127, each with its first bit on top, as the decoder holds them.
 */
static void fdxb_raw_frame(const uint8_t *data, uint64_t *raw_hi, uint64_t *raw_lo) {
    *raw_hi = 0;
    *raw_lo = 0;

    // Header: ten zeros then a one
    for (uint8_t i = 0; i < FDXB_HEADER_BITS - 1; i++) {
        fdxb_push_bit(raw_hi, raw_lo, false);
    }
    fdxb_push_bit(raw_hi, raw_lo, true);

    // 13 groups: 8 data bits, then the control bit
    for (uint8_t group = 0; group < FDXB_GROUPS; group++) {
        for (uint8_t i = 0; i < 8; i++) {
            fdxb_push_bit(raw_hi, raw_lo, (data[group] >> (7 - i)) & 0x01);
        }
        fdxb_push_bit(raw_hi, raw_lo, true);
    }
}

static void *fdxb_alloc(void) {
    return malloc(sizeof(fdxb_codec));
}

static void fdxb_free(void *codec) {
    free(codec);
}

static uint8_t *fdxb_get_data(void *codec) {
    fdxb_codec *d = codec;
    return d->data;
}

static void fdxb_decoder_start(void *codec, uint8_t format) {
    (void)format;
    fdxb_codec *d = codec;
    memset(d, 0, sizeof(*d));
    d->open[0] = FDXB_RAW_SIZE;
    d->open[1] = FDXB_RAW_SIZE;
    // No edge yet: the first one shows no bit.
    d->since = FDXB_INTERVAL_END;
}

/*
 * Check whether 128 bits are the 13 groups of a frame and then the header,
 * with a good CRC. If so, store the 13 data bytes in data and return true.
 */
static bool fdxb_frame_data(uint64_t raw_hi, uint64_t raw_lo, uint8_t *data) {
    // Header: ten zeros then a one
    if ((raw_lo & FDXB_HEADER_MASK) != FDXB_HEADER) {
        return false;
    }

    for (uint8_t group = 0; group < FDXB_GROUPS; group++) {
        uint8_t base = 9 * group;
        // The control bit after the 8 data bits must be 1
        if (!fdxb_get_bit(raw_hi, raw_lo, base + 8)) {
            return false;
        }
        uint8_t byte = 0;
        for (uint8_t i = 0; i < 8; i++) {
            byte = (uint8_t)((byte << 1) | fdxb_get_bit(raw_hi, raw_lo, base + i));
        }
        data[group] = byte;
    }

    uint16_t crc = (uint16_t)((data[8] << 8) | data[9]);
    return fdxb_crc16(data, 8) == crc;
}

/*
 * Reading
 *
 * The level of the signal changes where a bit starts, and once more in the
 * middle of a 0. The reader gives the carrier cycles between two rising edges.
 *
 * A tag takes its bit clock from the carrier of the reader: a bit lasts 32
 * carrier cycles and the frame comes again every 4096, for as long as the
 * field is on. The count of carrier cycles alone therefore tells where an edge
 * lies in the frame, also after a stretch where edges were lost or noise added
 * some. The decoder keeps that place, and each pass of the frame votes on the
 * bits it shows. A bit that one pass loses comes from another, so a tag is
 * read from a signal that never gets a whole frame through: with Bluetooth
 * advertising on the LF signal is disturbed for a few bits every few frames,
 * and a weak tag loses an edge now and then.
 *
 *  - Edges lie on a grid of half bits, 256 grid points in a frame. They do
 *    not all come at the same delay, which depends on the bits before them,
 *    and the count starts anywhere, so nothing tells beforehand which carrier
 *    cycles of a half bit the edges of a grid point come in. The edges are
 *    therefore counted by that cycle, and the bound between the edges of one
 *    grid point and those of the next is put in the middle of the longest run
 *    of cycles without edges. That is the right place whenever the edges of a
 *    grid point spread over fewer than 8 of the 16 cycles, and beyond that as
 *    long as they leave no longer run between them.
 *  - An edge in a cycle where the tag has none is noise, and is left out.
 *  - Two edges in a row that are 2, 3 or 4 half bits apart show one or two
 *    bits.
 *  - Whether the bits start on the even or on the odd grid points is not
 *    known. Each gets its own set of votes, and only the right set makes a
 *    frame.
 *
 * A frame is looked for once every bit of a set has FDXB_VOTES_BIT more votes
 * for one value than for the other. The CRC then checks bytes 0-9. Nothing
 * checks the trailer, and a lost edge can turn two 0s into two 1s, so its bits
 * need FDXB_VOTES_TRAILER. That makes a wrong trailer rare, not impossible:
 * with one edge in eight lost, a few reads in 100000 get one.
 */

static void fdxb_vote(fdxb_codec *d, uint8_t set, uint8_t bit, bool one) {
    int8_t *votes = &d->votes[set][bit % FDXB_RAW_SIZE];
    bool had = abs(*votes) >= FDXB_VOTES_BIT;
    if (one && *votes < FDXB_VOTES_MAX) {
        (*votes)++;
    } else if (!one && *votes > -FDXB_VOTES_MAX) {
        (*votes)--;
    }
    bool has = abs(*votes) >= FDXB_VOTES_BIT;
    if (has && !had) {
        d->open[set]--;
    } else if (had && !has) {
        d->open[set]++;
    }
    if (d->wait[set] > 0) {
        d->wait[set]--;
    }
}

/*
 * Vote for the bits that two rising edges show, the first on grid point
 * `from` and the second `steps` half bits later. Between two rising edges the
 * level falls once.
 */
static void fdxb_vote_interval(fdxb_codec *d, uint8_t from, uint8_t steps) {
    for (uint8_t set = 0; set < 2; set++) {
        // Half bits from a bit start of this set to the first edge: even if
        // the edge is where a bit starts, odd if it is in the middle of one.
        uint8_t at = (uint8_t)(from - set);
        // The bit that starts at the first edge, or after it.
        uint8_t bit = (uint8_t)(at + 1) >> 1;
        if ((at & 1) == 0) {
            if (steps == 2) {
                // The level falls in the middle of the bit.
                fdxb_vote(d, set, bit, false);
            } else {
                // It falls where the next bit starts. The second edge is in
                // the middle of that bit (3) or at its end (4).
                fdxb_vote(d, set, bit, true);
                fdxb_vote(d, set, bit + 1, steps == 4);
            }
        } else if (steps != 4) {
            // The level falls where the next bit starts, and the second edge
            // is in the middle of that bit (2) or at its end (3). With 4 a
            // bit would start without a change of level: the bits do not
            // start here, or an edge is missing.
            fdxb_vote(d, set, bit, steps == 3);
        }
    }
}

/*
 * Look for a frame in the bits that a set has voted for. The frame can start
 * at any of them.
 */
static bool fdxb_voted_frame(fdxb_codec *d, uint8_t set, uint8_t *data) {
    uint64_t raw_hi = 0;
    uint64_t raw_lo = 0;
    for (uint8_t i = 0; i < FDXB_RAW_SIZE; i++) {
        fdxb_push_bit(&raw_hi, &raw_lo, d->votes[set][i] > 0);
    }

    // The 128 bits start with bit `first` of the set.
    for (uint8_t first = 0; first < FDXB_RAW_SIZE; first++) {
        if (fdxb_frame_data(raw_hi, raw_lo, data)) {
            for (uint8_t i = 0; i < FDXB_TRAILER_BITS; i++) {
                uint8_t bit = (uint8_t)((first + FDXB_TRAILER_START + i) % FDXB_RAW_SIZE);
                if (abs(d->votes[set][bit]) < FDXB_VOTES_TRAILER) {
                    return false;
                }
            }
            return true;
        }
        // Move the first bit to the end.
        fdxb_push_bit(&raw_hi, &raw_lo, raw_hi >> 63);
    }
    return false;
}

/*
 * Count the edge at d->place by the carrier cycle of the half bit it comes
 * in, and put the bound in the middle of the best run of cycles without edges
 * of the tag. Returns whether the tag has edges in the cycle of this one.
 */
static bool fdxb_count_edge(fdxb_codec *d) {
    uint8_t at = (d->place / FDXB_CYCLE) % FDXB_HALF_BIT;
    d->seen[at]++;
    if (++d->seen_all == 2 * FDXB_EDGES_KEPT) {
        d->seen_all = 0;
        for (uint8_t i = 0; i < FDXB_HALF_BIT; i++) {
            d->seen[i] /= 2;
            d->seen_all += d->seen[i];
        }
    }

    // Noise comes in any cycle, so each has a few edges of it at most.
    uint8_t few = d->seen_all / FDXB_EDGES_FEW;
    uint8_t most = 0;
    for (uint8_t i = 1; i < FDXB_HALF_BIT; i++) {
        if (d->seen[i] > d->seen[most]) {
            most = i;
        }
    }

    // Go once round the half bit, from the cycle with the most edges. A run
    // is better if it is longer, then if it has fewer edges in it, then if it
    // has fewer next to it, then if the bound is in it.
    uint8_t bound = (uint8_t)d->bound;
    uint8_t best = bound;
    uint8_t best_length = 0;
    uint16_t best_in = 0;
    uint16_t best_next = 0;
    uint8_t before = most;
    uint8_t length = 0;
    uint16_t in = 0;
    for (uint8_t i = 1; i <= FDXB_HALF_BIT; i++) {
        uint8_t cycle = (uint8_t)(most + i) % FDXB_HALF_BIT;
        if (d->seen[cycle] <= few) {
            length++;
            in = (uint16_t)(in + d->seen[cycle]);
            continue;
        }
        if (length > 0) {
            uint16_t next = (uint16_t)(d->seen[before] + d->seen[cycle]);
            // How far the bound is after `before`: it is in the run if that
            // is less than the `length + 1` cycles to `cycle`.
            uint8_t into = (uint8_t)(bound - before * FDXB_CYCLE);
            bool own = into > 0 && into < (length + 1) * FDXB_CYCLE;
            bool better;
            if (length != best_length) {
                better = length > best_length;
            } else if (in != best_in) {
                better = in < best_in;
            } else if (next != best_next) {
                better = next < best_next;
            } else {
                better = own;
            }
            if (better) {
                best = (uint8_t)((2 * before + length + 1) * FDXB_CYCLE / 2);
                best_length = length;
                best_in = in;
                best_next = next;
            }
        }
        before = cycle;
        length = 0;
        in = 0;
    }

    // An edge gets another grid point only if the bound moves past it, so the
    // bound goes the way round that takes it past fewer edges.
    uint8_t up = (uint8_t)(best - bound);
    uint16_t passed = 0;
    for (uint8_t cycle = 0; cycle < FDXB_HALF_BIT; cycle++) {
        uint8_t after = (uint8_t)(cycle * FDXB_CYCLE - bound);
        if (after > 0 && after < up) {
            passed = (uint16_t)(passed + d->seen[cycle]);
        }
    }
    if (2 * passed <= d->seen_all) {
        d->bound = (uint16_t)(d->bound + up);
    } else {
        d->bound = (uint16_t)(d->bound - (uint8_t)(0 - up));
    }
    return d->seen[at] > few;
}

/*
 * `interval` is the number of carrier cycles since the last edge as counted,
 * modulo 65536 (16 frames). It must not be capped: the place in the frame
 * comes from the sum of the intervals.
 */
static bool fdxb_decoder_feed(void *codec, uint16_t interval) {
    fdxb_codec *d = codec;

    d->place += (uint16_t)(interval * FDXB_CYCLE);
    if (interval < FDXB_INTERVAL_END - d->since) {
        d->since = (uint8_t)(d->since + interval);
    } else {
        d->since = FDXB_INTERVAL_END;
    }
    if (!fdxb_count_edge(d)) {
        return false;
    }
    // The grid point of the edge: the last one whose edges start at or before
    // it.
    uint8_t point = (uint8_t)((uint16_t)(d->place - d->bound) / (FDXB_HALF_BIT * FDXB_CYCLE));
    uint8_t since = d->since;
    d->since = 0;

    uint8_t from = d->edge;
    d->edge = point;

    uint8_t steps = (uint8_t)(point - from);
    if (steps < 2 || steps > 4 || since >= FDXB_INTERVAL_END) {
        return false;
    }
    fdxb_vote_interval(d, from, steps);

    for (uint8_t set = 0; set < 2; set++) {
        if (d->open[set] != 0 || d->wait[set] != 0) {
            continue;
        }
        uint8_t frame[FDXB_DATA_SIZE];
        if (fdxb_voted_frame(d, set, frame)) {
            memcpy(d->data, frame, FDXB_DATA_SIZE);
            return true;
        }
        d->wait[set] = FDXB_VOTES_WAIT;
    }
    return false;
}

const protocol fdxb = {
    .tag_type = TAG_TYPE_FDXB,
    .data_size = FDXB_DATA_SIZE,
    .alloc = fdxb_alloc,
    .free = fdxb_free,
    .get_data = fdxb_get_data,
    // Reading only. FDX-B is not a slot type, so nothing calls the modulator.
    .modulator = NULL,
    .decoder =
        {
            .start = fdxb_decoder_start,
            .feed = fdxb_decoder_feed,
        },
};

/*
 * The T55xx sends blocks 1-4 in turn, top bit first, so they hold the 128-bit
 * frame as it is sent. Proxmark3's `lf fdxb clone` writes the same four blocks.
 */
uint8_t fdxb_t55xx_writer(uint8_t *fdxb_data, uint32_t *blks) {
    uint64_t raw_hi;
    uint64_t raw_lo;
    fdxb_raw_frame(fdxb_data, &raw_hi, &raw_lo);
    blks[0] = T5577_FDXB_CONFIG;
    blks[1] = raw_hi >> 32;
    blks[2] = raw_hi & 0xFFFFFFFF;
    blks[3] = raw_lo >> 32;
    blks[4] = raw_lo & 0xFFFFFFFF;
    return FDXB_T55XX_BLOCK_COUNT;
}
