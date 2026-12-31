#include "fdxb.h"

#include <stdlib.h>
#include <string.h>

#include "t55xx.h"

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
 * bits 64-127, each with its first bit on top.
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
 * middle of a 0. A tag takes its bit clock from the carrier of the reader: a
 * bit lasts 32 carrier cycles, at 134.2 kHz as at 125 kHz, and the frame comes
 * again every 4096, for as long as the field is on.
 *
 * The reader takes a sample of the envelope at every carrier cycle, and the
 * samples the same number of cycles into the frame are added up. What the tag
 * sends adds up and the noise does not, so a tag is read whose signal is
 * weaker than the noise: a small one, or one some way off. A strong one is
 * read as soon as every part of the frame has a sample.
 *
 *  - A frame with an odd number of zeros ends on the other level than it
 *    started on, so the tag sends it upside down the next time. The fold is
 *    therefore two frames long. Its two halves added give a frame that comes
 *    back the same, and one less the other a frame that comes back upside
 *    down. A tag is in one of the two, and the other then holds noise only,
 *    which tells how much noise there is.
 *  - The samples are taken in blocks of FDXB_FOLD_BLOCK. Each sample counts
 *    as its difference from the mean of its block, which takes out the slow
 *    changes of the level. A block that something else disturbed, a Bluetooth
 *    packet for one, has a much larger spread than the others and is left
 *    out.
 *  - The level changes where each bit starts. The step there is the 8 carrier
 *    cycles after it less the 8 before it. A bit is a 1 if the steps at its
 *    start and at its end go opposite ways, since a 0 has one more change in
 *    its middle. The noise of the receiver comes in waves of some 50 carrier
 *    cycles, so a step over 8 cycles a side has less of it than one over the
 *    whole half bit would.
 *  - Where in a bit the cells start is not known. Each of the 8 places is
 *    tried, and the one with the largest steps is where the bits start.
 *
 * A frame is looked for once every step stands out of the noise, which
 * FDXB_FOLD_STEP sets. The CRC then checks bytes 0-9. A step of the wrong
 * sign turns over the bit before it and the bit after it, and nothing checks
 * the trailer, so its steps need FDXB_FOLD_STEP_TRAILER.
 */

// Samples in a block: two bits.
#define FDXB_FOLD_BLOCK (64)
// The most blocks taken from one call.
#define FDXB_FOLD_BLOCKS (32)
// Carrier cycles in a cell, and cells in a bit.
#define FDXB_FOLD_CELL (4)
#define FDXB_FOLD_BIT (8)
// Cells on each side of a change of level that make its step.
#define FDXB_FOLD_SIDE (2)
// A step stands out if its square is this many times the mean square of the
// noise: 9 is a step of three times the noise.
#define FDXB_FOLD_STEP (2)
#define FDXB_FOLD_STEP_TRAILER (9)

void fdxb_fold_start(fdxb_fold *fold) {
    memset(fold, 0, sizeof(*fold));
    fold->empty = FDXB_FOLD_CELLS;
}

// Make room in the counts. The means stay the same, and no cell gets empty.
static void fdxb_fold_halve(fdxb_fold *fold) {
    for (uint16_t cell = 0; cell < FDXB_FOLD_CELLS; cell++) {
        uint8_t count = fold->count[cell];
        if (count > 1) {
            uint8_t half = (uint8_t)((count + 1) / 2);
            fold->sum[cell] = (int32_t)((int64_t)fold->sum[cell] * half / count);
            fold->count[cell] = half;
        }
    }
}

/*
 * Add samples to the fold: those of the ADC, 14 bits at most. `place` is the
 * count of carrier cycles at the first one, from a counter that runs on for
 * the whole scan. The blocks start where a cell does, so up to 3 samples are
 * passed over first, and samples past the last whole block are left out.
 */
void fdxb_fold_add(fdxb_fold *fold, const int16_t *samples, uint16_t length, uint32_t place) {
    uint8_t over = (uint8_t)((0 - place) % FDXB_FOLD_CELL);
    if (length < over) {
        return;
    }
    samples += over;
    length = (uint16_t)(length - over);
    place += over;

    uint8_t blocks = length / FDXB_FOLD_BLOCK < FDXB_FOLD_BLOCKS ? (uint8_t)(length / FDXB_FOLD_BLOCK) : FDXB_FOLD_BLOCKS;
    if (blocks == 0) {
        return;
    }

    int32_t total[FDXB_FOLD_BLOCKS];
    uint16_t spread[FDXB_FOLD_BLOCKS];
    uint16_t sorted[FDXB_FOLD_BLOCKS];
    for (uint8_t block = 0; block < blocks; block++) {
        const int16_t *sample = &samples[block * FDXB_FOLD_BLOCK];
        int16_t low = sample[0];
        int16_t high = sample[0];
        total[block] = 0;
        for (uint8_t i = 0; i < FDXB_FOLD_BLOCK; i++) {
            total[block] += sample[i];
            if (sample[i] < low) {
                low = sample[i];
            }
            if (sample[i] > high) {
                high = sample[i];
            }
        }
        spread[block] = (uint16_t)(high - low);

        // Keep the spreads in order as well.
        uint8_t at = block;
        for (; at > 0 && sorted[at - 1] > spread[block]; at--) {
            sorted[at] = sorted[at - 1];
        }
        sorted[at] = spread[block];
    }

    // A block is left out if the spread of its samples, highest less lowest,
    // is above twice that of a quiet block: the spread that a quarter of the
    // blocks stay under. A strong tag makes that spread larger, and the limit
    // with it.
    uint32_t limit = 2 * (uint32_t)sorted[blocks / 4];

    for (uint8_t block = 0; block < blocks; block++) {
        if (spread[block] > limit) {
            continue;
        }
        const int16_t *sample = &samples[block * FDXB_FOLD_BLOCK];
        uint16_t cell = (uint16_t)((place / FDXB_FOLD_CELL + block * (FDXB_FOLD_BLOCK / FDXB_FOLD_CELL)) % FDXB_FOLD_CELLS);
        for (uint8_t i = 0; i < FDXB_FOLD_BLOCK; i += FDXB_FOLD_CELL) {
            if (fold->count[cell] == UINT8_MAX) {
                fdxb_fold_halve(fold);
            }
            if (fold->count[cell] == 0) {
                fold->empty--;
            }
            // Four samples less four times the mean of the 64, times 64.
            int32_t four = sample[i] + sample[i + 1] + sample[i + 2] + sample[i + 3];
            fold->sum[cell] += FDXB_FOLD_BLOCK * four - FDXB_FOLD_CELL * total[block];
            fold->count[cell]++;
            cell = (uint16_t)(cell + 1) % FDXB_FOLD_CELLS;
        }
    }
}

/*
 * The step of the level at the start of a cell: the FDXB_FOLD_SIDE cells from
 * there less those before it, scaled down to the unit of a sample. With
 * `least`, from the mean of each cell, which needs a sample in every one of
 * them, and `least` gets the count of the cell with the fewest if that is
 * less than it holds. Without, from the sums.
 */
static int32_t fdxb_fold_step(const fdxb_fold *fold, uint16_t cell, uint8_t *least) {
    int32_t step = 0;
    for (uint8_t i = 0; i < FDXB_FOLD_SIDE; i++) {
        uint16_t after = (uint16_t)(cell + i) % FDXB_FOLD_CELLS;
        uint16_t before = (uint16_t)(cell + FDXB_FOLD_CELLS - FDXB_FOLD_SIDE + i) % FDXB_FOLD_CELLS;
        if (least == NULL) {
            step += fold->sum[after] / 256 - fold->sum[before] / 256;
            continue;
        }
        step += fold->sum[after] / fold->count[after] - fold->sum[before] / fold->count[before];
        if (fold->count[after] < *least) {
            *least = fold->count[after];
        }
        if (fold->count[before] < *least) {
            *least = fold->count[before];
        }
    }
    return least == NULL ? step : step / 256;
}

/*
 * Look for a frame in the fold. If there is one, store its 13 data bytes in
 * data and return true.
 */
bool fdxb_fold_frame(const fdxb_fold *fold, uint8_t *data) {
    if (fold->empty != 0) {
        return false;
    }

    // Where in a bit the cells start, and whether the frame comes back upside
    // down: the largest steps of the 16 ways. The first of every four bits
    // and the sums are enough to tell.
    uint32_t size[2][FDXB_FOLD_BIT] = {{0}};
    for (uint8_t bit = 0; bit < FDXB_RAW_SIZE; bit += 4) {
        for (uint8_t i = 0; i < FDXB_FOLD_BIT; i++) {
            uint16_t cell = (uint16_t)(bit * FDXB_FOLD_BIT + i);
            int32_t first = fdxb_fold_step(fold, cell, NULL);
            int32_t second = fdxb_fold_step(fold, cell + FDXB_FOLD_CELLS / 2, NULL);
            size[0][i] += (uint32_t)abs(first + second);
            size[1][i] += (uint32_t)abs(first - second);
        }
    }
    uint8_t start = 0;
    uint8_t turned = 0;
    for (uint8_t way = 0; way < 2; way++) {
        for (uint8_t i = 0; i < FDXB_FOLD_BIT; i++) {
            if (size[way][i] > size[turned][start]) {
                turned = way;
                start = i;
            }
        }
    }
    // The steps of a tag are several times the noise. Without that there is
    // no need to look further.
    if (size[turned][start] / 2 < size[1 - turned][start]) {
        return false;
    }

    // The step where each bit starts, and the noise. A step made from few
    // samples has more noise in it than one made from many, so each is
    // weighed by the count of its cell with the fewest: `weight` is the
    // square of a step times that count, and `noise` the sum of the same for
    // the steps of the half without the tag.
    int32_t step[FDXB_RAW_SIZE];
    uint64_t weight[FDXB_RAW_SIZE];
    uint64_t noise = 0;
    for (uint8_t bit = 0; bit < FDXB_RAW_SIZE; bit++) {
        uint16_t cell = (uint16_t)(start + bit * FDXB_FOLD_BIT);
        uint8_t least = UINT8_MAX;
        int32_t first = fdxb_fold_step(fold, cell, &least);
        int32_t second = fdxb_fold_step(fold, cell + FDXB_FOLD_CELLS / 2, &least);
        int32_t other = turned ? first + second : first - second;
        step[bit] = turned ? first - second : first + second;
        weight[bit] = (uint64_t)((int64_t)step[bit] * step[bit]) * least;
        noise += (uint64_t)((int64_t)other * other) * least;
    }
    for (uint8_t bit = 0; bit < FDXB_RAW_SIZE; bit++) {
        if (weight[bit] * FDXB_RAW_SIZE <= noise * FDXB_FOLD_STEP) {
            return false;
        }
    }

    uint64_t raw_hi = 0;
    uint64_t raw_lo = 0;
    for (uint8_t bit = 0; bit < FDXB_RAW_SIZE; bit++) {
        // The step at the end of the last bit is the first one, the other
        // way up if the frame comes back upside down.
        bool up = step[bit] > 0;
        bool next_up = bit + 1 < FDXB_RAW_SIZE ? step[bit + 1] > 0 : (step[0] > 0) != (turned != 0);
        fdxb_push_bit(&raw_hi, &raw_lo, up != next_up);
    }

    // The 128 bits start with bit `first`.
    for (uint8_t first = 0; first < FDXB_RAW_SIZE; first++) {
        if (fdxb_frame_data(raw_hi, raw_lo, data)) {
            // The steps at both ends of each bit of the trailer.
            for (uint8_t i = 0; i <= FDXB_TRAILER_BITS; i++) {
                uint8_t bit = (uint8_t)((first + FDXB_TRAILER_START + i) % FDXB_RAW_SIZE);
                if (weight[bit] * FDXB_RAW_SIZE <= noise * FDXB_FOLD_STEP_TRAILER) {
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
