#include "lf_em410x_adc.h"

#define FRAME_BITS (64)
#define HEADER_BITS (9)
#define ROW_COUNT (10)
#define COLUMN_COUNT (4)

// The antenna rings when the field starts: the ADC saturates, then settles
#define START_SATURATED (0xF0)
#define START_SETTLE_SAMPLES (256)

// Mean difference between the two halves of a bit, in 1/16 of an ADC step per sample. Below it there's no tag.
#define MIN_SIGNAL_X16 (32)

// Each bit must reach this fraction of the average bit strength
#define MIN_BIT_STRENGTH_DIV (6)

#define PHASE_STEPS (16)

static int32_t half_bit_diff(const uint8_t *s, uint32_t half) {
    int32_t diff = 0;
    for (uint32_t i = 0; i < half; i++) {
        diff += (int32_t)s[i] - (int32_t)s[i + half];
    }
    return diff;
}

static uint32_t magnitude(int32_t v) {
    return v < 0 ? (uint32_t)(-v) : (uint32_t)v;
}

static bool parse_frame(uint64_t bits, uint8_t id[EM410X_ADC_ID_SIZE]) {
    // An EM4100 frame has 9 ones in a row only in its header, so at most one rotation can match
    for (uint32_t rotation = 0; rotation < FRAME_BITS; rotation++) {
        const uint64_t frame = rotation ? (bits << rotation) | (bits >> (FRAME_BITS - rotation)) : bits;
        if ((frame >> (FRAME_BITS - HEADER_BITS)) != 0x1FF || (frame & 1)) {
            continue;
        }
        uint8_t column_parity = 0;
        bool ok = true;
        for (uint32_t row = 0; row < ROW_COUNT && ok; row++) {
            const uint8_t value = (frame >> (FRAME_BITS - HEADER_BITS - (row + 1) * (COLUMN_COUNT + 1))) & 0x1F;
            const uint8_t data = value >> 1;
            const uint8_t parity = (value ^ (value >> 1) ^ (value >> 2) ^ (value >> 3) ^ (value >> 4)) & 1;
            ok = parity == 0;
            column_parity ^= data;
            id[row / 2] = (row % 2) ? (uint8_t)(id[row / 2] | data) : (uint8_t)(data << 4);
        }
        if (ok && column_parity == ((frame >> 1) & 0x0F)) {
            return true;
        }
    }
    return false;
}

typedef struct {
    uint64_t bits;
    uint32_t weakest;  // the weakest bit, 0 if the two copies of the frame disagree
    uint32_t average;
} frame_read_t;

static frame_read_t read_frame(const uint8_t *s, uint32_t bit_samples) {
    const uint32_t half = bit_samples / 2;
    frame_read_t read = {.bits = 0, .weakest = UINT32_MAX, .average = 0};

    for (uint32_t i = 0; i < FRAME_BITS; i++) {
        const int32_t first = half_bit_diff(s + i * bit_samples, half);
        const int32_t second = half_bit_diff(s + (i + FRAME_BITS) * bit_samples, half);
        // Both copies of the frame must agree on every bit. This also rejects tags with longer frames (Electra).
        if (first == 0 || second == 0 || (first > 0) != (second > 0)) {
            read.weakest = 0;
            return read;
        }
        const uint32_t strength = magnitude(first + second);
        if (strength < read.weakest) {
            read.weakest = strength;
        }
        read.average += strength;
        read.bits = (read.bits << 1) | (first > 0 ? 1 : 0);
    }
    read.average /= FRAME_BITS;
    return read;
}

em410x_adc_result_t em410x_adc_decode(const uint8_t *samples, size_t count, uint8_t id[EM410X_ADC_ID_SIZE],
                                      uint8_t *bit_samples_out) {
    static const uint8_t BIT_SAMPLES[] = {64, 32, 16};

    size_t start = 0;
    while (start < count && samples[start] >= START_SATURATED) {
        start++;
    }
    start += START_SETTLE_SAMPLES;

    bool signal = false;
    for (size_t r = 0; r < sizeof(BIT_SAMPLES); r++) {
        const uint32_t bit_samples = BIT_SAMPLES[r];
        // One extra bit for the phase search
        const size_t needed = (size_t)(2 * FRAME_BITS + 1) * bit_samples;
        if (start >= count || count - start < needed) {
            continue;
        }

        const uint32_t step = bit_samples / PHASE_STEPS;
        uint32_t best_energy = 0;
        uint32_t best_phase = 0;
        for (uint32_t phase = 0; phase < bit_samples; phase += step) {
            uint32_t energy = 0;
            for (uint32_t i = 0; i < 2 * FRAME_BITS; i++) {
                energy += magnitude(half_bit_diff(samples + start + phase + i * bit_samples, bit_samples / 2));
            }
            if (energy > best_energy) {
                best_energy = energy;
                best_phase = phase;
            }
        }
        // energy / (2 * FRAME_BITS bits * bit_samples / 2 samples), scaled by 16
        if (best_energy * 16 / (FRAME_BITS * bit_samples) < MIN_SIGNAL_X16) {
            continue;
        }
        signal = true;

        // An ID with long runs of equal bits is almost as strong half a bit off. The weakest bit tells the two apart:
        // half a bit off, a pair of different bits has no edge between its halves, only the slope of the envelope.
        // That slope reads as the inverted frame, so never fall back to the worse phase.
        const uint32_t other_phase = (best_phase + bit_samples / 2) % bit_samples;
        frame_read_t read = read_frame(samples + start + best_phase, bit_samples);
        const frame_read_t other = read_frame(samples + start + other_phase, bit_samples);
        if (other.weakest > read.weakest) {
            read = other;
        }
        if (read.weakest == 0 || read.weakest < read.average / MIN_BIT_STRENGTH_DIV) {
            continue;
        }
        if (parse_frame(read.bits, id)) {
            *bit_samples_out = (uint8_t)bit_samples;
            return EM410X_ADC_OK;
        }
    }
    return signal ? EM410X_ADC_NO_FRAME : EM410X_ADC_NO_SIGNAL;
}
