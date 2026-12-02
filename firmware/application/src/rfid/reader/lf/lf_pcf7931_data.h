#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------
 * PCF7931XP/C "PIT" (Programmable Identification Transponder) reader/writer.
 *
 * 125 kHz, password-protected EEPROM transponder: 8 blocks x 16 bytes.
 *   block 0    : password (bytes 0-6, reads as 0 when PAC=1), PAC (byte 7
 *                bit 0), block-write-protection BWP (byte 8, bit n = block n)
 *   block 1    : sync pattern (bytes 0-7), RFB (byte 14 bits 0-2),
 *                RB1 (byte 14 bit 7), RLB (byte 15 bits 0-2)
 *   blocks 2-7 : user data
 * All fields are transmitted LSB first.  T0 = carrier period = 8 us.
 *
 * READ MODE: after power-up the tag transmits blocks RFB..RLB (block 1 first
 * when RB1 is set) forever, Conditioned-Diphase coded (64 T0 per bit, a
 * transition at every bit boundary plus one mid-bit for a '0'), each block
 * followed by a 384 T0 Program-Mode-Check (PMC) window.
 *
 * PROGRAM MODE: a 3 T0 field gap inside a PMC window switches the tag into
 * program mode.  Then each bit is a 128 T0 frame carrying one 6 T0 field gap,
 * early in the frame for '1' and late for '0'.  A byte write is
 *   password-indication, [56-bit password], mode(0), block(6), byte(4),
 *   data(8), even parity
 * followed by ~640 T0 of EEPROM programming; the tag then answers with the
 * block it just programmed ("read after write").
 * --------------------------------------------------------------------- */

#define PCF7931_BLOCK_COUNT     8
#define PCF7931_BLOCK_SIZE      16
#define PCF7931_MEM_SIZE        (PCF7931_BLOCK_COUNT * PCF7931_BLOCK_SIZE)  /* 128 */
#define PCF7931_PASSWORD_LEN    7   /* 56-bit password */

/* pcf7931_data_t.flags */
#define PCF7931_FLAG_NUMBERED   0x01  /* block numbers come from block 1 (RFB/RLB/RB1);
                                         otherwise RFB=0 and no RB1 were assumed */

typedef struct {
    uint8_t mem[PCF7931_MEM_SIZE];          /* decoded memory image               */
    uint8_t block_valid;                    /* bit n set => block n decoded       */
    uint8_t period;                         /* blocks per transmission cycle      */
    uint8_t flags;                          /* PCF7931_FLAG_*                     */
    uint8_t copies[PCF7931_BLOCK_COUNT];    /* agreeing copies behind each block  */
} pcf7931_data_t;

typedef struct {
    bool     verified;                      /* tag echoed the block with the new byte  */
    bool     rb_valid;                      /* a read-after-write block was decoded    */
    uint8_t  rb_block[PCF7931_BLOCK_SIZE];  /* the block the tag sent after programming */
    uint16_t first_rise_a;                  /* power-up timing measured before writing */
    uint16_t first_rise_b;                  /* ... and in the programming session      */
    uint16_t rb_offset;                     /* read-after-write start - end of frame   */
    uint16_t pulse_at;                      /* T0 of the PMC pulse                     */
    uint16_t tx_end;                        /* T0 where the programming frame ended    */
    uint16_t raw_start;                     /* T0 of the first debug-capture sample    */
} pcf7931_write_result_t;

/* pcf7931_capture_raw() sources */
#define PCF7931_RAW_CAPTURE     0   /* power the tag and capture the envelope   */
#define PCF7931_RAW_LAST_WRITE  1   /* the capture kept by the last debug write */

/**
 * Read the tag: power the field, decode its cyclic transmission on-device and
 * majority-vote every block over the repeated cycles.
 * @return STATUS_LF_TAG_OK if at least one block decoded, else STATUS_LF_TAG_NO_FOUND.
 */
uint8_t scan_pcf7931(pcf7931_data_t *out);

/**
 * Program one byte (bytewise mode) and verify it through the tag's
 * read-after-write block.  With `debug`, the envelope of the programming
 * session is kept for pcf7931_capture_raw(PCF7931_RAW_LAST_WRITE).
 * @return STATUS_LF_TAG_OK when the programming session ran (check res->verified),
 *         STATUS_LF_TAG_NO_FOUND when no tag answers, STATUS_PAR_ERR on bad arguments.
 */
uint8_t pcf7931_write_byte(uint8_t block, uint8_t byte_addr, uint8_t data,
                           const uint8_t pwd[PCF7931_PASSWORD_LEN], bool use_pwd,
                           bool debug, pcf7931_write_result_t *res);

/**
 * DEBUG: the raw envelope, one byte per carrier period.  With
 * PCF7931_RAW_CAPTURE and offset 0 a fresh capture after power-up is taken;
 * the chunk at `offset` is copied into out.
 * @return number of bytes copied (0 past the end of the capture).
 */
uint16_t pcf7931_capture_raw(uint8_t *out, uint16_t maxlen, uint16_t offset, uint8_t source);

#ifdef __cplusplus
}
#endif
