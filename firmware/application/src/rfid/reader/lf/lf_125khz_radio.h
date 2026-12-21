#pragma once

#include "ble_main.h"

void lf_125khz_radio_init(void);
void lf_125khz_radio_uninit(void);

#define LF_PHASE_TICKS_PER_PERIOD 128
void lf_125khz_radio_saadc_phase_set(uint8_t ticks);
void lf_125khz_radio_saadc_enable(lf_adc_callback_t cb);
void lf_125khz_radio_gpiote_enable(void);
void lf_125khz_radio_saadc_disable(void);
void lf_125khz_radio_gpiote_disable(void);

/* GPIOTE IN event + PPI latch the carrier count of each edge in hardware. */
void lf_125khz_radio_gpiote_capture_enable(void);
/* Carrier cycles since the previous captured edge. */
uint32_t lf_125khz_radio_edge_interval(void);

void start_lf_125khz_radio(void);
void stop_lf_125khz_radio(void);
