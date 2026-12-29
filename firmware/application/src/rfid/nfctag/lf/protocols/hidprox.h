#pragma once

#include "protocols.h"
#include "utils/fskdemod.h"
#include "wiegand.h"

// The payload's length in bits: the Manchester-decoded bits after the preamble of HID Prox's 96-bit frame
#define HIDPROX_RAW_BITS (44)

// A slot's data, and the decoder's output (20 bytes):
//   0-12   the fields: format, FC (4), CN (5), issue level, OEM (2), big-endian. Format 0 means the payload
//          doesn't match any format. Clients show the fields. 3002, 5002 and 5003 carry the fields only.
//   13-18  the payload, big-endian
//   19     the payload's bit count: HIDPROX_RAW_BITS, or 0 if the slot holds fields only
// Emulation and T5577 writes use the payload. Older firmware saved only the fields. Such a record loads with bytes 13
// to 15 undefined (FDS stores whole words) and bytes 16 to 19 zeroed. Byte 19 then marks the slot as fields only.
#define HIDPROX_FIELDS_SIZE (13)
#define HIDPROX_SLOT_RAW (13)
#define HIDPROX_SLOT_RAW_SIZE (6)
#define HIDPROX_SLOT_BITS (19)
#define HIDPROX_DATA_SIZE (20)

typedef enum {
    STATE_SOF,
    STATE_DATA_LO,
    STATE_DATA_HI,
    STATE_DONE,
} hidprox_codec_state_t;

typedef struct {
    uint8_t data[HIDPROX_DATA_SIZE];

    bool bit;
    uint8_t sof;
    uint64_t raw;
    uint8_t raw_length;
    uint64_t last_raw;  // the last complete frame's payload, valid if have_last is true
    bool have_last;

    fsk_t *modem;
    hidprox_codec_state_t state;

    uint8_t format_hint;
    bool any_format;  // if true, a read also returns a card that no format matches, as format 0
    wiegand_card_t *card;
} hidprox_codec;

extern const protocol hidprox;

wiegand_card_t *hidprox_raw_decode(uint64_t raw, uint8_t format_hint);
wiegand_card_t hidprox_card_from_fields(const uint8_t *fields);
void hidprox_frame_from_raw(uint64_t raw, uint32_t *hi, uint32_t *mid, uint32_t *bot);
void hidprox_slot_set_raw(uint8_t *slot, uint64_t raw, uint8_t format_hint);
void hidprox_slot_set_fields(uint8_t *slot, const uint8_t *fields);
bool hidprox_slot_get_raw(const uint8_t *slot, uint64_t *raw);
bool hidprox_slot_fill_raw(uint8_t *slot);
uint8_t hidprox_t55xx_writer(uint64_t raw, uint32_t *blks);
