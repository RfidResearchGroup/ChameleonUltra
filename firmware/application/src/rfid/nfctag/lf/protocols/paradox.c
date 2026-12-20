#include "paradox.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "nrf_pwm.h"
#include "t55xx.h"

#define PARADOX_FRAME_BITS (96)
#define PARADOX_BUFFER_BITS (104)
#define PARADOX_PREAMBLE_BITS (8)
#define PARADOX_PREAMBLE (0x0F)
#define PARADOX_DATA_BITS (44)
// fc/8 doesn't divide 50, so a 0 bit takes 6 or 7 periods
#define PARADOX_PWM_MAX_ENTRIES (PARADOX_FRAME_BITS * 7)
#define PARADOX_PHASE_COUNT (2)
#define PARADOX_PHASE_OFFSET (25)
#define PARADOX_GOERTZEL_15625 (1.41421356237f)
#define PARADOX_GOERTZEL_12500 (1.61803398875f)

/*
 * Keep Paradox demodulation local. The shared FSK decoder serves other
 * protocols and intentionally retains its raw-window behavior.
 *
 * Paradox is FSK2a at RF/50. Its 96-bit frame starts with 00001111, then
 * carries 44 data bits as Manchester pairs. A following frame's preamble
 * closes the 104-bit decode window. The last four bits of the six-byte
 * decoded value are padding and are not transmitted.
 *
 * Framing and field positions were cross-checked against Flipper Zero's
 * GPLv3 protocol_paradox.c. This implementation uses local FSK and PWM APIs.
 */

#define PARADOX_FSK_BITRATE (50)
#define PARADOX_FSK0_TOP (8)
#define PARADOX_FSK1_TOP (10)

static nrf_pwm_values_wave_form_t m_paradox_pwm_seq_vals[PARADOX_PWM_MAX_ENTRIES] = {};

static nrf_pwm_sequence_t m_paradox_pwm_seq = {
    .values.p_wave_form = m_paradox_pwm_seq_vals,
    .length = 0,
    .repeats = 0,
    .end_delay = 0,
};

typedef struct {
    uint16_t samples[PARADOX_FSK_BITRATE];
    uint8_t sample_count;
} paradox_fsk_demod;

typedef struct {
    uint8_t encoded_bits[PARADOX_BUFFER_BITS];
    uint8_t encoded_bit_count;
    paradox_fsk_demod demod;
} paradox_phase;

typedef struct {
    uint8_t data[PARADOX_DATA_SIZE];
    /*
     * CRC covers data bits 0-33 only; bits 42-43 are unchecked. Report a
     * read only after two separate frames decode to the same value.
     */
    uint8_t candidate[PARADOX_DATA_SIZE];
    bool has_candidate;
    /* Start second candidate after half a 50-sample bit. */
    uint8_t input_sample_count;
    paradox_phase phases[PARADOX_PHASE_COUNT];
} paradox_codec;

static void paradox_build_frame(const uint8_t *data, uint8_t *frame) {
    memset(frame, 0, PARADOX_FRAME_BITS);

    for (uint8_t i = 0; i < PARADOX_PREAMBLE_BITS; i++) {
        frame[i] = (uint8_t)((PARADOX_PREAMBLE >> (7 - i)) & 0x01);
    }

    for (uint8_t i = 0; i < PARADOX_DATA_BITS; i++) {
        uint8_t byte_index = i / 8;
        uint8_t bit_index = (uint8_t)(7 - (i % 8));
        uint8_t bit = (uint8_t)((data[byte_index] >> bit_index) & 0x01);
        uint8_t pair_index = (uint8_t)(PARADOX_PREAMBLE_BITS + (i * 2));

        /* Manchester pairs are 01 for zero and 10 for one. */
        frame[pair_index] = bit;
        frame[pair_index + 1] = (uint8_t)!bit;
    }
}

static bool paradox_preamble_valid(const uint8_t *frame) {
    for (uint8_t i = 0; i < PARADOX_PREAMBLE_BITS; i++) {
        uint8_t expected = (uint8_t)((PARADOX_PREAMBLE >> (7 - i)) & 0x01);
        if (frame[i] != expected) {
            return false;
        }
    }
    return true;
}

static float paradox_goertzel_power(float coefficient, const uint16_t *samples, float mean) {
    float z1 = 0.0f;
    float z2 = 0.0f;

    for (uint8_t i = 0; i < PARADOX_FSK_BITRATE; i++) {
        float z0 = coefficient * z1 - z2 + ((float)samples[i] - mean);
        z2 = z1;
        z1 = z0;
    }

    return z1 * z1 + z2 * z2 - coefficient * z1 * z2;
}

static bool paradox_fsk_feed(paradox_fsk_demod *demod, uint16_t sample, bool *bit) {
    demod->samples[demod->sample_count++] = sample;
    if (demod->sample_count < PARADOX_FSK_BITRATE) {
        return false;
    }

    /* Remove LF_VBIAS/DC leakage before comparing the two FSK bins. */
    uint32_t sum = 0;
    for (uint8_t i = 0; i < PARADOX_FSK_BITRATE; i++) {
        sum += demod->samples[i];
    }
    float mean = (float)sum / (float)PARADOX_FSK_BITRATE;
    float low_frequency_power =
        paradox_goertzel_power(PARADOX_GOERTZEL_15625, demod->samples, mean);
    float high_frequency_power =
        paradox_goertzel_power(PARADOX_GOERTZEL_12500, demod->samples, mean);

    *bit = high_frequency_power > low_frequency_power;
    demod->sample_count = 0;
    return true;
}

static uint8_t paradox_frame_crc(const uint8_t *frame) {
    /*
     * CRC-8/MAXIM covers the 68 Manchester bits preceding the CRC, with
     * four leading zero bits to restore byte alignment (Proxmark3 format).
     * Initial value is zero; reflected polynomial is 0x8C; final XOR is 0x06.
     */
    uint8_t crc = 0;
    uint8_t position = PARADOX_PREAMBLE_BITS;
    for (uint8_t byte_index = 0; byte_index < 9; byte_index++) {
        uint8_t byte = 0;
        uint8_t bit_count = byte_index == 0 ? 4 : 8;
        for (uint8_t bit = 0; bit < bit_count; bit++) {
            byte = (uint8_t)((byte << 1) | frame[position++]);
        }
        crc ^= byte;
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = (uint8_t)((crc >> 1) ^ ((crc & 1) ? 0x8C : 0));
        }
    }
    return (uint8_t)(crc ^ 0x06);
}

static bool paradox_decode_frame(const paradox_phase *phase, uint8_t *output) {
    uint8_t decoded[PARADOX_DATA_SIZE] = {0};

    if (phase->encoded_bit_count < PARADOX_BUFFER_BITS ||
        !paradox_preamble_valid(phase->encoded_bits) ||
        !paradox_preamble_valid(phase->encoded_bits + PARADOX_FRAME_BITS)) {
        return false;
    }

    for (uint8_t i = 0; i < PARADOX_DATA_BITS; i++) {
        uint8_t pair_index = (uint8_t)(PARADOX_PREAMBLE_BITS + (i * 2));
        uint8_t pair = (uint8_t)((phase->encoded_bits[pair_index] << 1) |
                                 phase->encoded_bits[pair_index + 1]);
        uint8_t bit;

        if (pair == 0x01) {
            bit = 0;
        } else if (pair == 0x02) {
            bit = 1;
        } else {
            return false;
        }

        decoded[i / 8] |= (uint8_t)(bit << (7 - (i % 8)));
    }

    uint8_t stored_crc = (uint8_t)((decoded[4] << 2) | (decoded[5] >> 6));
    if (stored_crc != paradox_frame_crc(phase->encoded_bits)) {
        return false;
    }

    /* Four low padding bits stay zero, matching the six-byte wire format. */
    memcpy(output, decoded, PARADOX_DATA_SIZE);
    return true;
}

static void paradox_push_bit(paradox_phase *phase, bool bit) {
    if (phase->encoded_bit_count < PARADOX_BUFFER_BITS) {
        phase->encoded_bits[phase->encoded_bit_count++] = (uint8_t)bit;
        return;
    }

    memmove(phase->encoded_bits,
            phase->encoded_bits + 1,
            PARADOX_BUFFER_BITS - 1);
    phase->encoded_bits[PARADOX_BUFFER_BITS - 1] = (uint8_t)bit;
}

static bool paradox_phase_feed(paradox_phase *phase, uint16_t sample, uint8_t *data) {
    bool bit = false;
    if (!paradox_fsk_feed(&phase->demod, sample, &bit)) {
        return false;
    }

    paradox_push_bit(phase, bit);
    return paradox_decode_frame(phase, data);
}

static void *paradox_alloc(void) {
    return calloc(1, sizeof(paradox_codec));
}

static void paradox_free(void *codec_ptr) {
    free(codec_ptr);
}

static uint8_t *paradox_get_data(void *codec_ptr) {
    paradox_codec *codec = (paradox_codec *)codec_ptr;
    return codec == NULL ? NULL : codec->data;
}

static void paradox_decoder_start(void *codec_ptr, uint8_t format) {
    (void)format;
    paradox_codec *codec = (paradox_codec *)codec_ptr;
    if (codec == NULL) {
        return;
    }

    memset(codec, 0, sizeof(*codec));
}

static bool paradox_decoder_feed(void *codec_ptr, uint16_t sample) {
    paradox_codec *codec = (paradox_codec *)codec_ptr;
    if (codec == NULL) {
        return false;
    }

    uint8_t decoded[PARADOX_DATA_SIZE];
    bool found = paradox_phase_feed(&codec->phases[0], sample, decoded);
    if (codec->input_sample_count >= PARADOX_PHASE_OFFSET) {
        found = paradox_phase_feed(&codec->phases[1], sample, decoded) || found;
    }
    if (codec->input_sample_count < PARADOX_PHASE_OFFSET) {
        codec->input_sample_count++;
    }
    if (!found) {
        return false;
    }

    if (codec->has_candidate && memcmp(codec->candidate, decoded, PARADOX_DATA_SIZE) == 0) {
        memcpy(codec->data, decoded, PARADOX_DATA_SIZE);
        return true;
    }

    /*
     * Keep the new value as the candidate. Drop buffered bits in both phases
     * so the confirming decode uses only bits from a later frame, not the
     * same frame seen by the other phase or the shared window bits.
     */
    memcpy(codec->candidate, decoded, PARADOX_DATA_SIZE);
    codec->has_candidate = true;
    for (uint8_t i = 0; i < PARADOX_PHASE_COUNT; i++) {
        codec->phases[i].encoded_bit_count = 0;
    }
    return false;
}

// End the bit at the subcarrier period edge nearest its RF/50 boundary, counted from the frame start
static void paradox_emit_bit(uint16_t *index, uint32_t *cycles, uint32_t boundary, bool bit) {
    uint16_t counter_top = bit ? PARADOX_FSK1_TOP : PARADOX_FSK0_TOP;

    while (*cycles + counter_top / 2 < boundary) {
        m_paradox_pwm_seq_vals[*index].channel_0 = counter_top / 2;
        m_paradox_pwm_seq_vals[*index].counter_top = counter_top;
        (*index)++;
        *cycles += counter_top;
    }
}

static nrf_pwm_sequence_t *paradox_modulator(void *codec_ptr, uint8_t *data) {
    (void)codec_ptr;
    uint8_t frame[PARADOX_FRAME_BITS];
    uint16_t index = 0;
    uint32_t cycles = 0;  // carrier cycles sent since the frame started

    paradox_build_frame(data, frame);
    for (uint8_t i = 0; i < PARADOX_FRAME_BITS; i++) {
        paradox_emit_bit(&index, &cycles, (uint32_t)(i + 1) * PARADOX_FSK_BITRATE, frame[i] != 0);
    }

    m_paradox_pwm_seq.length = (uint16_t)(index * 4);
    return &m_paradox_pwm_seq;
}

const protocol paradox = {
    .tag_type = TAG_TYPE_PARADOX,
    .data_size = PARADOX_DATA_SIZE,
    .alloc = paradox_alloc,
    .free = paradox_free,
    .get_data = paradox_get_data,
    .modulator = paradox_modulator,
    .decoder = {
        .start = paradox_decoder_start,
        .feed = paradox_decoder_feed,
    },
};

uint8_t paradox_t55xx_writer(uint8_t *data, uint32_t *blks) {
    uint8_t frame[PARADOX_FRAME_BITS];

    paradox_build_frame(data, frame);
    blks[0] = T5577_PARADOX_CONFIG;
    for (uint8_t block = 0; block < PARADOX_T55XX_BLOCK_COUNT - 1; block++) {
        uint32_t word = 0;
        for (uint8_t bit = 0; bit < 32; bit++) {
            word = (word << 1) | frame[(block * 32) + bit];
        }
        blks[block + 1] = word;
    }
    return PARADOX_T55XX_BLOCK_COUNT;
}
