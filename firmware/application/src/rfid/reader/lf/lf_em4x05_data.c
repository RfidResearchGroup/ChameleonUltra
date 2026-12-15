/*
 * EM4205 / EM4305 uplink: READ word and tag scan.
 *
 * The tag answers a READ with the preamble 00001010 and a 45-bit word in its
 * configured modulation. Manchester and bi-phase at RF/64 and RF/32 are
 * decoded, with the same envelope polarity as the EM410x reader: the answer
 * comes from the same modulator as the tag's default read.
 */
#include "lf_em4x05_data.h"

#include <string.h>

#include "app_status.h"
#include "bsp_delay.h"
#include "bsp_time.h"
#include "circular_buffer.h"
#include "lf_125khz_radio.h"
#include "lf_reader_data.h"

#include "utils/manchester.h"
#include "utils/diphase.h"

#define NRF_LOG_MODULE_NAME lf_em4x05
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

#define EM4X05_CB_SIZE        256
/* Preamble is 00001010. The edge that ends the silence before it only
 * re-synchronises the decoder, so its first bit never comes out: match the
 * last 6 bits, which still leaves 13 parity checks behind it. */
#define EM4X05_PREAMBLE       0x0A
#define EM4X05_PREAMBLE_BITS  6
#define EM4X05_WORD_BITS      45
#define EM4X05_ANSWER_BITS    (EM4X05_PREAMBLE_BITS + EM4X05_WORD_BITS)
#define EM4X05_READ_TIMEOUT   80   /* ms: 53 bits at RF/64 take ~27 ms */
#define EM4X05_READ_ATTEMPTS  3

/* Falling-edge intervals in carrier cycles: 1T, 1.5T, 2T of the bit period. */
static uint8_t period_with(uint8_t interval, uint8_t t1, uint8_t jitter) {
    uint8_t t15 = t1 + t1 / 2, t2 = t1 * 2;
    if (interval >= t1 - jitter && interval <= t1 + jitter) return 0;
    if (interval >= t15 - jitter && interval <= t15 + jitter) return 1;
    if (interval >= t2 - jitter && interval <= t2 + jitter) return 2;
    return 3;
}

static uint8_t period_rf64(uint8_t interval) { return period_with(interval, 64, 16); }
static uint8_t period_rf32(uint8_t interval) { return period_with(interval, 32, 8); }

/* Parse the 45 bits after the preamble; window bit 44 is the first data bit. */
static bool em4x05_parse_word(uint64_t window, uint32_t *word) {
    uint32_t w = 0;
    uint8_t col = 0;
    int pos = EM4X05_WORD_BITS - 1;
    for (uint8_t byte = 0; byte < 4; byte++) {
        uint8_t row = 0;
        for (uint8_t i = 0; i < 8; i++) {
            uint8_t b = (window >> pos--) & 1;
            w |= (uint32_t)b << (byte * 8 + i);
            row ^= b;
            col ^= (uint8_t)(b << i);
        }
        if (((window >> pos--) & 1) != row) return false;
    }
    for (uint8_t i = 0; i < 8; i++) {
        if (((window >> pos--) & 1) != ((col >> i) & 1)) return false;
    }
    if ((window >> pos) & 1) return false;  // stop bit
    *word = w;
    return true;
}

static bool em4x05_match(uint64_t window, uint32_t *word) {
    const uint64_t mask = (1ULL << EM4X05_ANSWER_BITS) - 1;
    window &= mask;
    return ((window >> EM4X05_WORD_BITS) & ((1u << EM4X05_PREAMBLE_BITS) - 1)) == EM4X05_PREAMBLE &&
           em4x05_parse_word(window, word);
}

typedef struct {
    manchester modem;
    diphase biphase;
    bool use_biphase;
    bool initial_boundary;
    bool exhausted;
    uint64_t window;
    uint8_t count;
} em4x05_rx_t;

static bool em4x05_rx_feed(em4x05_rx_t *rx, uint8_t interval, uint32_t *word, bool ack) {
    if (ack && rx->exhausted) return false;
    bool bits[2];
    int8_t len = 0;
    if (rx->use_biphase) diphase_feed(&rx->biphase, interval, bits, &len);
    else manchester_feed(&rx->modem, interval, bits, &len);
    if (len < 0) {
        if (ack && rx->count > 0) rx->exhausted = true;
        manchester_reset(&rx->modem);
        rx->biphase.boundary = rx->initial_boundary;
        rx->count = 0;
        return false;
    }
    for (int8_t i = 0; i < len; i++) {
        rx->window = (rx->window << 1) | (bits[i] ? 1 : 0);
        if (rx->count < EM4X05_ANSWER_BITS) rx->count++;
        // ACK is only the initial preamble, never a sliding match in default-read data.
        // Edge acquisition can lose one or two leading zeroes of 00001010.
        if (ack) {
            if (rx->count >= 6 && rx->count <= 8 && rx->window == EM4X05_PREAMBLE) return true;
            if (rx->count >= 8) { rx->exhausted = true; return false; }
        } else if (rx->count == EM4X05_ANSWER_BITS && em4x05_match(rx->window, word)) {
            return true;
        }
    }
    return false;
}

static circular_buffer g_cb;
static volatile bool m_em4x05_capturing = false;

static void em4x05_edge_cb(void) {
    if (!m_em4x05_capturing) {
        return;
    }
    uint32_t ticks = lf_125khz_radio_edge_interval();
    uint16_t val = ticks > UINT16_MAX ? UINT16_MAX : (uint16_t)ticks;
    cb_push_back(&g_cb, &val);
}

static bool em4x05_exchange(uint8_t command, uint8_t addr, uint32_t data, uint32_t *word, uint32_t timeout_ms) {
    if (!cb_init(&g_cb, EM4X05_CB_SIZE, sizeof(uint16_t))) {
        return false;
    }
    m_em4x05_capturing = false;
    register_rio_callback(em4x05_edge_cb);
    lf_125khz_radio_gpiote_capture_enable();

    if (command == EM4X05_CMD_LOGIN) em4x05_send_login(data);
    else if (command == EM4X05_CMD_WRITE) em4x05_send_write(addr, data);
    else em4x05_send_read(addr);

    (void)lf_125khz_radio_edge_interval();
    m_em4x05_capturing = true;

    // Bi-phase can begin at a boundary or mid-bit depending on the initial envelope level.
    em4x05_rx_t rx[6] = {
        {.modem = {.sync = true, .rp = period_rf64}},
        {.modem = {.sync = true, .rp = period_rf32}},
        {.biphase = {.boundary = false, .rp = period_rf64}, .use_biphase = true},
        {.biphase = {.boundary = false, .rp = period_rf32}, .use_biphase = true},
        {.biphase = {.boundary = true, .rp = period_rf64}, .use_biphase = true, .initial_boundary = true},
        {.biphase = {.boundary = true, .rp = period_rf32}, .use_biphase = true, .initial_boundary = true},
    };
    bool ok = false;
    autotimer *p_at = bsp_obtain_timer(0);
    while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
        uint16_t interval = 0;
        if (!cb_pop_front(&g_cb, &interval)) {
            continue;
        }
        for (int i = 0; i < 6 && !ok; i++) {
            ok = em4x05_rx_feed(&rx[i], interval > 0xff ? 0xff : (uint8_t)interval, word, command != EM4X05_CMD_READ);
        }
    }
    bsp_return_timer(p_at);
    m_em4x05_capturing = false;
    unregister_rio_callback();
    lf_125khz_radio_gpiote_disable();
    cb_free(&g_cb);
    return ok;
}

bool em4x05_read_word(uint8_t addr, uint32_t *word, uint32_t timeout_ms) {
    for (int i = 0; i < EM4X05_READ_ATTEMPTS; i++) {
        if (em4x05_exchange(EM4X05_CMD_READ, addr, 0, word, timeout_ms)) {
            return true;
        }
    }
    return false;
}

bool em4x05_login(uint32_t password) {
    return em4x05_exchange(EM4X05_CMD_LOGIN, 0, password, NULL, EM4X05_READ_TIMEOUT);
}

bool em4x05_present(void) {
    uint32_t uid;
    return em4x05_read_word(EM4X05_BLOCK_UID, &uid, EM4X05_READ_TIMEOUT);
}

uint8_t em4x05_read_block(uint8_t addr, uint32_t *word, uint32_t password, bool use_password) {
    if (addr >= EM4X05_BLOCK_COUNT) return STATUS_PAR_ERR;
    start_lf_125khz_radio();
    bsp_delay_ms(10);
    uint8_t status = STATUS_LF_TAG_OK;
    if ((use_password && !em4x05_login(password)) || !em4x05_read_word(addr, word, EM4X05_READ_TIMEOUT)) {
        // The tag answers word 1 without LOGIN, so a silent word means read protection
        // (or word 2, which never answers).
        status = em4x05_present() ? STATUS_LF_TAG_LOGIN_REQUIRED : STATUS_LF_TAG_NO_FOUND;
    }
    stop_lf_125khz_radio();
    return status;
}

bool em4x05_write_checked(uint8_t addr, uint32_t word) {
    return em4x05_exchange(EM4X05_CMD_WRITE, addr, word, NULL, EM4X05_READ_TIMEOUT);
}

bool em4x05_read(em4x05_data_t *out, uint32_t timeout_ms) {
    uint32_t password = out->password;
    memset(out, 0, sizeof(*out));
    out->password = password;

    // The serial number (word 1) is readable even with read protection on.
    if (!em4x05_read_word(EM4X05_BLOCK_UID, &out->uid, timeout_ms)) {
        NRF_LOG_DEBUG("em4x05: UID read failed");
        return false;
    }
    out->uid_block = EM4X05_BLOCK_UID;
    // A silent configuration word means read protection: LOGIN, then retry.
    if (!em4x05_read_word(EM4X05_BLOCK_CONFIG, &out->config, timeout_ms) &&
            !(em4x05_login(password) && em4x05_read_word(EM4X05_BLOCK_CONFIG, &out->config, timeout_ms))) {
        out->login_required = true;
        return false;
    }
    // The chip type is optional information: a failed read does not fail the scan.
    uint32_t info;
    if (em4x05_read_word(EM4X05_BLOCK_INFO, &info, timeout_ms)) {
        uint8_t chip = EM4X05_INFO_CHIP_TYPE(info);
        out->is_em4x69 = chip == EM4X05_CHIP_EM4469 || chip == EM4X05_CHIP_EM4369;
    }
    return true;
}

uint8_t scan_em4x05(em4x05_data_t *out) {
    start_lf_125khz_radio();
    bsp_delay_ms(10);

    bool found = em4x05_read(out, EM4X05_READ_TIMEOUT);

    stop_lf_125khz_radio();

    if (!found && out->login_required) {
        return STATUS_LF_TAG_LOGIN_REQUIRED;
    }
    return found ? STATUS_LF_TAG_OK : STATUS_LF_TAG_NO_FOUND;
}
