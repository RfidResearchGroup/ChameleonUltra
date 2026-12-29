#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * EM4100 decoder for raw ADC captures (one 8-bit sample per carrier period).
 *
 * The tag derives its bit clock from the reader's carrier, so a frame repeats after exactly 64 bits * RF/n samples.
 * The decoder compares the two halves of each bit instead of timing edges, which still works when the modulation is
 * too shallow for the edge detector. It has no hardware dependencies, so host tests run this exact code.
 */

#define EM410X_ADC_ID_SIZE 5

// Two RF/64 frames, one bit of phase search, and the field start-up that gets skipped
#define EM410X_ADC_CAPTURE_SAMPLES (9216)

typedef enum {
    EM410X_ADC_NO_SIGNAL,  // nothing on the coil modulates the field
    EM410X_ADC_NO_FRAME,   // modulation, but not a clean EM4100 frame
    EM410X_ADC_OK,
} em410x_adc_result_t;

// On EM410X_ADC_OK fills `id` and sets `bit_samples` to the bit length in carrier periods (64, 32 or 16)
em410x_adc_result_t em410x_adc_decode(const uint8_t *samples, size_t count, uint8_t id[EM410X_ADC_ID_SIZE],
                                      uint8_t *bit_samples);
