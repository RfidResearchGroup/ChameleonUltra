#include "hidprox.h"

#include <stdlib.h>
#include <string.h>

#include "hex_utils.h"
#include "nordic_common.h"
#include "parity.h"
#include "protocols.h"
#include "t55xx.h"
#include "tag_base_type.h"
#include "wiegand.h"

#define HIDPROX_SOF (0x1d)
#define HIDPROX_LONG_HEADER (0x9e)  // the first 8 payload bits of HID's longer frame, for cards of 38 bits and up
#define HIDPROX_T55XX_BLOCK_COUNT (4)
#define DEMOD_BUFFER_SIZE (32)
#define HIDPROX_RAW_SIZE (96)

// NOTE: These LF_FSK2a_* defines are intentionally local to this .c file
// to allow per-protocol timing tuning (do not move to a shared header).
#define LF_FSK2a_PWM_LO_FREQ_LOOP (5)
#define LF_FSK2a_PWM_LO_FREQ_TOP_VALUE (10)
#define LF_FSK2a_PWM_HI_FREQ_LOOP (6)
#define LF_FSK2a_PWM_HI_FREQ_TOP_VALUE (8)

static nrf_pwm_values_wave_form_t m_hidprox_pwm_seq_vals[HIDPROX_RAW_SIZE * 6] = {};

nrf_pwm_sequence_t m_hidprox_pwm_seq = {
    .values.p_wave_form = m_hidprox_pwm_seq_vals,
    .length = NRF_PWM_VALUES_LENGTH(m_hidprox_pwm_seq_vals),
    .repeats = 0,
    .end_delay = 0,
};

void decoder_reset(hidprox_codec *d) {
    d->sof = 0;
    d->state = STATE_SOF;
    d->raw = 0;
    d->raw_length = 0;
    d->bit = false;
}

void hidprox_decoder_start(hidprox_codec *d, uint8_t format_hint) {
    memset(d->data, 0, HIDPROX_DATA_SIZE);
    decoder_reset(d);
    d->have_last = false;
    d->format_hint = format_hint;
    d->any_format = false;
}

hidprox_codec *hidprox_codec_alloc(void) {
    hidprox_codec *d = malloc(sizeof(hidprox_codec));
    d->card = NULL;
    d->modem = fsk_alloc(FSK_BITRATE_HID);
    if (d->modem) {
        // Subtract a running DC baseline before the Goertzel. The raw ADC DC
        // offset biases the fc/8 bin and, on weakly-coupled cards, pins every
        // bit to 0 so nothing decodes. This extends the usable coupling range.
        d->modem->dc_block = true;
    }
    return d;
}

void hidprox_codec_free(hidprox_codec *d) {
    if (d->modem) {
        fsk_free(d->modem);
        d->modem = NULL;
    }
    if (d->card) {
        free(d->card);
        d->card = NULL;
    }
    free(d);
}

// ref: https://github.com/RfidResearchGroup/proxmark3/blob/810eaeac250f35eca8819aa9c23cb57c5276b3e6/client/src/wiegand_formatutils.c#L131
static uint8_t hidprox_raw_length(uint64_t raw) {
    //! TODO direct XOR check
    if (!(raw >> 37) && 0x01) {
        return 37;
    }
    uint16_t bits = (raw >> 26) & 0x7ff;
    uint8_t length = 25;
    while (bits) {
        bits >>= 1;
        length++;
    }
    return length;
}

// A NULL card (no format matches) gives format 0 and zero fields.
static void hidprox_fields_from_card(const wiegand_card_t *card, uint8_t *slot) {
    memset(slot, 0, HIDPROX_FIELDS_SIZE);
    if (card == NULL) {
        return;
    }
    slot[0] = card->format;
    num_to_bytes(card->facility_code, 4, slot + 1);  // 4 bytes
    num_to_bytes(card->card_number, 5, slot + 5);    // 5 bytes
    num_to_bytes(card->issue_level, 1, slot + 10);   // 1 bytes
    num_to_bytes(card->oem, 2, slot + 11);           // 2 bytes
}

static wiegand_card_t hidprox_card_from_fields(const uint8_t *fields) {
    uint64_t cn = fields[5];
    cn = (cn << 32) | (bytes_to_num((uint8_t *)fields + 6, 4));
    wiegand_card_t card = {
        .facility_code = bytes_to_num((uint8_t *)fields + 1, 4),
        .card_number = cn,
        .issue_level = fields[10],
        .oem = bytes_to_num((uint8_t *)fields + 11, 2),
        .format = fields[0],
    };
    return card;
}

uint8_t *hidprox_get_data(hidprox_codec *d) {
    if (d->state != STATE_DONE) {
        return d->data;
    }
    hidprox_fields_from_card(d->card, d->data);
    num_to_bytes(d->raw, HIDPROX_SLOT_RAW_SIZE, d->data + HIDPROX_SLOT_RAW);
    d->data[HIDPROX_SLOT_BITS] = HIDPROX_RAW_BITS;
    return d->data;
};

bool hidprox_decode_feed(hidprox_codec *d, bool bit) {
    if (d->state == STATE_SOF) {
        d->sof <<= 1;
        if (bit) {
            SET_BIT(d->sof, 0);
        }
        if (d->sof == HIDPROX_SOF) {  // found start of frame
            d->state = STATE_DATA_LO;
        }
        return false;
    }

    if (d->state == STATE_DATA_LO) {
        d->bit = bit;
        d->state = STATE_DATA_HI;
        return false;
    }

    if (d->state == STATE_DATA_HI) {
        if (bit == d->bit) {  // invalid manchester bit
            decoder_reset(d);
            return false;
        }

        d->raw <<= 1;
        d->raw_length++;
        if (d->bit && !bit) {
            SET_BIT(d->raw, 0);
        }

        if (d->raw_length < HIDPROX_RAW_BITS) {
            d->state = STATE_DATA_LO;
            return false;
        }

        // The payload holds only the first 44 bits of a longer frame. A copy of it would be a different card.
        if ((d->raw >> (HIDPROX_RAW_BITS - 8)) == HIDPROX_LONG_HEADER) {
            decoder_reset(d);
            return false;
        }

        // A read needs this frame to equal the last complete frame. Many formats don't have parity bits, and one
        // flipped bit would read as another card. A frame that fails the Manchester check is dropped before this point,
        // and the last complete frame stays, so if a bad frame arrives between two matching frames, the read still
        // succeeds.
        if (!d->have_last || d->raw != d->last_raw) {
            d->last_raw = d->raw;
            d->have_last = true;
            decoder_reset(d);
            return false;
        }

        d->state = STATE_DONE;

        wiegand_card_t *card;
        if (d->any_format) {
            // The card is for display only, and is NULL if no format matches the payload.
            card = hidprox_raw_decode(d->raw, d->format_hint);
        } else {
            uint8_t length = hidprox_raw_length(d->raw);
            card = unpack(d->format_hint, length, 0, d->raw);
            if (card == NULL) {
                decoder_reset(d);
                d->have_last = false;
                return false;
            }
        }
        d->card = card;
        return true;
    }

    return false;
}

bool hidprox_decoder_feed(hidprox_codec *d, uint16_t val) {
    bool bit = false;
    if (!fsk_feed(d->modem, val, &bit)) {
        return false;
    }
    return hidprox_decode_feed(d, bit);
}

// Decodes a payload into a card for display. If format_hint's format matches the payload, the card uses that format.
// Otherwise it uses the first format in the table that matches. Returns NULL if no format matches. The caller frees
// the card.
wiegand_card_t *hidprox_raw_decode(uint64_t raw, uint8_t format_hint) {
    uint8_t length = hidprox_raw_length(raw);
    wiegand_card_t *card = NULL;
    if (format_hint != 0) {
        card = unpack(format_hint, length, 0, raw);
    }
    if (card == NULL) {
        card = unpack(0, length, 0, raw);
    }
    return card;
}

// Builds the 96-bit frame of a payload: the preamble, then each payload bit Manchester-encoded (1 as 10, 0 as 01).
void hidprox_frame_from_raw(uint64_t raw, uint32_t *hi, uint32_t *mid, uint32_t *bot) {
    *hi = HIDPROX_SOF;
    *mid = 0;
    *bot = 0;
    for (uint8_t i = 0; i < 44; i++) {
        uint32_t *blk;
        if (i < 12) {
            blk = hi;
        } else if (i < 28) {
            blk = mid;
        } else {
            blk = bot;
        }
        *blk <<= 2;
        if ((raw >> (43 - i)) & 0x01) {
            *blk |= 0x02;
        } else {
            *blk |= 0x01;
        }
    }
}

void hidprox_slot_set_raw(uint8_t *slot, uint64_t raw, uint8_t format_hint) {
    wiegand_card_t *card = hidprox_raw_decode(raw, format_hint);
    hidprox_fields_from_card(card, slot);
    free(card);
    num_to_bytes(raw, HIDPROX_SLOT_RAW_SIZE, slot + HIDPROX_SLOT_RAW);
    slot[HIDPROX_SLOT_BITS] = HIDPROX_RAW_BITS;
}

// A client that only supports the fields (not the raw payload) may fetch the fields with 5003 and send them back
// unchanged with 5002 when saving the slot. If the bytes match, keep the payload. The fields don't always hold the
// whole card: they are blank for a Generic HID Prox card (format 0), and drop bits from some ambiguous cards. If the
// bytes differ, clear the payload. Reloading the slot then rebuilds it from the new fields.
void hidprox_slot_set_fields(uint8_t *slot, const uint8_t *fields) {
    if (memcmp(slot, fields, HIDPROX_FIELDS_SIZE) == 0) {
        return;
    }
    memcpy(slot, fields, HIDPROX_FIELDS_SIZE);
    memset(slot + HIDPROX_SLOT_RAW, 0, HIDPROX_DATA_SIZE - HIDPROX_SLOT_RAW);
}

// Returns false if the slot holds fields only.
bool hidprox_slot_get_raw(const uint8_t *slot, uint64_t *raw) {
    if (slot[HIDPROX_SLOT_BITS] != HIDPROX_RAW_BITS) {
        return false;
    }
    *raw = bytes_to_num((uint8_t *)slot + HIDPROX_SLOT_RAW, HIDPROX_SLOT_RAW_SIZE);
    return true;
}

// A slot holds fields only if older firmware saved it, or if 5002 or the factory default just set its fields. Build
// its payload from the fields. It then emulates the same card older firmware did. If the format is 0 or one the
// firmware doesn't have, the slot emulates only zero bits.
bool hidprox_slot_fill_raw(uint8_t *slot) {
    if (slot[HIDPROX_SLOT_BITS] == HIDPROX_RAW_BITS) {
        return true;
    }
    memset(slot + HIDPROX_SLOT_RAW, 0, HIDPROX_DATA_SIZE - HIDPROX_SLOT_RAW);
    wiegand_card_t card = hidprox_card_from_fields(slot);
    // Check the format, not pack()'s result. A P10004 card with zero fields packs to 0 and is still a card.
    if (!wiegand_format_supported(card.format)) {
        return false;
    }
    uint64_t raw = pack(&card);
    num_to_bytes(raw, HIDPROX_SLOT_RAW_SIZE, slot + HIDPROX_SLOT_RAW);
    slot[HIDPROX_SLOT_BITS] = HIDPROX_RAW_BITS;
    return true;
}

// fsk2a modulator
const nrf_pwm_sequence_t *hidprox_modulator(hidprox_codec *d, uint8_t *buf) {
    uint32_t hi = 0, mid = 0, bot = 0;
    uint64_t raw;
    if (hidprox_slot_get_raw(buf, &raw)) {
        hidprox_frame_from_raw(raw, &hi, &mid, &bot);
    }
    int k = 0;
    for (int i = 0; i < HIDPROX_RAW_SIZE; i++) {
        bool bit = false;
        if (i < 32) {
            bit = (hi >> (31 - i)) & 1;
        } else if (i < 64) {
            bit = (mid >> (63 - i)) & 1;
        } else {
            bit = (bot >> (95 - i)) & 1;
        }
        if (!bit) {
            for (int j = 0; j < LF_FSK2a_PWM_HI_FREQ_LOOP; j++) {
                m_hidprox_pwm_seq_vals[k].channel_0 = LF_FSK2a_PWM_HI_FREQ_TOP_VALUE / 2;
                m_hidprox_pwm_seq_vals[k].counter_top = LF_FSK2a_PWM_HI_FREQ_TOP_VALUE;
                k++;
            }
        } else {
            for (int j = 0; j < LF_FSK2a_PWM_LO_FREQ_LOOP; j++) {
                m_hidprox_pwm_seq_vals[k].channel_0 = LF_FSK2a_PWM_LO_FREQ_TOP_VALUE / 2;
                m_hidprox_pwm_seq_vals[k].counter_top = LF_FSK2a_PWM_LO_FREQ_TOP_VALUE;
                k++;
            }
        }
    }
    m_hidprox_pwm_seq.length = k * 4;
    return &m_hidprox_pwm_seq;
};

const protocol hidprox = {
    .tag_type = TAG_TYPE_HID_PROX,
    .data_size = HIDPROX_DATA_SIZE,
    .alloc = (codec_alloc)hidprox_codec_alloc,
    .free = (codec_free)hidprox_codec_free,
    .get_data = (codec_get_data)hidprox_get_data,
    .modulator = (modulator)hidprox_modulator,
    .decoder =
    {
        .start = (decoder_start)hidprox_decoder_start,
        .feed = (decoder_feed)hidprox_decoder_feed,
    },
};

uint8_t hidprox_t55xx_writer(uint64_t raw, uint32_t *blks) {
    blks[0] = T5577_HIDPROX_CONFIG;
    hidprox_frame_from_raw(raw, &blks[1], &blks[2], &blks[3]);
    return HIDPROX_T55XX_BLOCK_COUNT;
}
