#pragma once

#include <stdint.h>
#include "protocols.h"
#include "fskdemod.h"

// Farpointe / Pyramid (FSK2a, RF/50, 128-bit frame).
//
// Emulation: the full 128-bit on-air frame (preamble + Wiegand data + parity +
// CRC) is stored verbatim as 16 bytes and replayed by the modulator; no
// encoding is performed on-device.
//
// Reading: ADC samples are FSK-demodulated to a raw bitstream, the 16-bit
// frame header {0x15, 1} (bytes 00 01) is located, then odd parity (every 8th
// bit) and a CRC-8/Maxim trailer are validated. The header is the start of the
// standard 24-bit preamble; frames which do not carry the preamble in full are
// read as well, and stored and emulated like any other frame.
// The 16-byte frame recovered on a valid read matches the emulation layout, so
// a read result can be written straight into a slot. Card number / format
// length are decoded host-side by the CLI.

#define PYRAMID_DATA_SIZE 16   // 128-bit frame, MSB-first
#define PYRAMID_RAW_BITS 128
#define PYRAMID_MAX_BITS 256   // bit ring buffer for the reader (~2 frames)

// T5577: block 0 selects FSK2a at RF/50 with four data blocks; blocks 1..4 hold
// the frame as it is sent, most significant bit first.
#define PYRAMID_T55XX_BLOCK_COUNT (5)

typedef struct {
    fsk_t *modem;                   // FSK demodulator (reader path only)
    uint8_t bits[PYRAMID_MAX_BITS]; // recovered raw bitstream
    uint16_t bit_len;
    uint8_t data[PYRAMID_DATA_SIZE];
} pyramid_codec_t;

/** @brief Lay a 16-byte frame out as the T5577 blocks of a Pyramid card.
 *  @param frame  The 16-byte frame
 *  @param blks   Receives PYRAMID_T55XX_BLOCK_COUNT blocks
 *  @return The number of blocks written to blks
 */
uint8_t pyramid_t55xx_writer(const uint8_t *frame, uint32_t *blks);

extern const protocol pyramid;
