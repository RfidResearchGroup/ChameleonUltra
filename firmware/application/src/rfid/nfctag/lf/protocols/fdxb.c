#include "fdxb.h"

#include <stdlib.h>
#include <string.h>

#include "t55xx.h"
#include "tag_base_type.h"
#include "utils/diphase.h"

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

// Edge timing for RF/32: half the Jablotron (RF/64) values. The intervals are
// counted in carrier cycles, so they are the same at 134.2 kHz and at 125 kHz.
#define FDXB_READ_TIME1_BASE (0x20)
#define FDXB_READ_TIME2_BASE (0x30)
#define FDXB_READ_TIME3_BASE (0x40)
#define FDXB_READ_JITTER_TIME_BASE (0x08)

typedef struct {
    uint8_t data[FDXB_DATA_SIZE];
    // The CRC covers bytes 0-7 only, so a wrong bit in the trailer passes
    // every check. A tag is reported only after two frames in a row decode to
    // the same 13 bytes.
    uint8_t candidate[FDXB_DATA_SIZE];
    bool has_candidate;
    // The last 128 bits received. The oldest one is the top bit of raw_hi.
    uint64_t raw_hi;
    uint64_t raw_lo;
    uint8_t raw_length;
    diphase modem;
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

// Position 0 is the oldest of the last 128 bits received.
static bool fdxb_get_bit(const fdxb_codec *d, uint8_t position) {
    if (position < 64) {
        return (d->raw_hi >> (63 - position)) & 0x01;
    }
    return (d->raw_lo >> (127 - position)) & 0x01;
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

static bool fdxb_get_time(uint8_t interval, uint8_t base) {
    return interval >= (base - FDXB_READ_JITTER_TIME_BASE) &&
           interval <= (base + FDXB_READ_JITTER_TIME_BASE);
}

static uint8_t fdxb_period(uint8_t interval) {
    if (fdxb_get_time(interval, FDXB_READ_TIME1_BASE)) {
        return 0;
    }
    if (fdxb_get_time(interval, FDXB_READ_TIME2_BASE)) {
        return 1;
    }
    if (fdxb_get_time(interval, FDXB_READ_TIME3_BASE)) {
        return 2;
    }
    return 3;
}

static void *fdxb_alloc(void) {
    fdxb_codec *d = malloc(sizeof(fdxb_codec));
    if (d != NULL) {
        d->modem.rp = fdxb_period;
    }
    return d;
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
    memset(d->data, 0, FDXB_DATA_SIZE);
    d->has_candidate = false;
    d->raw_hi = 0;
    d->raw_lo = 0;
    d->raw_length = 0;
    diphase_reset(&d->modem);
}

/*
 * Check whether the last 128 bits received are the 13 groups of a frame and
 * then the header of the next frame, with a good CRC. If so, store the 13 data
 * bytes in data and return true.
 *
 * The header checked is the one after the groups, not the one before them. An
 * edge read wrong near the end of the trailer, which the CRC does not cover,
 * puts the bits after it out of place, and only the next header shows that.
 */
static bool fdxb_decode_frame(const fdxb_codec *d, uint8_t *data) {
    // Header of the next frame: ten zeros then a one
    if ((d->raw_lo & FDXB_HEADER_MASK) != FDXB_HEADER) {
        return false;
    }

    for (uint8_t group = 0; group < FDXB_GROUPS; group++) {
        uint8_t base = 9 * group;
        // The control bit after the 8 data bits must be 1
        if (!fdxb_get_bit(d, base + 8)) {
            return false;
        }
        uint8_t byte = 0;
        for (uint8_t i = 0; i < 8; i++) {
            byte = (uint8_t)((byte << 1) | fdxb_get_bit(d, base + i));
        }
        data[group] = byte;
    }

    uint16_t crc = (uint16_t)((data[8] << 8) | data[9]);
    return fdxb_crc16(data, 8) == crc;
}

static bool fdxb_decode_feed(fdxb_codec *d, bool bit) {
    fdxb_push_bit(&d->raw_hi, &d->raw_lo, bit);
    if (d->raw_length < FDXB_RAW_SIZE) {
        d->raw_length++;
    }
    if (d->raw_length < FDXB_RAW_SIZE) {
        return false;
    }

    // The window is full: it moves on by one bit at a time until it ends with
    // a header, so there is no separate search for the start of a frame.
    uint8_t frame[FDXB_DATA_SIZE];
    if (!fdxb_decode_frame(d, frame)) {
        return false;
    }

    if (d->has_candidate && memcmp(d->candidate, frame, FDXB_DATA_SIZE) == 0) {
        memcpy(d->data, frame, FDXB_DATA_SIZE);
        return true;
    }

    // Keep this frame as the candidate and start a new window, so that the
    // frame that confirms it shares no bits with it.
    memcpy(d->candidate, frame, FDXB_DATA_SIZE);
    d->has_candidate = true;
    d->raw_length = 0;
    return false;
}

static bool fdxb_decoder_feed(void *codec, uint16_t interval) {
    fdxb_codec *d = codec;
    bool bits[2] = {0};
    int8_t bitlen = 0;
    diphase_feed(&d->modem, (uint8_t)interval, bits, &bitlen);
    if (bitlen == -1) {
        // Bits are missing here. Start a new window, so that no frame is put
        // together from the bits on both sides: the trailer of such a frame
        // can be wrong and still pass every check.
        d->raw_length = 0;
        return false;
    }
    for (int8_t i = 0; i < bitlen; i++) {
        if (fdxb_decode_feed(d, bits[i])) {
            return true;
        }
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
