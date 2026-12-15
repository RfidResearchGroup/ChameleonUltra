#!/usr/bin/env python3
"""Compile and exercise the EM4205/EM4305 firmware writer and reader against a tag model."""

import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import main


# Host replacements for the Nordic and radio headers the LF reader sources include.
HOST_HEADERS = {
    "nordic_common.h": (
        "#pragma once\n#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))\n#define IS_SET(x, b) (((x) >> (b)) & 1)\n"
    ),
    "nrf_log.h": (
        "#pragma once\n#define NRF_LOG_MODULE_REGISTER()\n"
        "#define NRF_LOG_INFO(...) ((void)0)\n#define NRF_LOG_DEBUG(...) ((void)0)\n"
    ),
    "nrf_log_ctrl.h": "#pragma once\n",
    "nrf_log_default_backends.h": "#pragma once\n",
    "nrf_pwm.h": (
        "#pragma once\n#include <stdint.h>\n"
        "typedef struct { uint16_t channel_0, channel_1, channel_2, counter_top; } nrf_pwm_values_wave_form_t;\n"
        "typedef struct { union { const nrf_pwm_values_wave_form_t *p_wave_form; } values;"
        " uint16_t length; uint32_t repeats, end_delay; } nrf_pwm_sequence_t;\n"
        "#define NRF_PWM_VALUES_LENGTH(a) (sizeof(a) / (sizeof(uint16_t)))\n"
    ),
    "nrfx_saadc.h": "#pragma once\n#include <stdint.h>\ntypedef int16_t nrf_saadc_value_t;\n",
    "timeslot.h": (
        "#pragma once\n#include <stdint.h>\ntypedef void (*timeslot_callback_t)();\n"
        "void request_timeslot(uint32_t time_us, timeslot_callback_t callback);\n"
    ),
    "bsp_delay.h": "#pragma once\n#include <stdint.h>\nvoid bsp_delay_ms(uint16_t);\nvoid bsp_delay_us(uint32_t);\n",
    "lf_125khz_radio.h": (
        "#pragma once\n#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n"
        "void start_lf_125khz_radio(void);\nvoid stop_lf_125khz_radio(void);\n"
        "void lf_125khz_radio_gpiote_enable(void);\nvoid lf_125khz_radio_gpiote_disable(void);\n"
        "void lf_125khz_radio_gpiote_capture_enable(void);\nuint32_t lf_125khz_radio_edge_interval(void);\n"
    ),
}

HOST_TEST = r"""
// Host regression test for EM4205/EM4305 support. The real downlink encoder,
// EM4x05 reader and EM410x reader run against a strict tag model: every field
// gap the firmware produces is decoded back into datasheet bits, and the model
// answers with a Manchester signal fed through the real decoders.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_status.h"
#include "bsp_time.h"
#include "circular_buffer.h"
#include "lf_em4x05_data.h"
#include "lf_reader_data.h"
#include "protocols/em410x.h"
#include "timeslot.h"

/* ---------------------------------------------------------------- model */

static struct {
    uint32_t mem[16];
    bool logged_in;
    bool inverted;
    bool corrupt;        // flip one data bit of every READ answer
    bool absent;         // no tag in the field
    bool foreign;        // a non-EM4x05 tag: ACK-like pattern after any command, no READ answer
    unsigned writes, logins, reads;
} tag;

static bool field_on, in_slot;
static struct { bool on; uint32_t us; } events[512];
static unsigned event_count;

static uint16_t intervals[8192];
static size_t interval_count, interval_index;
static uint32_t elapsed_cycles;
static autotimer timer;

static unsigned rf_of(uint32_t cfg) { return ((cfg & 0x3F) + 1) * 2; }
static bool manchester_of(uint32_t cfg) { return ((cfg >> 6) & 0xF) == 1; }

// Manchester signal, as the reader sees the tag's load modulation.
static void signal_from_bits(const uint8_t *bits, unsigned count, unsigned repeat, unsigned clock) {
    interval_count = interval_index = elapsed_cycles = 0;
    unsigned last_fall = 0;
    bool have_fall = false;
    int previous = -1;
    int biphase_level = tag.inverted ? 1 : 0;
    for (unsigned half = 0; half < count * 2 * repeat; half++) {
        unsigned position = half % (count * 2);
        int level;
        if (manchester_of(tag.mem[EM4X05_BLOCK_CONFIG])) {
            level = 1 ^ bits[position / 2] ^ (position & 1);
        } else {
            // Bi-phase: transition at every boundary, mid-bit transition for zero.
            if ((position & 1) == 0 || bits[position / 2] == 0) biphase_level ^= 1;
            level = biphase_level;
        }
        if (previous == 1 && level == 0) {
            unsigned now = half * clock / 2;
            if (have_fall) {
                assert(interval_count < sizeof(intervals) / sizeof(intervals[0]));
                intervals[interval_count++] = now - last_fall;
            }
            last_fall = now;
            have_fall = true;
        }
        previous = level;
    }
}

static unsigned word_bits(uint32_t word, uint8_t *bits) {
    unsigned n = 0;
    uint8_t col = 0;
    for (unsigned byte = 0; byte < 4; byte++) {
        uint8_t row = 0;
        for (unsigned i = 0; i < 8; i++) {
            uint8_t b = (word >> (byte * 8 + i)) & 1;
            bits[n++] = b;
            row ^= b;
            col ^= b << i;
        }
        bits[n++] = row;
    }
    for (unsigned i = 0; i < 8; i++) bits[n++] = (col >> i) & 1;
    bits[n++] = 0;
    return n;
}

static void answer_read(uint32_t word) {
    uint32_t cfg = tag.mem[EM4X05_BLOCK_CONFIG];
    // The tag is silent between the command and its answer.
    uint8_t bits[8 + 45 + 8] = {0};
    unsigned n = 0;
    const uint8_t preamble[8] = {0, 0, 0, 0, 1, 0, 1, 0};
    memcpy(bits + n, preamble, 8);
    n += 8;
    n += word_bits(word, bits + n);
    if (tag.corrupt) bits[8 + 3] ^= 1;
    signal_from_bits(bits, n + 8, 1, rf_of(cfg));
}

static void answer_ack(bool ok) {
    uint8_t bits[16] = {0, 0, 0, 0, 1, 0, 1, 0};
    if (!ok) { memset(bits, 0, sizeof(bits)); bits[7] = 1; }
    if (tag.corrupt) bits[4] ^= 1;
    signal_from_bits(bits, 16, 1, rf_of(tag.mem[EM4X05_BLOCK_CONFIG]));
}

// Default read: blocks 5..LWR, each LSB first, repeated.
static void default_read(void) {
    uint32_t cfg = tag.mem[EM4X05_BLOCK_CONFIG];
    unsigned lwr = EM4X05_CFG_GET_LWR(cfg);
    if (!manchester_of(cfg) || lwr < 5) { interval_count = interval_index = 0; return; }
    uint8_t bits[32 * 11];
    unsigned n = 0;
    for (unsigned b = 5; b <= lwr; b++)
        for (unsigned i = 0; i < 32; i++) bits[n++] = (tag.mem[b] >> i) & 1;
    signal_from_bits(bits, n, 4, rf_of(cfg));
}

static unsigned take(const uint8_t *bits, unsigned *pos, unsigned count) {
    unsigned v = 0;
    for (unsigned i = 0; i < count; i++) v |= (unsigned)bits[(*pos)++] << i;
    return v;
}

static bool parse_word(const uint8_t *bits, unsigned *pos, uint32_t *word) {
    uint32_t w = 0;
    uint8_t col = 0;
    for (unsigned byte = 0; byte < 4; byte++) {
        unsigned v = take(bits, pos, 8);
        uint8_t row = __builtin_popcount(v) & 1;
        if (bits[(*pos)++] != row) return false;
        w |= (uint32_t)v << (byte * 8);
        col ^= v;
    }
    if (take(bits, pos, 8) != col) return false;
    if (bits[(*pos)++] != 0) return false;
    *word = w;
    return true;
}

static void tag_receive(const uint8_t *bits, unsigned n) {
    unsigned pos = 0;
    assert(n >= 6 && bits[0] == 0 && bits[1] == 0);
    pos = 2;
    unsigned cmd = take(bits, &pos, 4);
    assert(((cmd ^ (cmd >> 1) ^ (cmd >> 2) ^ (cmd >> 3)) & 1) == 0);  // even parity
    if (tag.absent || (tag.foreign && cmd == EM4X05_CMD_READ)) {
        interval_count = interval_index = 0;
        return;
    }
    if (tag.foreign) {
        answer_ack(true);
        return;
    }
    uint32_t word = 0;
    if (cmd == EM4X05_CMD_LOGIN) {
        assert(n == 6 + 45 && parse_word(bits, &pos, &word));
        tag.logins++;
        tag.logged_in = word == tag.mem[EM4X05_BLOCK_PASSWD];
        answer_ack(tag.logged_in);
        return;
    }
    assert(cmd == EM4X05_CMD_READ || cmd == EM4X05_CMD_WRITE);
    unsigned addr = take(bits, &pos, 6);
    assert(addr < 16);
    assert(bits[pos++] == (__builtin_popcount(addr) & 1));
    bool read_locked = (tag.mem[EM4X05_BLOCK_CONFIG] & EM4X05_CFG_READ_LOGIN) && !tag.logged_in;
    if (cmd == EM4X05_CMD_READ) {
        assert(n == 13);
        tag.reads++;
        if (addr == EM4X05_BLOCK_PASSWD || (read_locked && addr != EM4X05_BLOCK_UID)) {
            interval_count = interval_index = 0;
        } else {
            answer_read(tag.mem[addr]);
        }
        return;
    }
    assert(n == 13 + 45 && parse_word(bits, &pos, &word));
    if ((((tag.mem[EM4X05_BLOCK_CONFIG] & EM4X05_CFG_WRITE_LOGIN) || addr == EM4X05_BLOCK_PASSWD) && !tag.logged_in) ||
        addr == EM4X05_BLOCK_UID || addr == EM4X05_BLOCK_INFO) { answer_ack(false); return; }
    tag.mem[addr] = word;
    tag.writes++;
    answer_ack(true);
}

/* ---------------------------------------------------------------- stubs */

void request_timeslot(uint32_t duration, timeslot_callback_t callback) {
    assert(field_on);
    event_count = 0;
    in_slot = true;
    callback();
    in_slot = false;
    assert(field_on);
    // Decode: start gap (first '0'), then '1' = 32 Tc on, '0' = 23 Tc off + 18 Tc on.
    uint8_t bits[EM4X05_FRAME_MAX_BITS];
    unsigned n = 0, i = 0;
    uint32_t total = 0;
    for (unsigned k = 0; k < event_count; k++) total += events[k].us;
    assert(total <= duration);
    assert(event_count >= 2 && !events[0].on && events[0].us == EM4X05_START_GAP_US);
    assert(events[1].on && events[1].us == EM4X05_GAP_ON_US);
    bits[n++] = 0;
    for (i = 2; i < event_count;) {
        if (events[i].on) {
            assert(events[i].us == EM4X05_BIT_ONE_US);
            bits[n++] = 1;
            i++;
        } else {
            assert(events[i].us == EM4X05_GAP_US && i + 1 < event_count);
            assert(events[i + 1].on && events[i + 1].us == EM4X05_GAP_ON_US);
            bits[n++] = 0;
            i += 2;
        }
        assert(n <= sizeof(bits));
    }
    tag_receive(bits, n);
}

void bsp_delay_us(uint32_t us) {
    if (!in_slot) return;
    assert(event_count < sizeof(events) / sizeof(events[0]));
    events[event_count].on = field_on;
    events[event_count].us = us;
    event_count++;
}
void bsp_delay_ms(uint16_t ms) { (void)ms; }

void start_lf_125khz_radio(void) {
    if (!in_slot && !field_on) {  // power-on reset
        tag.logged_in = false;
        default_read();
    }
    field_on = true;
}
void stop_lf_125khz_radio(void) {
    field_on = false;
    if (!in_slot) tag.logged_in = false;
}

bool cb_init(circular_buffer *cb, size_t capacity, size_t size) { (void)cb; (void)capacity; (void)size; return true; }
void cb_free(circular_buffer *cb) { (void)cb; }
bool cb_push_back(circular_buffer *cb, const void *item) { (void)cb; (void)item; return true; }
bool cb_pop_front(circular_buffer *cb, void *item) {
    (void)cb;
    if (interval_index == interval_count) { timer.time++; return false; }
    uint16_t value = intervals[interval_index++];
    elapsed_cycles += value;
    timer.time = elapsed_cycles / 125;
    *(uint16_t *)item = value;
    return true;
}
autotimer *bsp_obtain_timer(uint32_t initial) { timer.time = initial; elapsed_cycles = 0; return &timer; }
void bsp_return_timer(autotimer *value) { (void)value; }
void register_rio_callback(RIO_CALLBACK_S callback) { (void)callback; }
void unregister_rio_callback(void) {}
uint32_t get_lf_counter_value(void) { return 0; }
void clear_lf_counter_value(void) {}
void lf_125khz_radio_gpiote_enable(void) {}
void lf_125khz_radio_gpiote_capture_enable(void) {}
uint32_t lf_125khz_radio_edge_interval(void) { return 0; }
void lf_125khz_radio_gpiote_disable(void) {}

/* ---------------------------------------------------------------- tests */

#define BLANK_CONFIG 0x0002008Fu  // factory EM4305: bi-phase, RF/32, LWR 8

static void blank_tag(uint32_t config, uint32_t password) {
    memset(&tag, 0, sizeof(tag));
    tag.mem[EM4X05_BLOCK_UID] = 0xA1B2C3D4;
    tag.mem[EM4X05_BLOCK_PASSWD] = password;
    tag.mem[EM4X05_BLOCK_CONFIG] = config;
    field_on = false;
}

static void expect_em410x_clone(const uint8_t *id) {
    assert(EM4X05_EM410X_CONFIG == 0x0001805F);  // same word Proxmark3 writes for EM410x on EM4305
    assert((tag.mem[4] & ~(EM4X05_CFG_READ_LOGIN | EM4X05_CFG_WRITE_LOGIN)) == EM4X05_EM410X_CONFIG);
    // Default read output must be exactly the EM410x frame, header first.
    uint32_t blks[3];
    em410x_t55xx_writer((uint8_t *)id, blks);
    uint64_t raw = ((uint64_t)blks[1] << 32) | blks[2], on_air = 0;
    for (unsigned b = 5; b <= 6; b++)
        for (unsigned i = 0; i < 32; i++) on_air = (on_air << 1) | ((tag.mem[b] >> i) & 1);
    assert(on_air == raw);
}

int main(void) {
    const uint8_t id[5] = {0x12, 0x34, 0x56, 0x78, 0x9A};

    // Frame layout matches the datasheet / Proxmark3 bit for bit.
    uint8_t bits[EM4X05_FRAME_MAX_BITS];
    assert(em4x05_build_frame(EM4X05_CMD_READ, 4, true, 0, false, bits) == 13);
    const uint8_t read4[13] = {0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 1};
    assert(memcmp(bits, read4, sizeof(read4)) == 0);
    assert(em4x05_build_frame(EM4X05_CMD_WRITE, 5, true, 0x0001805F, true, bits) == 58);
    assert(em4x05_build_frame(EM4X05_CMD_LOGIN, 0, false, 0x12345678, true, bits) == 51);

    // 1. Factory-blank EM4305 (bi-phase RF/32, unreadable by our decoder).
    blank_tag(BLANK_CONFIG, 0);
    assert(write_em410x_to_em4x05(id, 0, false) == STATUS_LF_TAG_OK);
    expect_em410x_clone(id);
    assert(tag.writes == 3 && tag.logins == 0);
    uint8_t readback[15] = {0};
    field_on = false;
    assert(em410x_read(readback, 500) && memcmp(readback + 2, id, 5) == 0);

    // 2. Re-clone over an existing EM410x clone.
    const uint8_t id2[5] = {0x01, 0x00, 0xFF, 0x80, 0x7E};
    tag.writes = 0;
    assert(write_em410x_to_em4x05(id2, 0, false) == STATUS_LF_TAG_OK);
    expect_em410x_clone(id2);

    // 3. Write-protected tag: refused without the password, works with it.
    blank_tag(BLANK_CONFIG | EM4X05_CFG_WRITE_LOGIN, 0xCAFEBABE);
    assert(write_em410x_to_em4x05(id, 0, false) == STATUS_CMD_ERR);
    assert(tag.writes == 0 && tag.mem[4] == (BLANK_CONFIG | EM4X05_CFG_WRITE_LOGIN));
    assert(write_em410x_to_em4x05(id, 0x11111111, true) == STATUS_LF_TAG_LOGIN_REQUIRED);
    assert(tag.writes == 0);
    assert(write_em410x_to_em4x05(id, 0xCAFEBABE, true) == STATUS_LF_TAG_OK);
    expect_em410x_clone(id);

    // 4. Raw word write and read, with the status for each failure.
    assert(em4x05_write_word(16, 0, 0, false) == STATUS_PAR_ERR);
    assert(em4x05_write_word(7, 0xDEADBEEF, 0x11111111, true) == STATUS_LF_TAG_LOGIN_REQUIRED);
    assert(em4x05_write_word(7, 0xDEADBEEF, 0, false) == STATUS_CMD_ERR);
    assert(tag.mem[7] == 0);
    assert(em4x05_write_word(7, 0xDEADBEEF, 0xCAFEBABE, true) == STATUS_LF_TAG_OK);
    assert(tag.mem[7] == 0xDEADBEEF);
    uint32_t value = 0;
    assert(em4x05_read_block(7, &value, 0, false) == STATUS_LF_TAG_OK && value == 0xDEADBEEF);
    assert(em4x05_read_block(16, &value, 0, false) == STATUS_PAR_ERR);
    assert(em4x05_read_block(EM4X05_BLOCK_PASSWD, &value, 0xCAFEBABE, true) == STATUS_LF_TAG_LOGIN_REQUIRED);
    tag.absent = true;
    assert(em4x05_write_word(7, 0, 0, false) == STATUS_LF_TAG_NO_FOUND);
    assert(em4x05_read_block(7, &value, 0xCAFEBABE, true) == STATUS_LF_TAG_NO_FOUND);
    assert(write_em410x_to_em4x05(id, 0, false) == STATUS_LF_TAG_NO_FOUND);
    // A non-EM4x05 tag must not turn its data stream into a write ACK.
    tag.absent = false;
    tag.foreign = true;
    tag.writes = 0;
    assert(em4x05_write_word(7, 0, 0, false) == STATUS_LF_TAG_NO_FOUND);
    assert(tag.writes == 0 && tag.mem[7] == 0xDEADBEEF);
    tag.foreign = false;

    // 5. Scan: UID + config at RF/64 and RF/32, chip type from word 0.
    const uint32_t configs[2] = {0x0001805F, EM4X05_CFG_BITRATE(32) | EM4X05_CFG_MANCHESTER | EM4X05_CFG_LWR(6)};
    for (unsigned c = 0; c < 2; c++) {
        blank_tag(configs[c], 0);
        tag.mem[EM4X05_BLOCK_INFO] = 9 << 1;  // EM4305
        em4x05_data_t out = {0};
        assert(scan_em4x05(&out) == STATUS_LF_TAG_OK);
        assert(out.uid == 0xA1B2C3D4 && out.config == configs[c] && out.uid_block == EM4X05_BLOCK_UID);
        assert(!out.is_em4x69 && out.uid_hi == 0 && tag.logins == 0);
    }
    blank_tag(0x0001805F, 0);
    tag.mem[EM4X05_BLOCK_INFO] = EM4X05_CHIP_EM4469 << 1;
    {
        em4x05_data_t out = {0};
        assert(scan_em4x05(&out) == STATUS_LF_TAG_OK && out.is_em4x69);
    }

    // 6. Corrupted answers are rejected, absent tags time out.
    blank_tag(0x0001805F, 0);
    tag.corrupt = true;
    em4x05_data_t out = {0};
    assert(scan_em4x05(&out) == STATUS_LF_TAG_NO_FOUND);
    blank_tag(BLANK_CONFIG, 0);  // factory bi-phase is now decoded too
    memset(&out, 0, sizeof(out));
    assert(scan_em4x05(&out) == STATUS_LF_TAG_OK);

    // 7. Read protection: only a silent config word triggers LOGIN, with the given password.
    blank_tag(0x0001805F | EM4X05_CFG_READ_LOGIN, 0x0BADF00D);
    memset(&out, 0, sizeof(out));
    assert(scan_em4x05(&out) == STATUS_LF_TAG_LOGIN_REQUIRED && out.uid == 0xA1B2C3D4);
    memset(&out, 0, sizeof(out));
    out.password = 0x0BADF00D;
    assert(scan_em4x05(&out) == STATUS_LF_TAG_OK && out.config == (0x0001805F | EM4X05_CFG_READ_LOGIN));
    assert(em4x05_read_block(EM4X05_BLOCK_CONFIG, &value, 0, false) == STATUS_LF_TAG_LOGIN_REQUIRED);
    assert(em4x05_read_block(EM4X05_BLOCK_CONFIG, &value, 0x12345678, true) == STATUS_LF_TAG_LOGIN_REQUIRED);
    assert(em4x05_read_block(EM4X05_BLOCK_CONFIG, &value, 0x0BADF00D, true) == STATUS_LF_TAG_OK);
    assert(value == (0x0001805F | EM4X05_CFG_READ_LOGIN));
    assert(write_em410x_to_em4x05(id, 0, false) == STATUS_LF_TAG_LOGIN_REQUIRED && tag.writes == 0);
    assert(write_em410x_to_em4x05(id, 0x0BADF00D, true) == STATUS_LF_TAG_OK);
    expect_em410x_clone(id);
    assert(tag.mem[4] & EM4X05_CFG_READ_LOGIN);

    // Explicit command acknowledgements at both supported rates and encodings.
    for (unsigned rf = 32; rf <= 64; rf += 32) {
        for (unsigned encoder = 1; encoder <= 2; encoder++) {
            for (unsigned inverted = 0; inverted <= (encoder == 2 ? 1u : 0u); inverted++) {
                blank_tag(EM4X05_CFG_BITRATE(rf) | (encoder << 6) | EM4X05_CFG_LWR(6), 0x0BADF00D);
                tag.inverted = inverted != 0;
                start_lf_125khz_radio();
                uint32_t config;
                assert(em4x05_read_word(4, &config, 80) && config == tag.mem[4]);
                assert(!em4x05_login(0));
                assert(em4x05_login(0x0BADF00D));
                stop_lf_125khz_radio();
                assert(em4x05_write_word(7, 0xF00D1234, 0x0BADF00D, true) == STATUS_LF_TAG_OK);
                tag.corrupt = true;
                start_lf_125khz_radio();
                assert(!em4x05_login(0x0BADF00D));
                stop_lf_125khz_radio();
            }
        }
    }

    // 8. Zero is a real password, and unsuccessful LOGIN never writes EEPROM.
    blank_tag(BLANK_CONFIG | EM4X05_CFG_WRITE_LOGIN, 0);
    start_lf_125khz_radio();
    assert(!em4x05_login(0x12345678));
    assert(em4x05_login(0));
    stop_lf_125khz_radio();
    assert(tag.writes == 0);
    assert(write_em410x_to_em4x05(id, 0, true) == STATUS_LF_TAG_OK);
    assert(tag.mem[4] & EM4X05_CFG_WRITE_LOGIN);

    puts("PASS: EM4x05 Manchester/Bi-phase ACKs, zero password, login protection kept, raw read/write statuses, foreign tag, scan");
    return 0;
}
"""

# Firmware sources copied next to the host headers, so their quoted includes resolve to them.
COPIED_SOURCES = ("lf_em4x05_write.c", "lf_em4x05_data.c", "lf_em410x_data.c")


class TestEm4x05Writer(unittest.TestCase):
    def test_firmware_writer(self):
        root = Path(__file__).resolve().parents[3]
        source_root = root / "firmware" / "application" / "src"
        with tempfile.TemporaryDirectory() as temp_name:
            temp = Path(temp_name)
            for name, contents in HOST_HEADERS.items():
                (temp / name).write_text(contents)
            sources = []
            for name in COPIED_SOURCES:
                copy = temp / name
                copy.write_bytes(
                    (source_root / "rfid" / "reader" / "lf" / name).read_bytes()
                )
                sources.append(str(copy))
            harness = temp / "em4x05_host_test.c"
            harness.write_text(HOST_TEST)
            binary = temp / "em4x05_host_test"
            command = [
                "gcc",
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-unused-parameter",
                "-Wno-sign-compare",
                # lf_em410x_data.c gets these through the Nordic headers on target.
                "-include",
                "stdlib.h",
                "-include",
                "string.h",
                f"-I{temp}",
                f"-I{source_root / 'bsp'}",
                f"-I{source_root / 'rfid'}",
                f"-I{source_root / 'rfid' / 'nfctag'}",
                f"-I{source_root / 'rfid' / 'nfctag' / 'lf'}",
                f"-I{source_root / 'rfid' / 'nfctag' / 'lf' / 'utils'}",
                f"-I{source_root / 'rfid' / 'reader' / 'lf'}",
                f"-I{source_root / 'utils'}",
                f"-I{source_root}",
                str(harness),
                *sources,
                str(source_root / "rfid" / "nfctag" / "lf" / "protocols" / "em410x.c"),
                str(source_root / "rfid" / "nfctag" / "lf" / "utils" / "manchester.c"),
                str(source_root / "rfid" / "nfctag" / "lf" / "utils" / "diphase.c"),
                str(source_root / "rfid" / "parity.c"),
                "-o",
                str(binary),
            ]
            subprocess.run(command, cwd=root, check=True)
            subprocess.run([str(binary)], cwd=root, check=True)


if __name__ == "__main__":
    main()
