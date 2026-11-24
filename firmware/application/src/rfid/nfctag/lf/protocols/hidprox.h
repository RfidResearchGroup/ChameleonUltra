#pragma once

#include "protocols.h"
#include "utils/fskdemod.h"
#include "wiegand.h"

#define HIDPROX_DATA_SIZE (16)
// The payload's length in bits: the Manchester-decoded bits after the preamble of HID Prox's 96-bit frame
#define HIDPROX_RAW_BITS (44)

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
    wiegand_card_t *card;
} hidprox_codec;

extern const protocol hidprox;

wiegand_card_t *hidprox_raw_decode(uint64_t raw, uint8_t format_hint);
void hidprox_frame_from_raw(uint64_t raw, uint32_t *hi, uint32_t *mid, uint32_t *bot);
uint8_t hidprox_t55xx_writer(uint64_t raw, uint32_t *blks);
