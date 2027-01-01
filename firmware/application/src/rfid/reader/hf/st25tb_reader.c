/*
 * ST25TB reader (INITIATE/SELECT/GET_UID/READ_BLOCK), ported from
 * SecLabz/ChameleonUnleashed (firmware/application/src/rfid/reader/hf/
 * st25tb_reader.c). Rides the exact same ISO14443-B physical layer as
 * nfcb_reader_scan()'s REQB/WUPB -> ATQB (CRC-B framing, ASK10% bit-banged
 * TX, BPSK-subcarrier software RX): see nfcb_reader.c's file header for how
 * that works, and nfcb_pcd_exchange() for the shared primitive both ride.
 *
 * Scope cut on the way in: no write, no tearoff, no anti-tear repair
 * database, and no anticollision retry-with-reset-inventory -- single tag
 * in the field only.
 */
#include "st25tb_reader.h"
#include "nfcb_reader.h"
#include "app_status.h"
#include "bsp_wdt.h"
#include <stdbool.h>
#include <string.h>
#define NRF_LOG_MODULE_NAME st25tb
#include "nrf_log.h"
NRF_LOG_MODULE_REGISTER();

enum {
    ST25TB_INITIATE = 0x06,
    ST25TB_SELECT = 0x0e,
    ST25TB_GET_UID = 0x0b,
    ST25TB_RESET_INVENTORY = 0x0c,
    ST25TB_READ_BLOCK = 0x08,
};

enum {
    ST25TB_UID_BYTES = 8,
    ST25TB_UID_FAMILY = 0xd0,
    ST25TB_UID_MANUFACTURER = 2,
    ST25TB_BLOCK_BYTES = 4,
    ST25TB_SYSTEM_BLOCK = 255,
    ST25TB_CHIP_ID_REPLY_BYTES = 3,
    ST25TB_BLOCK_REPLY_BYTES = 6,
    ST25TB_UID_REPLY_BYTES = 10,
};

/* Product code (UID byte uid[2]) to data block count, per gentilkiwi's
 * nfc-st25tb.c (libnfc examples, CC BY 4.0): an exact match first, then
 * (for the legacy SR* chips) the top six bits of the same byte. Checking
 * the exact table first matters -- 0x1b (ST25TB512-AC) also collides with
 * the legacy SRI512 code once shifted. SR176 (2-byte blocks, 15 blocks,
 * system block 15) is a different layout and is left unrecognized. */
struct st25tb_product {
    uint8_t code;
    uint8_t data_blocks;
};

static const struct st25tb_product ST25TB_EXACT[] = {
    { 0x1b, 16 },  /* ST25TB512-AC */
    { 0x33, 16 },  /* ST25TB512-AT */
    { 0x3f, 64 },  /* ST25TB02K */
    { 0x1f, 128 }, /* ST25TB04K */
};

static const struct st25tb_product ST25TB_LEGACY_SHIFTED[] = {
    { 0, 128 },  /* SRI4K(s) */
    { 3, 128 },  /* SRIX4K */
    { 4, 16 },   /* SRIX512 */
    { 6, 16 },   /* SRI512 */
    { 7, 128 },  /* SRI4K */
    { 12, 16 },  /* SRT512 */
    { 15, 64 },  /* SRI2K */
};

/* 0 if uid[2] doesn't match a known product (no block layout to assume). */
static uint8_t st25tb_data_blocks(uint8_t product_code) {
    for (unsigned i = 0; i < sizeof(ST25TB_EXACT) / sizeof(ST25TB_EXACT[0]); i++)
        if (ST25TB_EXACT[i].code == product_code)
            return ST25TB_EXACT[i].data_blocks;
    uint8_t shifted = product_code >> 2;
    for (unsigned i = 0; i < sizeof(ST25TB_LEGACY_SHIFTED) / sizeof(ST25TB_LEGACY_SHIFTED[0]); i++)
        if (ST25TB_LEGACY_SHIFTED[i].code == shifted)
            return ST25TB_LEGACY_SHIFTED[i].data_blocks;
    return 0;
}

/* Software bit-banged TX only (no hardware-DMA-accelerated path, same cut
 * as nfcb_reader.c), so these match ChameleonUnleashed's non-hardware-TX
 * capture windows in st25tb_capture_samples(). */
#define ST25TB_SHORT_IQ_SAMPLES 2048u
#define ST25TB_UID_IQ_SAMPLES 3072u

static uint16_t failure_status(void) {
    return nfcb_spi_ok() ? STATUS_HF_TAG_NO : STATUS_HF_ERR_STAT;
}

uint16_t st25tb_reader_scan(uint8_t *out, uint16_t *out_len) {
    if (!nfcb_open()) {
        nfcb_close();
        return STATUS_HF_ERR_STAT;
    }
    uint8_t frame[2], reply[ST25TB_UID_REPLY_BYTES];
    frame[0] = ST25TB_INITIATE;
    frame[1] = 0;
    /* Deeper ASK first, as the original does for reads; on a miss reset the
     * tag to Inventory and retry shallow. */
    nfcb_depth(true);
    bool found = nfcb_pcd_exchange(frame, 2, ST25TB_SHORT_IQ_SAMPLES, ST25TB_CHIP_ID_REPLY_BYTES, reply);
    if (!found && nfcb_spi_ok()) {
        uint8_t reset = ST25TB_RESET_INVENTORY;
        nfcb_pcd_exchange(&reset, 1, ST25TB_SHORT_IQ_SAMPLES, ST25TB_CHIP_ID_REPLY_BYTES, reply);
        nfcb_depth(false);
        found = nfcb_pcd_exchange(frame, 2, ST25TB_SHORT_IQ_SAMPLES, ST25TB_CHIP_ID_REPLY_BYTES, reply);
    }
    if (!found) {
        NFCB_LOG("st25tb: initiate failed");
        uint16_t status = failure_status();
        nfcb_close();
        return status;
    }
    uint8_t chip_id = reply[0];
    frame[0] = ST25TB_SELECT;
    frame[1] = chip_id;
    if ((!nfcb_pcd_exchange(frame, 2, ST25TB_SHORT_IQ_SAMPLES, ST25TB_CHIP_ID_REPLY_BYTES, reply) &&
            !nfcb_pcd_exchange(frame, 2, ST25TB_SHORT_IQ_SAMPLES, ST25TB_CHIP_ID_REPLY_BYTES, reply)) ||
            reply[0] != chip_id) {
        NFCB_LOG("st25tb: select failed chip=0x%02x", chip_id);
        uint16_t status = failure_status();
        nfcb_close();
        return status;
    }
    frame[0] = ST25TB_GET_UID;
    if (!nfcb_pcd_exchange(frame, 1, ST25TB_UID_IQ_SAMPLES, ST25TB_UID_REPLY_BYTES, reply) &&
            !nfcb_pcd_exchange(frame, 1, ST25TB_UID_IQ_SAMPLES, ST25TB_UID_REPLY_BYTES, reply)) {
        NFCB_LOG("st25tb: get_uid failed");
        uint16_t status = failure_status();
        nfcb_close();
        return status;
    }
    uint8_t uid[ST25TB_UID_BYTES];
    for (unsigned i = 0; i < ST25TB_UID_BYTES; i++)
        uid[i] = reply[ST25TB_UID_BYTES - 1 - i];
    uint8_t data_blocks = 0;
    if (uid[0] == ST25TB_UID_FAMILY && uid[1] == ST25TB_UID_MANUFACTURER)
        data_blocks = st25tb_data_blocks(uid[2]);
    bool known = data_blocks != 0;
    memcpy(out, uid, ST25TB_UID_BYTES);
    NFCB_LOG("st25tb: uid ok chip=0x%02x known=%d blocks=%d", chip_id, known, data_blocks);
    out[ST25TB_UID_BYTES] = chip_id;
    out[ST25TB_UID_BYTES + 1] = known;
    out[ST25TB_UID_BYTES + 2] = known ? data_blocks + 1 : 0;
    unsigned n = 0;
    uint8_t block_reply[ST25TB_BLOCK_REPLY_BYTES];
    for (unsigned block = 0; known && block <= data_blocks && nfcb_spi_ok(); block++) {
        frame[0] = ST25TB_READ_BLOCK;
        frame[1] = block == data_blocks ? ST25TB_SYSTEM_BLOCK : (uint8_t)block;
        bsp_wdt_feed();
        /* One retry per block. */
        if (!nfcb_pcd_exchange(frame, 2, ST25TB_SHORT_IQ_SAMPLES, ST25TB_BLOCK_REPLY_BYTES,
                block_reply) &&
                !nfcb_pcd_exchange(frame, 2, ST25TB_SHORT_IQ_SAMPLES, ST25TB_BLOCK_REPLY_BYTES,
                block_reply))
            break;
        memcpy(out + ST25TB_UID_BYTES + 3 + n * ST25TB_BLOCK_BYTES, block_reply, ST25TB_BLOCK_BYTES);
        n++;
    }
    nfcb_close();
    *out_len = ST25TB_UID_BYTES + 3 + n * ST25TB_BLOCK_BYTES;
    return STATUS_HF_TAG_OK;
}
