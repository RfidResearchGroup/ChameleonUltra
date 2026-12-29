#include "lf_reader_data.h"

#include "bsp_delay.h"
#include "bsp_time.h"
#include "circular_buffer.h"
#include "lf_125khz_radio.h"
#include "lf_em410x_adc.h"
#include "lf_reader_data.h"
#include "lf_reader_generic.h"
#include "protocols/em410x.h"
#include "protocols/protocols.h"

#define NRF_LOG_MODULE_NAME em410x
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

#define EM410X_BUFFER_SIZE (128)

// A capture takes about 80 ms. Some have a disturbed bit and get rejected, so try a few.
#define EM410X_ADC_CAPTURES (6)
#define EM410X_ADC_CAPTURE_TIMEOUT_MS (200)

static uint8_t m_adc_capture[EM410X_ADC_CAPTURE_SAMPLES];

static circular_buffer cb;

// GPIO interrupt recovery function is used to detect the descending edge
void gpio_int0_cb(void) {
    uint32_t cntr = get_lf_counter_value();
    uint16_t val = 0;
    if (cntr > 0xff) {
        val = 0xff;
    } else {
        val = cntr & 0xff;
    }
    cb_push_back(&cb, &val);
    clear_lf_counter_value();
}

static void init_em410x_hw(void) {
    register_rio_callback(gpio_int0_cb);
    lf_125khz_radio_gpiote_enable();
}

static void uninit_em410x_hw(void) {
    lf_125khz_radio_gpiote_disable();
    unregister_rio_callback();
}

static bool em410x_read_edges(uint8_t *data, uint32_t timeout_ms) {
    void **codecs = malloc(em410x_protocols_size * sizeof(void *));
    for (size_t i = 0; i < em410x_protocols_size; i++) {
        codecs[i] = em410x_protocols[i]->alloc();
        em410x_protocols[i]->decoder.start(codecs[i], 0);
    }

    cb_init(&cb, EM410X_BUFFER_SIZE, sizeof(uint16_t));
    init_em410x_hw();
    start_lf_125khz_radio();

    bool ok = false;
    autotimer *p_at = bsp_obtain_timer(0);
    while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
        uint16_t val = 0;
        while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms) && cb_pop_front(&cb, &val)) {
            for (int i = 0; i < em410x_protocols_size; i++) {
                const protocol *p = em410x_protocols[i];
                if (!p->decoder.feed(codecs[i], val)) {
                    continue;
                }
                data[0] = p->tag_type >> 8;
                data[1] = p->tag_type;
                memcpy(data + 2, p->get_data(codecs[i]), p->data_size);
                ok = true;
                break;
            }
        }
    }

    bsp_return_timer(p_at);
    stop_lf_125khz_radio();
    uninit_em410x_hw();
    cb_free(&cb);

    for (size_t i = 0; i < em410x_protocols_size; i++) {
        em410x_protocols[i]->free(codecs[i]);
    }
    free(codecs);
    return ok;
}

static bool em410x_read_adc(uint8_t *data) {
    for (uint8_t i = 0; i < EM410X_ADC_CAPTURES; i++) {
        size_t count = 0;
        if (!raw_read_to_buffer(m_adc_capture, sizeof(m_adc_capture), EM410X_ADC_CAPTURE_TIMEOUT_MS, &count)) {
            return false;
        }
        // A gap in the capture shifts the second frame against the first
        if (count < sizeof(m_adc_capture) || lf_capture_dropped() != 0) {
            continue;
        }

        uint8_t bit_samples = 0;
        const em410x_adc_result_t result = em410x_adc_decode(m_adc_capture, count, data + 2, &bit_samples);
        if (result == EM410X_ADC_NO_SIGNAL) {
            return false;
        }
        if (result == EM410X_ADC_OK) {
            const uint16_t type = bit_samples == 64 ? TAG_TYPE_EM410X_64
                                  : bit_samples == 32 ? TAG_TYPE_EM410X_32 : TAG_TYPE_EM410X_16;
            data[0] = type >> 8;
            data[1] = type & 0xFF;
            return true;
        }
    }
    return false;
}

/**
 * Read an EM410x tag. The edge decoder needs a clean signal from the comparator. If it finds nothing, decode the ADC
 * samples instead, which also reads tags with shallow or asymmetric modulation.
 */
bool em410x_read(uint8_t *data, uint32_t timeout_ms) {
    return em410x_read_edges(data, timeout_ms) || em410x_read_adc(data);
}
