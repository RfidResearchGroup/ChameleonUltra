#include "lf_reader_main.h"

#include <stdbool.h>
#include "bsp_delay.h"
#include "bsp_time.h"
#include "hex_utils.h"
#include "lf_125khz_radio.h"
#include "lf_reader_data.h"
#include "protocols/em410x.h"
#include "protocols/hidprox.h"
#include "protocols/idteck.h"
#include "protocols/indala.h"
#include "protocols/ioprox.h"
#include "protocols/t55xx.h"
#include "protocols/jablotron.h"
#include "protocols/pac.h"
#include "protocols/paradox.h"
#include "protocols/viking.h"
#include "protocols/pyramid.h"

#define NRF_LOG_MODULE_NAME lf_main
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

// The default card search is available N Millisecond timeout
static uint32_t g_timeout_readem_ms = 500;

/**
 * Search EM410X tag
 */
uint8_t scan_em410x(uint8_t *uid) {
    if (em410x_read(uid, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * Search HID Prox tag
 */
uint8_t scan_hidprox(uint8_t *data, uint8_t format_hint) {
    if (hidprox_read(data, format_hint, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * @brief Search ioProx tag
 * @param output 16 bytes ioprox_codec_t->data layout: version, facility code, card number, raw8
 * @return STATUS_LF_TAG_OK on success
 */
uint8_t scan_ioprox(uint8_t *data, uint8_t format_hint) {
    if (ioprox_read(data, format_hint, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * Search Paradox tag
 */
uint8_t scan_paradox(uint8_t *data) {
    if (paradox_read(data, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * @brief Decode raw8 data to structured ioProx format
 * @param raw8 Input 8 bytes
 * @param output 16 bytes ioprox_codec_t->data layout: version, facility code, card number, raw8
 * @return STATUS_SUCCESS on success
 */
uint8_t decode_ioprox_raw(uint8_t *raw8, uint8_t *output) {
    if (ioprox_decode_raw_to_data(raw8, output)) {
        return STATUS_SUCCESS;
    }
    return STATUS_CMD_ERR;
}

/**
 * @brief Encode ioProx parameters to structured ioProx format
 * @param ver Version byte
 * @param fc Facility code byte
 * @param cn Card number (16-bit)
 * @param out 16 bytes ioprox_codec_t->data layout: version, facility code, card number, raw8
 * @return STATUS_SUCCESS on success
 */
uint8_t encode_ioprox_params(uint8_t ver, uint8_t fc, uint16_t cn, uint8_t *out) {
    if (ioprox_encode_params_to_data(ver, fc, cn, out)) {
        return STATUS_SUCCESS;
    }
    return STATUS_CMD_ERR;
}

/**
 * Search PAC/Stanley tag
 */
uint8_t scan_pac(uint8_t *card_id) {
    if (pac_read(card_id, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * Search Viking tag
 */
uint8_t scan_viking(uint8_t *uid) {
    if (viking_read(uid, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * Search Jablotron tag
 */
uint8_t scan_jablotron(uint8_t *uid) {
    if (jablotron_read(uid, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * Search Farpointe/Pyramid tag
 */
uint8_t scan_pyramid(uint8_t *data) {
    if (pyramid_read(data, g_timeout_readem_ms)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

/**
 * Try reset t55XX tag passwords by enumerating old passwords.
 */
static void try_reset_t55xx_passwd(uint32_t new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count) {
    for (uint8_t i = 0; i < old_passwd_count; i++) {
        uint32_t old_passwd = bytes_to_num(old_passwds + i * 4, 4);
        t55xx_reset_passwd(old_passwd, new_passwd);
    }
    t55xx_reset_passwd(new_passwd, new_passwd);
}

/**
 * Write card data to t55xx
 *
 * new_passwd is always stored in block 7; use_passwd decides whether block 0 turns password mode on.
 * The two are independent, so any value, 00000000 included, can be a password.
 */
static uint8_t write_t55xx(uint32_t *blks, uint8_t blk_count, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t passwd = bytes_to_num(new_passwd, 4);

    // The reset below runs either way, so a tag protected with one of the old passwords is
    // re-keyed to `passwd` first and accepts the writes that follow, including a block 0 without PWD.
    if (use_passwd && blk_count > 0) {
        blks[0] |= T5577_PWD;
    }

    start_lf_125khz_radio();
    bsp_delay_ms(4);  // The T5577 needs ~4 ms to power up before it accepts a command

    try_reset_t55xx_passwd(passwd, old_passwds, old_passwd_count);
    t55xx_write_data(passwd, blks, blk_count);

    stop_lf_125khz_radio();

    // writing results should be verified by upper computer
    return STATUS_LF_TAG_OK;
}

/**
 * Write em410x card data to t55xx
 */
uint8_t write_em410x_to_t55xx(uint8_t *uid, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = em410x_t55xx_writer(uid, blks);
    if (blk_count == 0) {
        return STATUS_PAR_ERR;
    }
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

uint8_t write_em410x_electra_to_t55xx(uint8_t *uid, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = em410x_electra_t55xx_writer(uid, blks);
    if (blk_count == 0) {
        return STATUS_PAR_ERR;
    }
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Write hidprox card data to t55xx
 */
uint8_t write_hidprox_to_t55xx(uint8_t format, uint32_t fc, uint64_t cn, uint32_t il, uint32_t oem, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    wiegand_card_t card = {
        .format = format,
        .card_number = cn,
        .facility_code = fc,
        .issue_level = il,
        .oem = oem,
    };
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = hidprox_t55xx_writer(&card, blks);
    if (blk_count == 0) {
        return STATUS_PAR_ERR;
    }
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Write ioprox card data to t55xx
 */
uint8_t write_ioprox_to_t55xx(uint8_t *card_data, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    // Prepare T5577 block array: index 0 = config word, 1-2 = data blocks
    uint32_t blks[3] = {0x00};

    uint8_t blk_count = ioprox_t55xx_writer(card_data, blks);

    if (blk_count == 0) {
        return STATUS_PAR_ERR;
    }

    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Write viking card data to t55xx
 */
uint8_t write_viking_to_t55xx(uint8_t *uid, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = viking_t55xx_writer(uid, blks);
    if (blk_count == 0) {
        return STATUS_PAR_ERR;
    }
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

uint8_t write_pac_to_t55xx(uint8_t *data, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = pac_t55xx_writer(data, blks);
    if (blk_count == 0) return STATUS_PAR_ERR;
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Write jablotron card data to t55xx
 */
uint8_t write_jablotron_to_t55xx(uint8_t *uid, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = jablotron_t55xx_writer(uid, blks);
    if (blk_count == 0) {
        return STATUS_PAR_ERR;
    }
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Write IDTECK card data to t55xx (PSK1 RF/32, 64-bit frame).
 */
uint8_t write_idteck_to_t55xx(uint8_t *data, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = idteck_t55xx_writer(data, blks);
    if (blk_count == 0) return STATUS_PAR_ERR;
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Write Paradox card data to t55xx (FSK2a RF/50, 96-bit frame).
 *
 * T5577 provides no write acknowledgement; caller must read the tag back.
 */
uint8_t write_paradox_to_t55xx(uint8_t *data, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[PARADOX_T55XX_BLOCK_COUNT] = {0x00};
    uint8_t blk_count = paradox_t55xx_writer(data, blks);
    if (blk_count == 0) return STATUS_PAR_ERR;
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

/**
 * Set the LF card scanning timeout value (in milliseconds).
 */
void set_scan_tag_timeout(uint32_t ms) { g_timeout_readem_ms = ms; }

// An Indala read takes several 33ms captures and needs two to agree, so it gets a
// longer budget than the other scans' default. 3s covers the whole phase rotation
// in lf_indala_data.c (8 phases x 8 captures), so the backup phases get tried.
#define INDALA_READ_TIMEOUT_MS 3000

uint8_t scan_indala(uint8_t *data) {
    uint32_t timeout = g_timeout_readem_ms > INDALA_READ_TIMEOUT_MS ? g_timeout_readem_ms : INDALA_READ_TIMEOUT_MS;
    if (indala_read(data, timeout)) {
        return STATUS_LF_TAG_OK;
    }
    return STATUS_LF_TAG_NO_FOUND;
}

uint8_t write_indala_to_t55xx(uint8_t *data, uint8_t *new_passwd, uint8_t *old_passwds, uint8_t old_passwd_count, bool use_passwd) {
    uint32_t blks[7] = {0x00};
    uint8_t blk_count = indala_t55xx_writer(data, blks);
    if (blk_count == 0) return STATUS_PAR_ERR;
    return write_t55xx(blks, blk_count, new_passwd, old_passwds, old_passwd_count, use_passwd);
}

#if defined(PROJECT_CHAMELEON_ULTRA)
/**
 * Write a single raw 32-bit word to a T55xx block.
 *
 * Unlike write_em410x_to_t55xx() and friends, this writes the exact word
 * supplied with no protocol encoding — useful for custom configuration
 * words, recovery of locked tags, or scripted programming.
 *
 * Only available on Chameleon Ultra (Lite has no LF writer hardware).
 *
 * @param block      Block number (0-7 for page 0, 0-3 for page 1)
 * @param word       32-bit data word to write
 * @param passwd     Password for password-protected write (ignored when use_passwd is false)
 * @param use_passwd true = password-protected write, false = open write
 * @param page1      true = target page 1, false = page 0
 * @return           STATUS_LF_TAG_OK always (T55xx gives no ACK; verify by reading back)
 */
uint8_t lf_t55xx_write_block(uint8_t block, uint32_t word, uint32_t passwd, bool use_passwd, bool page1) {
    uint8_t opcode = page1 ? T5577_OPCODE_PAGE1 : T5577_OPCODE_PAGE0;
    uint32_t *pwd_ptr = use_passwd ? &passwd : NULL;

    start_lf_125khz_radio();
    bsp_delay_ms(4);  // The T5577 needs ~4 ms to power up before it accepts a command

    t55xx_send_cmd(opcode, pwd_ptr, 0, &word, block);
    t55xx_send_cmd(T5577_OPCODE_RESET, NULL, 0, NULL, 0);

    stop_lf_125khz_radio();
    return STATUS_LF_TAG_OK;
}

/**
 * Capture a T55xx block. Thin wrapper over t55xx_read() (protocols/t55xx.h)
 * so app_cmd.c doesn't need to include the protocol header directly.
 *
 * @param dl_mode downlink encoding: 0 fixed, 1 long leading ref, 2 leading zero, 3 1-of-4
 * @return number of items written to out
 */
uint16_t lf_t55xx_read_block(uint8_t rf_n, uint8_t mode, uint8_t modulation, uint8_t downlink,
                             uint8_t use_passwd, uint32_t passwd, uint8_t block, uint8_t page1,
                             uint8_t dl_mode, uint8_t *out, uint16_t max_out, uint32_t timeout_ms) {
    t55xx_set_downlink_mode(dl_mode);
    uint16_t n = t55xx_read(rf_n, mode, modulation, downlink, use_passwd, passwd,
                            block, page1, out, max_out, timeout_ms);
    t55xx_set_downlink_mode(0);  // back to fixed for the next, unrelated command
    return n;
}
#endif
