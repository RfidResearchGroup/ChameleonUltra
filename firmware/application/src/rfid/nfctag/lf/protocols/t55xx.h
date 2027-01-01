#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#define T5577_BLOCK_COUNT 8

// t5577 block 0 definitions, thanks proxmark3!
#define T5577_POR_DELAY 0x00000001
#define T5577_ST_TERMINATOR 0x00000008
#define T5577_PWD 0x00000010
#define T5577_MAXBLOCK_SHIFT 5
#define T5577_AOR 0x00000200
#define T5577_PSKCF_RF_2 0
#define T5577_PSKCF_RF_4 0x00000400
#define T5577_PSKCF_RF_8 0x00000800
#define T5577_MODULATION_DIRECT 0
#define T5577_MODULATION_PSK1 0x00001000
#define T5577_MODULATION_PSK2 0x00002000
#define T5577_MODULATION_PSK3 0x00003000
#define T5577_MODULATION_FSK1 0x00004000
#define T5577_MODULATION_FSK2 0x00005000
#define T5577_MODULATION_FSK1a 0x00006000
#define T5577_MODULATION_FSK2a 0x00007000
#define T5577_MODULATION_MANCHESTER 0x00008000
#define T5577_MODULATION_BIPHASE 0x00010000
#define T5577_MODULATION_DIPHASE 0x00018000
#define T5577_X_MODE 0x00020000
#define T5577_BITRATE_RF_8 0
#define T5577_BITRATE_RF_16 0x00040000
#define T5577_BITRATE_RF_32 0x00080000
#define T5577_BITRATE_RF_40 0x000C0000
#define T5577_BITRATE_RF_50 0x00100000
#define T5577_BITRATE_RF_64 0x00140000
#define T5577_BITRATE_RF_100 0x00180000
#define T5577_BITRATE_RF_128 0x001C0000
#define T5577_TESTMODE_DISABLED 0x60000000

#define T5577_OPCODE_RESET 0x00
#define T5577_OPCODE_PAGE0 0x02
#define T5577_OPCODE_PAGE1 0x03
#define T5577_EM410X_64_CONFIG (  \
    T5577_BITRATE_RF_64 |         \
    T5577_MODULATION_MANCHESTER | \
    (2 << T5577_MAXBLOCK_SHIFT))

#define T5577_EM410X_ELECTRA_CONFIG ( \
    T5577_BITRATE_RF_64 |            \
    T5577_MODULATION_MANCHESTER |    \
    (4 << T5577_MAXBLOCK_SHIFT))

#define T5577_HIDPROX_CONFIG ( \
    T5577_BITRATE_RF_50 |      \
    T5577_MODULATION_FSK2a |   \
    (3 << T5577_MAXBLOCK_SHIFT))

// Paradox uses FSK2a at RF/50 and three data blocks.
#define T5577_PARADOX_CONFIG ( \
    T5577_BITRATE_RF_50 |      \
    T5577_MODULATION_FSK2a |   \
    (3 << T5577_MAXBLOCK_SHIFT))

#define T5577_IOPROX_CONFIG ( \
    T5577_BITRATE_RF_64 |      \
    T5577_MODULATION_FSK2a |   \
    (2 << T5577_MAXBLOCK_SHIFT))

#define T5577_VIKING_CONFIG (     \
    T5577_BITRATE_RF_32 |         \
    T5577_MODULATION_MANCHESTER | \
    (2 << T5577_MAXBLOCK_SHIFT))

#define T5577_PAC_CONFIG (        \
    T5577_MODULATION_DIRECT |     \
    T5577_BITRATE_RF_32 |         \
    (4 << T5577_MAXBLOCK_SHIFT))

#define T5577_INDALA_64_CONFIG ( \
    T5577_MODULATION_PSK1 |      \
    T5577_BITRATE_RF_32 |        \
    (2 << T5577_MAXBLOCK_SHIFT))

#define T5577_JABLOTRON_CONFIG (  \
    T5577_MODULATION_DIPHASE |    \
    T5577_BITRATE_RF_64 |         \
    (2 << T5577_MAXBLOCK_SHIFT))

// IDTECK: PSK1 at RF/32, subcarrier = carrier/2 (RF_2), 2 data blocks (64-bit frame).
#define T5577_IDTECK_CONFIG (     \
    T5577_BITRATE_RF_32 |         \
    T5577_MODULATION_PSK1 |       \
    T5577_PSKCF_RF_2 |            \
    (2 << T5577_MAXBLOCK_SHIFT))

#if defined(PROJECT_CHAMELEON_ULTRA)
void t55xx_write_data(uint32_t passwd, uint32_t *blks, uint8_t blk_count);
void t55xx_reset_passwd(uint32_t old_passwd, uint32_t new_passwd);
void t55xx_send_cmd(uint8_t opcode, uint32_t *passwd, uint8_t data_len, uint32_t *data, uint8_t block);

// Downlink coding, same numbering PM3 uses: 0 fixed (default), 1 long leading
// reference, 2 leading zero, 3 1-of-4. Applies to every t55xx_send_cmd() call
// (read and write alike) until changed again -- many real-world T5577 clones
// only answer a non-default downlink, which is why read needs this even
// though the existing write path has gotten by without it so far.
void t55xx_set_downlink_mode(uint8_t mode);

/**
 * @brief Capture a T55xx block. mode 0 returns Manchester/biphase-demodulated
 *        bits; mode 1 returns raw edge-interval bytes for inspection. mode 2
 *        (raw SAADC envelope amplitude) is reserved in the wire format but
 *        not yet implemented -- see the .c file.
 *
 * @param rf_n       bitrate divisor (0 => 32); demod modes only
 * @param mode       0 = Manchester/biphase-demod bits, 1 = raw edge intervals
 * @param modulation 0 = Manchester, 1 = biphase/diphase (mode 0 only)
 * @param downlink   1 = send the addressed read command first; 0 = capture
 *                   the free-running regular-read stream
 * @param use_passwd password-protected read (downlink only)
 * @param passwd     32-bit password
 * @param block      block number
 * @param page1      target page 1
 * @param out        caller buffer: intervals, or 1-bit-per-byte demod bits
 * @param max_out    capacity of out
 * @param timeout_ms capture window
 * @return number of items written (bits for demod, else bytes)
 */
uint16_t t55xx_read(uint8_t rf_n, uint8_t mode, uint8_t modulation, uint8_t downlink,
                    uint8_t use_passwd, uint32_t passwd,
                    uint8_t block, uint8_t page1,
                    uint8_t *out, uint16_t max_out, uint32_t timeout_ms);
#endif
#ifdef __cplusplus
}
#endif
