#include "bsp_delay.h"
#include "hex_utils.h"
#include "lf_125khz_radio.h"
#include "nrf_gpio.h"
#include "protocols/t55xx.h"
#include "timeslot.h"

#define NRF_LOG_MODULE_NAME lf_t55xx
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

const uint32_t start_gap = 30 * 8;     // 30Tc
const uint32_t write_gap = 9 * 8;      // 9Tc
const uint32_t gap_sep_zero = 24 * 8;  // 24Tc
const uint32_t gap_sep_one = 54 * 8;   // 54Tc

// Field-on time after every command. It is spent inside the timeslot, so BLE activity can't disturb the field while
// the tag programs a block (up to 6 ms) or restarts after a reset (~3 ms, and a gap would start it over).
#define T55XX_SETTLE_MS 6
// Covers what t55xx_cmd_duration_us() leaves out: PWM stop/start (about 12 us at most for each of up to 71 gaps),
// callback entry and clock tolerance.
#define T55XX_SLOT_MARGIN_US 2000

// The command to send, one bit per entry. The longest is a password write: 2 opcode, 32 password, 1 lock, 32 data, 3 address
static uint8_t m_cmd_bits[70];
static uint8_t m_cmd_bit_count;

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

// Append the low `count` bits of `value` to the command, most significant first
static void t55xx_add_bits(uint32_t value, uint8_t count) {
    while (count-- > 0) {
        m_cmd_bits[m_cmd_bit_count++] = (value >> count) & 1;
    }
}

// Nominal time to send the command and let the tag settle
static uint32_t t55xx_cmd_duration_us(void) {
    uint32_t us = start_gap + T55XX_SETTLE_MS * 1000;
    for (uint8_t i = 0; i < m_cmd_bit_count; i++) {
        us += (m_cmd_bits[i] ? gap_sep_one : gap_sep_zero) + write_gap;
    }
    return us;
}

// t55xx high-precision timing control function
void t55xx_timeslot_callback() {
    t55xx_send_gap(start_gap);
    for (uint8_t i = 0; i < m_cmd_bit_count; i++) {
        t55xx_tx_bit(m_cmd_bits[i]);
    }
    bsp_delay_ms(T55XX_SETTLE_MS);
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

    m_cmd_bit_count = 0;
    t55xx_add_bits(opcode, 2);
    // A reset is only the opcode
    if (opcode != T5577_OPCODE_RESET) {
        if (passwd != NULL) {
            t55xx_add_bits(*passwd, 32);
        }
        if (lock_bit == 0 || lock_bit == 1) {
            t55xx_add_bits(lock_bit, 1);
        }
        if (data != NULL) {
            t55xx_add_bits(*data, 32);
        }
        if (blk_addr != 255) {
            t55xx_add_bits(blk_addr, 3);
        }
    }

    // Returns when the timeslot ends, so reserve only the time this command needs
    request_timeslot(t55xx_cmd_duration_us() + T55XX_SLOT_MARGIN_US, t55xx_timeslot_callback);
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
