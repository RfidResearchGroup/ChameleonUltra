#include "ioprox.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "fskdemod.h"
#include "t55xx.h"
#include "tag_base_type.h"

#define IOPROX_SOF (0x1d)
#define IOPROX_T55XX_BLOCK_COUNT (3)
#define DEMOD_BUFFER_SIZE (32)
#define IOPROX_RAW_SIZE (96)

// NOTE: These LF_FSK2a_* defines are intentionally local to this .c file
// to allow per-protocol timing tuning (do not move to a shared header).
#define LF_FSK2a_PWM_LO_FREQ_LOOP (6)
#define LF_FSK2a_PWM_LO_FREQ_TOP_VALUE (11)
#define LF_FSK2a_PWM_HI_FREQ_LOOP (8)
#define LF_FSK2a_PWM_HI_FREQ_TOP_VALUE (8)

static nrf_pwm_values_wave_form_t m_ioprox_pwm_seq_vals[IOPROX_RAW_SIZE * 6] = {};

nrf_pwm_sequence_t m_ioprox_pwm_seq = {
    .values.p_wave_form = m_ioprox_pwm_seq_vals,
    .length = NRF_PWM_VALUES_LENGTH(m_ioprox_pwm_seq_vals),
    .repeats = 0,
    .end_delay = 0,
};

void ioprox_reset_bits(ioprox_codec_t *d) {
    d->bit_len = 0;
}

static inline void push_bit(ioprox_codec_t *d, uint8_t bit) {
    if (d->bit_len < IOPROX_MAX_BITS) {
        d->bits[d->bit_len++] = bit;
        return;
    }
    // Buffer full: drop the oldest bit and append the new one
    memmove(d->bits, d->bits + 1, IOPROX_MAX_BITS - 1);
    d->bits[IOPROX_MAX_BITS - 1] = bit;
}

static inline uint8_t get_bit_inv(const uint8_t *bits, uint16_t pos, bool inv) {
    uint8_t b = bits[pos] & 1u;
    return inv ? (uint8_t)(b ^ 1u) : b;
}

// Converts a bit array to a 32-bit big-endian integer.
static inline uint32_t bytebits_to_byte(const uint8_t *bits, uint16_t len) {
    uint32_t val = 0;
    for (uint16_t i = 0; i < len; i++) {
        val = (val << 1) | (bits[i] & 1u);
    }
    return val;
}

// Reads 8 bits MSB-first from bits[start_pos], optionally inverting each bit.
static inline uint8_t bytebits_to_u8_msb_inv(const uint8_t *bits, uint16_t start_pos, bool inv) {
    uint8_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (uint8_t)((v << 1) | get_bit_inv(bits, (uint16_t)(start_pos + i), inv));
    }
    return v;
}

// Unpacks a raw 8-byte card frame into the codec bit buffer (MSB-first).
bool ioprox_raw8_to_bits(const uint8_t *raw8, ioprox_codec_t *d) {
    d->bit_len = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t byte = raw8[i];
        for (int j = 0; j < 8; j++) {
            d->bits[d->bit_len++] = (byte >> (7 - j)) & 0x01;
        }
    }
    return true;
}

// ioProx checksum: 0xFF - (sum(b1..b5) & 0xFF)
static inline uint8_t ioprox_checksum5(uint8_t b1, uint8_t b2, uint8_t b3, uint8_t b4, uint8_t b5) {
    uint16_t sum = (uint16_t)b1 + b2 + b3 + b4 + b5;
    return (uint8_t)(0xFFu - (uint8_t)(sum & 0xFFu));
}

// Returns true if 10 starting bits form a valid ioProx preamble.
// Preamble is 9 zeros followed by 1 one (inverted when inv=true).
static bool preamble_match(const uint8_t *d, uint16_t off, bool inv) {
    for (int k = 0; k < 9; k++) {
        if ((d[off + k] & 1u) != (inv ? 1u : 0u)) return false;
    }
    return ((d[off + 9] & 1u) == (inv ? 0u : 1u));
}

// Decodes a 64-bit ioProx frame starting at bit index idx into d->data.
// Returns true only if the checksum passes.
//
// Frame layout (8+1 bit-framing, 7 groups):
//   b0: SOF byte (0x00)
//   b1: 0xF0 (fixed header)
//   b2: facility code
//   b3: version
//   b4: card number high byte
//   b5: card number low byte
//   b6: checksum (0xFF - sum(b1..b5))
//
// Output d->data layout (16 bytes):
//   [0]     version
//   [1]     facility code
//   [2-3]   card number (big-endian)
//   [4-11]  raw8 frame bytes (for debugging and storage)
//   [12-15] reserved (0x00)
static bool decode_and_pack(ioprox_codec_t *d, uint16_t idx, bool inv) {
    uint8_t  b1, b2, b3, b4, b5, b6;
    uint16_t number;
    uint32_t raw_block1;
    uint32_t raw_block2;

    b1 = bytebits_to_u8_msb_inv(d->bits, (uint16_t)(idx + 9),  inv);
    b2 = bytebits_to_u8_msb_inv(d->bits, (uint16_t)(idx + 18), inv);
    b3 = bytebits_to_u8_msb_inv(d->bits, (uint16_t)(idx + 27), inv);
    b4 = bytebits_to_u8_msb_inv(d->bits, (uint16_t)(idx + 36), inv);
    b5 = bytebits_to_u8_msb_inv(d->bits, (uint16_t)(idx + 45), inv);
    b6 = bytebits_to_u8_msb_inv(d->bits, (uint16_t)(idx + 54), inv);

    if (ioprox_checksum5(b1, b2, b3, b4, b5) != b6) {
        return false;
    }

    number     = (uint16_t)(((uint16_t)b4 << 8) | b5);
    raw_block1 = bytebits_to_byte(d->bits + idx,      32);
    raw_block2 = bytebits_to_byte(d->bits + idx + 32, 32);

    memset(d->data, 0, sizeof(d->data));

    d->data[0] = b3;                       // version
    d->data[1] = b2;                       // facility code
    d->data[2] = (uint8_t)(number >> 8);   // card number high byte
    d->data[3] = (uint8_t)(number & 0xFF); // card number low byte

    // Raw frame bytes (human-readable, stable across re-reads)
    d->data[4]  = (uint8_t)(raw_block1 >> 24);
    d->data[5]  = (uint8_t)(raw_block1 >> 16);
    d->data[6]  = (uint8_t)(raw_block1 >>  8);
    d->data[7]  = (uint8_t)(raw_block1);
    d->data[8]  = (uint8_t)(raw_block2 >> 24);
    d->data[9]  = (uint8_t)(raw_block2 >> 16);
    d->data[10] = (uint8_t)(raw_block2 >>  8);
    d->data[11] = (uint8_t)(raw_block2);
    // d->data[12..15] zeroed by memset above

    return true;
}

// Decodes a raw 8-byte ioProx card frame into the 16-byte output buffer.
// Returns true if the frame checksum is valid.
bool ioprox_decode_raw_to_data(const uint8_t *raw8, uint8_t *output) {
    ioprox_codec_t codec;
    memset(&codec, 0, sizeof(codec));
    ioprox_raw8_to_bits(raw8, &codec);
    if (decode_and_pack(&codec, 0, false)) {
        memcpy(output, codec.data, 16);
        return true;
    }
    return false;
}

// Writes 8 bits of v MSB-first into bits[] starting at position pos.
static void write_bits_msb(uint8_t *bits, uint16_t pos, uint8_t v) {
    for (uint8_t i = 0; i < 8; i++) {
        bits[pos + i] = (v >> (7 - i)) & 1;
    }
}

// Encodes ioProx card parameters into the 16-byte output buffer.
// The encoded frame uses 8+1 bit framing (8 data bits + 1 separator per group).
// Returns false if output pointer is NULL.
bool ioprox_encode_params_to_data(uint8_t version, uint8_t facility, uint16_t number, uint8_t *output) {
    if (!output) return false;

    uint8_t b0 = 0x00;
    uint8_t b1 = 0xF0;
    uint8_t b2 = facility;
    uint8_t b3 = version;
    uint8_t b4 = (uint8_t)(number >> 8);
    uint8_t b5 = (uint8_t)(number & 0xFF);
    uint8_t b6 = ioprox_checksum5(b1, b2, b3, b4, b5);

    uint8_t bits[64] = {0};

    // Pack 7 data bytes using 8+1 framing (data bits + separator)
    write_bits_msb(bits,  0, b0);
    bits[ 8] = 0;
    write_bits_msb(bits,  9, b1);
    bits[17] = 1;
    write_bits_msb(bits, 18, b2);
    bits[26] = 1;
    write_bits_msb(bits, 27, b3);
    bits[35] = 1;
    write_bits_msb(bits, 36, b4);
    bits[44] = 1;
    write_bits_msb(bits, 45, b5);
    bits[53] = 1;
    write_bits_msb(bits, 54, b6);
    bits[62] = 1;
    bits[63] = 1;

    // Decoded fields
    output[0] = b3; // version
    output[1] = b2; // facility code
    output[2] = b4; // card number high byte
    output[3] = b5; // card number low byte

    // Raw bitstream packed into bytes [4..11]
    memset(output + 4, 0, 8);
    for (int i = 0; i < 64; i++) {
        if (bits[i]) {
            output[4 + (i / 8)] |= (uint8_t)(1u << (7 - (i % 8)));
        }
    }

    return true;
}

// Returns true if every separator bit of the frame that starts at off is 1 (0 when inv is true).
// The preamble check already covers the 0 separator at bit 8.
static bool separators_match(const uint8_t *bits, uint16_t off, bool inv) {
    static const uint8_t separators[] = {17, 26, 35, 44, 53, 62, 63};
    for (size_t k = 0; k < sizeof(separators); k++) {
        if (get_bit_inv(bits, (uint16_t)(off + separators[k]), inv) != 1u) return false;
    }
    return true;
}

// scan_tail() checks a frame and the next frame's preamble at each frame position.
#define IOPROX_SCAN_BITS (64 + 10)

// Checks whether the newest bits hold a valid ioProx frame and the next frame's preamble.
// ioprox_decoder_feed() must call this after every new bit. This checks only the newest frame position.
// Returns the index of the frame's first bit if a valid frame was decoded into d->data, otherwise -1.
static int scan_tail(ioprox_codec_t *d) {
    if (d->bit_len < IOPROX_SCAN_BITS) return -1;

    uint16_t start_from = (uint16_t)(d->bit_len - IOPROX_SCAN_BITS);

    for (uint16_t i = start_from; (uint16_t)(i + 64 + 10) <= d->bit_len; i++) {
        for (int inv_i = 0; inv_i <= 1; inv_i++) {
            bool inv = (inv_i == 1);

            // Require two consecutive preambles 64 bits apart (Proxmark-style sync check)
            if (!preamble_match(d->bits, i, inv)) continue;
            if (!preamble_match(d->bits, i + 64, inv)) continue;

            // The checksum is a sum of bytes. A frame read one bit early or late, or with a wrong separator bit, can
            // still pass the checksum. The two preambles set where the frame starts. Every separator bit must be right.
            if (!separators_match(d->bits, i, inv)) continue;

            // The byte after the first separator is 0xF0 in every known ioProx frame. No specification could be found
            // that says it is fixed, so it isn't checked here. Checking it might refuse a few more wrong reads if it is
            // fixed, and would refuse valid cards if it isn't. If it proves fixed, add this line here:
            //
            // if (bytebits_to_u8_msb_inv(d->bits, (uint16_t)(i + 9), inv) != 0xF0) continue;
            //
            // References:
            // - Proxmark3 (client/src/cmdlfio.c): getIOProxBits() writes 0xF0, and the client's decoder refuses any
            //   other value. The device's `lf io watch` doesn't check the byte.
            // - Flipper (lib/lfrfid/protocols/protocol_io_prox_xsf.c): the encoder writes 0xF0. The decoder checks only
            //   the byte's first bit, and a comment says "the second word seems fixed".

            if (decode_and_pack(d, i, inv)) {
                return (int)i;
            }
        }
    }
    return -1;
}

// --- Protocol callbacks ---

static void *ioprox_codec_alloc(void) {
    ioprox_codec_t *d = (ioprox_codec_t *)malloc(sizeof(ioprox_codec_t));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->modem = fsk_alloc(FSK_BITRATE_IOPROX);
    if (d->modem) {
        // Subtract a running DC baseline before the Goertzel (weak-coupling
        // robustness; see hidprox_codec_alloc). Same FSK demod path.
        d->modem->dc_block = true;
    }
    return d;
}

static void ioprox_codec_free(void *codec) {
    ioprox_codec_t *d = (ioprox_codec_t *)codec;
    if (!d) return;
    if (d->modem) {
        fsk_free(d->modem);
        d->modem = NULL;
    }
    free(d);
}

static uint8_t *ioprox_get_data(void *codec) {
    ioprox_codec_t *d = (ioprox_codec_t *)codec;
    return d->data;
}

static void ioprox_decoder_start(void *codec, uint8_t format_hint) {
    (void)format_hint;
    ioprox_codec_t *d = (ioprox_codec_t *)codec;
    d->bit_len = 0;
    memset(d->bits, 0, sizeof(d->bits));
    memset(d->data, 0, sizeof(d->data));
    d->has_candidate = false;
}

static bool ioprox_decoder_feed(void *codec, uint16_t val) {
    ioprox_codec_t *d = (ioprox_codec_t *)codec;
    if (!d || !d->modem) return false;

    bool bit = false;
    if (!fsk_feed(d->modem, val, &bit)) {
        return false;
    }

    push_bit(d, (uint8_t)(bit ? 1u : 0u));

    if (d->bit_len >= IOPROX_SCAN_BITS) {
        int idx = scan_tail(d);
        if (idx >= 0) {
            // The checksum passes a frame whose bit errors cancel in the sum.
            // Report a card only after two separate frames decode to the same data.
            if (d->has_candidate && memcmp(d->candidate, d->data, IOPROX_DATA_SIZE) == 0) {
                ioprox_reset_bits(d);
                return true;
            }

            // Keep this frame as the candidate and drop the buffered bits up to the frame's end.
            // The next frame, whose preamble stays in the buffer, can confirm the candidate with all-new data bits.
            memcpy(d->candidate, d->data, IOPROX_DATA_SIZE);
            d->has_candidate = true;
            uint16_t used = (uint16_t)(idx + 64);
            memmove(d->bits, d->bits + used, d->bit_len - used);
            d->bit_len -= used;
            return false;
        }

        // Discard oldest 64 bits when buffer grows too large to prevent stale noise buildup
        if (d->bit_len >= 512) {
            memmove(d->bits, d->bits + 64, 512 - 64);
            d->bit_len -= 64;
        }
    }

    return false;
}

static inline void ioprox_emit_bit(int *k, bool bit) {
    if (!bit) {
        for (int j = 0; j < LF_FSK2a_PWM_HI_FREQ_LOOP; j++) {
            m_ioprox_pwm_seq_vals[*k].channel_0    = LF_FSK2a_PWM_HI_FREQ_TOP_VALUE / 2;
            m_ioprox_pwm_seq_vals[*k].counter_top  = LF_FSK2a_PWM_HI_FREQ_TOP_VALUE;
            (*k)++;
        }
    } else {
        for (int j = 0; j < LF_FSK2a_PWM_LO_FREQ_LOOP; j++) {
            m_ioprox_pwm_seq_vals[*k].channel_0    = LF_FSK2a_PWM_LO_FREQ_TOP_VALUE / 2;
            m_ioprox_pwm_seq_vals[*k].counter_top  = LF_FSK2a_PWM_LO_FREQ_TOP_VALUE;
            (*k)++;
        }
    }
}

// FSK2a modulator: converts the 8 raw card bytes into a PWM sequence for LF transmission.
const nrf_pwm_sequence_t *ioprox_modulator(ioprox_codec_t *d, uint8_t *buf) {
    (void)d;

    // Raw card data starts at buf[4] (bytes 0-3 are decoded fields)
    uint8_t *raw = &buf[4];

    int k = 0;

    // Emit 64 bits MSB-first
    for (int bi = 0; bi < 8; bi++) {
        uint8_t v = raw[bi];
        for (int bit = 7; bit >= 0; bit--) {
            ioprox_emit_bit(&k, ((v >> bit) & 1u) != 0);
        }
    }

    m_ioprox_pwm_seq.length = (uint16_t)(k * 4);
    return &m_ioprox_pwm_seq;
}

const protocol ioprox = {
    .tag_type = TAG_TYPE_IOPROX,
    .data_size = IOPROX_DATA_SIZE,
    .alloc = (codec_alloc)ioprox_codec_alloc,
    .free = (codec_free)ioprox_codec_free,
    .get_data = (codec_get_data)ioprox_get_data,
    .modulator = (modulator)ioprox_modulator,
    .decoder = {
        .start = (decoder_start)ioprox_decoder_start,
        .feed  = (decoder_feed)ioprox_decoder_feed,
    }
};

// Packs the raw card bitstream into T5577 blocks for writing.
// Block 0: T5577 config word for ioProx (FSK2a, RF/64, max block 2)
// Block 1: first 4 raw bytes
// Block 2: last 4 raw bytes
uint8_t ioprox_t55xx_writer(uint8_t *buf, uint32_t *blks) {
    uint8_t *raw = &buf[4];

    blks[0] = T5577_IOPROX_CONFIG;
    blks[1] = ((uint32_t)raw[0] << 24) |
              ((uint32_t)raw[1] << 16) |
              ((uint32_t)raw[2] <<  8) |
              ((uint32_t)raw[3]);
    blks[2] = ((uint32_t)raw[4] << 24) |
              ((uint32_t)raw[5] << 16) |
              ((uint32_t)raw[6] <<  8) |
              ((uint32_t)raw[7]);

    return IOPROX_T55XX_BLOCK_COUNT;
}
