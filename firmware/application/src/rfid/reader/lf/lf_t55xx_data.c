#include "bsp_delay.h"
#include "bsp_time.h"
#include "circular_buffer.h"
#include "hex_utils.h"
#include "lf_125khz_radio.h"
#include "lf_reader_data.h"
#include "nrf_gpio.h"
#include "protocols/t55xx.h"
#include "timeslot.h"

#include "utils/diphase.h"
#include "utils/manchester.h"

#define NRF_LOG_MODULE_NAME lf_t55xx
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

const uint32_t start_gap = 30 * 8;     // 30Tc
const uint32_t write_gap = 9 * 8;      // 9Tc
const uint32_t gap_sep_zero = 24 * 8;  // 24Tc
const uint32_t gap_sep_one = 54 * 8;   // 54Tc

static struct {
    uint8_t opcode;
    uint8_t lock_bit;
    uint32_t *data;
    uint32_t *passwd;
    uint8_t blk_addr;
} t55xx_cmd;

// Read capture anchor. A T55xx block is a repeating 32-bit stream, so where the
// capture starts decides the bit rotation. The edge capture is armed at the end
// of the downlink, inside the timeslot, so every read starts at the same point.
static bool t55xx_read_mode;            // reading: skip the EEPROM wait
static bool t55xx_anchor_en;            // arm the edge capture after the downlink
static volatile bool t55xx_g_armed;     // edge callback records intervals

// Downlink coding, same numbering as PM3: 0 fixed, 1 long leading ref, 2 leading
// zero, 3 1-of-4. Bit timings are PM3's generic table (field-on time between
// gaps, in Tc). Needed for read because many real-world T5577 clones only
// answer a non-default downlink -- the existing fixed-mode write path above
// has gotten by without this, but a blind "read" PR would silently fail on
// a large share of clone tags if it only ever spoke the fixed encoding.
#define T55XX_DL_FIXED    0
#define T55XX_DL_LLR      1
#define T55XX_DL_LZ       2
#define T55XX_DL_1OF4     3
#define T55XX_DL_MAX_BITS 80
#define T55XX_LLR_REF_TC  136  // added to the '0' time for the long leading reference

static const uint8_t dl_tc_llr[2] = {18, 50};
static const uint8_t dl_tc_lz[2] = {18, 40};
static const uint8_t dl_tc_1of4[4] = {18, 34, 50, 66};

static uint8_t t55xx_dl_mode = T55XX_DL_FIXED;
static uint8_t t55xx_dl_bits[T55XX_DL_MAX_BITS];
static uint8_t t55xx_dl_len;

void t55xx_set_downlink_mode(uint8_t mode) {
    t55xx_dl_mode = (mode <= T55XX_DL_1OF4) ? mode : T55XX_DL_FIXED;
}

void t55xx_send_gap(uint32_t nus) {
    stop_lf_125khz_radio();  // turn off 125khz field
    bsp_delay_us(nus);
    start_lf_125khz_radio();  // turn on 125khz field
}

void t55xx_tx_bit(uint8_t data) {
    if (data & 0x01) {
        bsp_delay_us(gap_sep_one);
    } else {
        bsp_delay_us(gap_sep_zero);
    }
    t55xx_send_gap(write_gap);
}

void t55xx_tx_uint32_t(uint32_t data) {
    for (uint8_t i = 0; i < 32; i++) {
        t55xx_tx_bit((data >> (31 - i)) & 1);
    }
}

static void dl_push(uint32_t v, uint8_t n) {
    for (int8_t i = n - 1; i >= 0 && t55xx_dl_len < T55XX_DL_MAX_BITS; i--) {
        t55xx_dl_bits[t55xx_dl_len++] = (v >> i) & 1;
    }
}

// Build the command bit stream for modes 1-3 (same layout as PM3 T55xx_SendCMD).
static void t55xx_dl_build(void) {
    t55xx_dl_len = 0;
    if (t55xx_dl_mode == T55XX_DL_LZ) {
        dl_push(0, 1);
    } else if (t55xx_dl_mode == T55XX_DL_1OF4) {
        dl_push(0, 2);
    }
    dl_push(t55xx_cmd.opcode, 2);
    if (t55xx_cmd.opcode == 0) {
        return;
    }
    if (t55xx_cmd.passwd != NULL) {
        if (t55xx_dl_mode == T55XX_DL_LZ || t55xx_dl_mode == T55XX_DL_1OF4) {
            dl_push(0, 2);
        }
        dl_push(*t55xx_cmd.passwd, 32);
    }
    if (t55xx_cmd.lock_bit == 0 || t55xx_cmd.lock_bit == 1) {
        dl_push(t55xx_cmd.lock_bit & 1, 1);
    }
    if (t55xx_cmd.data != NULL) {
        dl_push(*t55xx_cmd.data, 32);
    }
    if (t55xx_cmd.blk_addr != 255) {
        dl_push(t55xx_cmd.blk_addr & 7, 3);
    }
}

static void t55xx_dl_send(void) {
    if (t55xx_dl_mode == T55XX_DL_1OF4) {
        for (uint8_t i = 0; i + 1 < t55xx_dl_len; i += 2) {
            uint8_t sym = (t55xx_dl_bits[i] << 1) | t55xx_dl_bits[i + 1];
            bsp_delay_us(dl_tc_1of4[sym] * 8);
            t55xx_send_gap(write_gap);
        }
        return;
    }
    const uint8_t *tc = (t55xx_dl_mode == T55XX_DL_LLR) ? dl_tc_llr : dl_tc_lz;
    if (t55xx_dl_mode == T55XX_DL_LLR) {
        bsp_delay_us((tc[0] + T55XX_LLR_REF_TC) * 8);
        t55xx_send_gap(write_gap);
    }
    for (uint8_t i = 0; i < t55xx_dl_len; i++) {
        bsp_delay_us(tc[t55xx_dl_bits[i]] * 8);
        t55xx_send_gap(write_gap);
    }
}

// t55xx high-precision timing control function
void t55xx_timeslot_callback() {
    t55xx_send_gap(start_gap);

    if (t55xx_dl_mode != T55XX_DL_FIXED) {
        t55xx_dl_send();
    } else {
        // send instructions first
        t55xx_tx_bit(t55xx_cmd.opcode >> 1);
        t55xx_tx_bit(t55xx_cmd.opcode & 1);

        // the instruction does not need to be sent when it is 00
        if (t55xx_cmd.opcode == 0) {
            return;
        }

        // if you need it after the instruction, you can send the password
        if (t55xx_cmd.passwd != NULL) {
            t55xx_tx_uint32_t(*t55xx_cmd.passwd);
        }

        // process lock position
        if (t55xx_cmd.lock_bit == 0 || t55xx_cmd.lock_bit == 1) {
            t55xx_tx_bit(t55xx_cmd.lock_bit & 1);
        }

        if (t55xx_cmd.data != NULL) {
            t55xx_tx_uint32_t(*t55xx_cmd.data);
        }

        // processing address
        if (t55xx_cmd.blk_addr != 255) {
            t55xx_tx_bit(t55xx_cmd.blk_addr >> 2);
            t55xx_tx_bit(t55xx_cmd.blk_addr >> 1);
            t55xx_tx_bit(t55xx_cmd.blk_addr & 1);
        }
    }

    // Arm the read-capture anchor right after the last gap of a real (non-
    // reset, opcode != 0) downlink -- whichever encoding sent it. Fixed mode
    // already returns early above for opcode 0 (reset) and never reaches
    // this point; the explicit opcode check here is a second, cheap guard so
    // an alt-downlink-mode reset (which t55xx_dl_build() happily encodes,
    // unlike the fixed-mode path) can never leave the anchor armed either --
    // nothing currently calls reset with t55xx_anchor_en set, but this keeps
    // it safe if that ever changes.
    if (t55xx_anchor_en && t55xx_cmd.opcode != 0) {
        clear_lf_counter_value();
        t55xx_g_armed = true;
    }
}

/**
 * @brief Write to 5577 instructions, this instruction can be read and write
 *
 * @param opcode Operating code, should be 1* for normal operations, only the reset is 00.
 * @param passwd Password, send when not NULL, 32bit, start transmission from the bidding 0.
 * @param lock_bit Locking position may only be 1 or 0. Passing other values means not using LOCK bit (for password awakening mode)
 * @param data Data, 32 bits, transmitted from the lower bit 0
 * @param blk_addr Block number, 3 bit 0-7 yuan, input 255 means not using this bit (for password wake-up mode)
 */
void t55xx_send_cmd(uint8_t opcode, uint32_t *passwd, uint8_t lock_bit, uint32_t *data, uint8_t blk_addr) {
    // Password reading mode,        2op(1+bck)  32pw    1(0)            3addr
    // Password writing mode,        2op(1+bck)  32pw    1l      32data  3addr
    // Password wake-up mode,        2op(1+0)    32pw

    // Read the mode directly,       2op(1+bck)          1(0)            3addr
    // Standard writing mode,        2op(1+bck)          1l      32data  3addr

    // This will not be implemented
    // Standard read page mode,      2op(1+bck)
    // Reset mode,                   2op(0+0)

    t55xx_cmd.opcode = opcode;
    t55xx_cmd.passwd = passwd;
    t55xx_cmd.lock_bit = lock_bit;
    t55xx_cmd.data = data;
    t55xx_cmd.blk_addr = blk_addr;

    if (t55xx_dl_mode != T55XX_DL_FIXED) {
        t55xx_dl_build();
    }

    // request timing, and wait for the order operation to complete
    request_timeslot(37 * 1000, t55xx_timeslot_callback);

    if (t55xx_read_mode) {
        // A read downlink isn't followed by an EEPROM program cycle -- the
        // tag is already answering by the time t55xx_timeslot_callback()
        // returns, so there's nothing here to wait out.
    } else if (opcode != 0) {
        bsp_delay_ms(6);  // Maybe continue to write a card next time, you need to wait more for a while
    } else {
        bsp_delay_ms(1);
    }
}

/**
 * @brief generic t55xx write data
 *
 * @param passwd the password for the final encryption (also the current password of the card)
 * @param blks the blocks data to write
 * @param blk_count the number of blocks to write
 */
void t55xx_write_data(uint32_t passwd, uint32_t *blks, uint8_t blk_count) {
    // write control bits (blk0) & data (w/wo passwd)
    for (uint8_t i = 0; i < blk_count; i++) {
        t55xx_send_cmd(T5577_OPCODE_PAGE0, &passwd, 0, &blks[i], i);
        t55xx_send_cmd(T5577_OPCODE_PAGE0, NULL, 0, &blks[i], i);
    }
    t55xx_send_cmd(T5577_OPCODE_RESET, NULL, 0, NULL, 0);
}

/**
 * @brief Reset the password function to set the card that is used to set the existing known password into a target password
 *
 * @param old_passwd current card password (32bits)
 * @param new_passwd target card password (32bits)
 */
void t55xx_reset_passwd(uint32_t old_passwd, uint32_t new_passwd) {
    t55xx_send_cmd(T5577_OPCODE_PAGE0, &old_passwd, 0, &new_passwd, 7);  // 0 area 7 blocks to write new passwords (passwords)
    t55xx_send_cmd(T5577_OPCODE_PAGE0, &old_passwd, 0, &new_passwd, 7);  // 0 area 7 blocks to write new passwords (passwords)
    t55xx_send_cmd(T5577_OPCODE_RESET, NULL, 0, NULL, 0);
}

// ---------------------------------------------------------------------------
// T55xx block read -- reuses the same edge-capture front-end em410x_read()
// (lf_em410x_data.c) already established: register_rio_callback + gpiote +
// LF counter, fed through a circular buffer and a Manchester/biphase modem.
//
// mode 1 returns the raw edge intervals (carrier cycles between falling
// edges) verbatim, for inspecting a signal directly; mode 0 feeds the
// Manchester or biphase/diphase modem and returns demodulated bits.
//
// mode 2 (raw SAADC envelope amplitude -- the more robust path for dense
// data, immune to the comparator missing weak transitions) is declared in
// the header for wire-format stability but not implemented here yet: it
// needs a field-already-on variant of raw_read_to_buffer() that doesn't
// exist upstream, which is a separate, larger change to lf_reader_data.c
// I'm deliberately leaving out of this first pass.
//
// downlink=1 sends the addressed read command first (the common case);
// downlink=0 captures the free-running regular-read stream with no
// downlink sent at all, for a tag already in a readable state.
// ---------------------------------------------------------------------------

#define T55XX_CB_SIZE 256

static circular_buffer t55xx_g_cb;
static uint8_t t55xx_g_rf_n = 32;

static void t55xx_edge_cb(void) {
    uint32_t cnt = get_lf_counter_value();
    clear_lf_counter_value();
    if (!t55xx_g_armed) {
        return;  // downlink edges, before the capture anchor
    }
    uint16_t val = (cnt > 0xff) ? 0xff : (uint16_t)(cnt & 0xff);
    cb_push_back(&t55xx_g_cb, &val);
}

/*
 * Bitrate-scaled Manchester cell classifier. Derived from em4x05's RF/64
 * table (T1=0x40, T15=0x60, T2=0x80, JIT=0x10) by the ratio rf_n/64.
 */
static uint8_t t55xx_manch_period(uint8_t iv) {
    uint16_t t1  = t55xx_g_rf_n;
    uint16_t t15 = (uint16_t)t55xx_g_rf_n * 3 / 2;
    uint16_t t2  = (uint16_t)t55xx_g_rf_n * 2;
    uint16_t jit = t55xx_g_rf_n / 4;
    if (iv >= t1  - jit && iv <= t1  + jit) return 0;
    if (iv >= t15 - jit && iv <= t15 + jit) return 1;
    if (iv >= t2  - jit && iv <= t2  + jit) return 2;
    return 3;
}

uint16_t t55xx_read(uint8_t rf_n, uint8_t mode, uint8_t modulation, uint8_t downlink,
                    uint8_t use_passwd, uint32_t passwd,
                    uint8_t block, uint8_t page1,
                    uint8_t *out, uint16_t max_out, uint32_t timeout_ms) {
    if (mode == 2) {
        NRF_LOG_WARNING("t55: read mode 2 (SAADC) not implemented yet");
        return 0;
    }

    t55xx_g_rf_n = rf_n ? rf_n : 32;

    uint8_t   opcode  = page1 ? T5577_OPCODE_PAGE1 : T5577_OPCODE_PAGE0;
    uint32_t *pwd_ptr = use_passwd ? &passwd : NULL;

    // Match em410x_read ordering -- hook the edge front-end BEFORE the field.
    if (!cb_init(&t55xx_g_cb, T55XX_CB_SIZE, sizeof(uint16_t))) {
        NRF_LOG_ERROR("t55: cb_init failed (heap exhaustion)");
        return 0;
    }
    register_rio_callback(t55xx_edge_cb);
    lf_125khz_radio_gpiote_enable();
    start_lf_125khz_radio();
    bsp_delay_ms(10);  // T5577 power-on delay before the downlink

    t55xx_g_armed = false;
    if (downlink) {
        // data=NULL, lock_bit=0 => READ downlink; field left on, no RESET.
        // The timeslot callback arms the capture right after the last gap.
        t55xx_read_mode = true;
        t55xx_anchor_en = true;
        t55xx_send_cmd(opcode, pwd_ptr, 0, NULL, block);
        t55xx_anchor_en = false;
        t55xx_read_mode = false;
    } else {
        clear_lf_counter_value();
        t55xx_g_armed = true;
    }

    uint16_t n = 0;
    autotimer *p_at = bsp_obtain_timer(0);

    if (mode == 1) {
        while (n < max_out && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
            uint16_t iv = 0;
            if (!cb_pop_front(&t55xx_g_cb, &iv)) {
                continue;
            }
            out[n++] = (uint8_t)(iv & 0xff);
        }
    } else if (modulation == 1) {
        // Biphase / diphase (jablotron, FDX-B, ...). Same edge-interval
        // input and classifier as Manchester; only the decode rule differs.
        diphase modem = {
            .boundary = true,
            .rp       = t55xx_manch_period,
        };
        while (n < max_out && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
            uint16_t iv = 0;
            if (!cb_pop_front(&t55xx_g_cb, &iv)) {
                continue;
            }
            bool dbits[2] = {false, false};
            int8_t dlen = 0;
            diphase_feed(&modem, (uint8_t)iv, dbits, &dlen);
            if (dlen == -1) {
                diphase_reset(&modem);  // resync only
                continue;
            }
            for (int8_t i = 0; i < dlen && n < max_out; i++) {
                out[n++] = dbits[i] ? 1 : 0;
            }
        }
    } else {
        manchester modem = {
            .sync = true,
            .rp   = t55xx_manch_period,
        };
        while (n < max_out && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
            uint16_t iv = 0;
            if (!cb_pop_front(&t55xx_g_cb, &iv)) {
                continue;
            }
            bool mbits[2] = {false, false};
            int8_t mlen = 0;
            manchester_feed(&modem, (uint8_t)iv, mbits, &mlen);
            if (mlen == -1) {
                manchester_reset(&modem);  // resync only; keep the run intact
                continue;
            }
            for (int8_t i = 0; i < mlen && n < max_out; i++) {
                out[n++] = mbits[i] ? 1 : 0;
            }
        }
    }

    t55xx_g_armed = false;
    NRF_LOG_INFO("t55: dl=%u mode=%u rf=%u items=%u", downlink, mode, t55xx_g_rf_n, n);
    bsp_return_timer(p_at);
    lf_125khz_radio_gpiote_disable();
    unregister_rio_callback();
    cb_free(&t55xx_g_cb);
    stop_lf_125khz_radio();
    return n;
}
