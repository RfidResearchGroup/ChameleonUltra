#pragma once

#include "ble_main.h"
#include "nrfx_pwm.h"

/* Exposed so lf_gap.c can stop the PWM and drive LF_ANT_DRIVER directly
 * to create clean field gaps without relying on PWM pin release state. */
extern nrfx_pwm_t m_pwm;

// The carrier the reader sends. Every command uses 125 kHz, except the FDX-B
// reader, which changes it for the time of a read.
typedef enum {
    LF_CARRIER_125KHZ = 0,
    LF_CARRIER_134KHZ,
} lf_carrier_t;

void lf_radio_set_carrier(lf_carrier_t carrier);

void lf_125khz_radio_init(void);
void lf_125khz_radio_uninit(void);

#define LF_PHASE_TICKS_PER_PERIOD 128
void lf_125khz_radio_saadc_phase_set(uint8_t ticks);
void lf_125khz_radio_saadc_enable(lf_adc_callback_t cb);
void lf_125khz_radio_saadc_enable_sized(lf_adc_callback_t cb, uint16_t size);
void lf_125khz_radio_counter_enable(void);
void lf_125khz_radio_counter_disable(void);
void lf_125khz_radio_gpiote_enable(void);
void lf_125khz_radio_saadc_disable(void);
void lf_125khz_radio_gpiote_disable(void);

void start_lf_125khz_radio(void);
void stop_lf_125khz_radio(void);
