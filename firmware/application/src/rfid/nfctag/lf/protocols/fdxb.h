#pragma once

#include <stdint.h>

#include "protocols.h"

/*
 * FDX-B frame data: the 104 data bits of a frame, without the header and the
 * control bits. The bits are stored in the order they are sent, the first bit
 * sent in the top bit of byte 0. Proxmark3 prints the same 13 bytes as "Raw".
 *
 *   Bytes 0-7   : identification code. Each field is sent LSB first:
 *                 national code (38 bits), country code (10), data block
 *                 flag (1), RUDI bit (1), visual start digit (3), reserved (2),
 *                 user information (5), retagging counter (3), animal flag (1)
 *   Bytes 8-9   : CRC-16 over bytes 0-7
 *   Bytes 10-12 : trailer, not covered by the CRC
 */
#define FDXB_DATA_SIZE (13)
// Block 0 (configuration) and four data blocks.
#define FDXB_T55XX_BLOCK_COUNT (5)

extern const protocol fdxb;

uint8_t fdxb_t55xx_writer(uint8_t *fdxb_data, uint32_t *blks);
