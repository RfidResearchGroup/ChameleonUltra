#pragma once

#include <stdbool.h>
#include <stdint.h>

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

uint8_t fdxb_t55xx_writer(uint8_t *fdxb_data, uint32_t *blks);

/*
 * Reading, from samples of the envelope, one a carrier cycle: see "Reading"
 * in fdxb.c. A fold is two frames long, 8192 carrier cycles, in cells of 4
 * cycles.
 */
#define FDXB_FOLD_CELLS (2048)

typedef struct {
    // For each cell, the sum of the samples that fell in it, each as its
    // difference from the mean of its block, and how many times samples were
    // added to it: four at a time.
    int32_t sum[FDXB_FOLD_CELLS];
    uint8_t count[FDXB_FOLD_CELLS];
    // Cells that have no sample yet.
    uint16_t empty;
} fdxb_fold;

void fdxb_fold_start(fdxb_fold *fold);
void fdxb_fold_add(fdxb_fold *fold, const int16_t *samples, uint16_t length, uint32_t place);
bool fdxb_fold_frame(const fdxb_fold *fold, uint8_t *data);
