#include "lf_reader_data.h"

#include <string.h>

#include "bsp_time.h"
#include "lf_125khz_radio.h"
#include "protocols/fdxb.h"

#define NRF_LOG_MODULE_NAME fdxb_reader
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

/*
 * The tag is read from samples of the ADC, see "Reading" in protocols/fdxb.c,
 * and not from the edges that the EM410x reader uses. An edge needs a signal
 * strong enough to switch the input, and the two cannot be had together: the
 * edges come from the pin that the ADC samples, and it gives none meanwhile.
 *
 * The ADC hands its samples over a buffer at a time. What the processor then
 * does with them disturbs the LF signal for as long as it takes and a little
 * longer. All of it is therefore done right after the change of buffer, and
 * the first FDXB_ADC_GUARD samples of each buffer, taken meanwhile, are left
 * out.
 *
 * The buffers are shorter than the 2048 samples the other readers get. The
 * fold is 8192 carrier cycles long, so with 2048 the samples left out would
 * be the same cells of the fold every time, and those would never get a
 * sample. With 1928 they are other cells each time, and the blocks of the
 * fold start at another place in a bit each time as well. Every cell has a
 * sample after 9 buffers.
 */
#define FDXB_ADC_BUFFER (1928)
#define FDXB_ADC_GUARD (384)

// The samples of the scan.
static fdxb_fold m_fold;
// The count of carrier cycles at the first sample of the buffer that the ADC
// is filling, once it has handed one over.
static uint32_t m_adc_place;
static bool m_adc_placed;
// Buffers that went into the fold.
static volatile uint8_t m_adc_buffers;

/*
 * The ADC takes a sample at every carrier cycle. It has just started on its
 * next buffer when it hands one over, so the count now is where that next
 * buffer starts in the frame, also when the change of buffer lost a sample.
 * Nothing tells that for the first buffer of a scan, which is left out: the
 * field has only just come on in it.
 *
 * Only the place in the fold counts, and a counter of 16 bits wraps after 8
 * folds exactly.
 */
static void fdxb_adc_cb(nrf_saadc_value_t *vals, size_t size) {
    uint32_t place = m_adc_place;
    m_adc_place = get_lf_counter_value();
    if (!m_adc_placed) {
        m_adc_placed = true;
        return;
    }
    if (size > FDXB_ADC_GUARD) {
        fdxb_fold_add(&m_fold, &vals[FDXB_ADC_GUARD], (uint16_t)(size - FDXB_ADC_GUARD), place + FDXB_ADC_GUARD);
    }
    m_adc_buffers++;
}

/**
 * Read an FDX-B tag.
 *
 * @param data: output, the 13 bytes of frame data (see fdxb.h)
 * @param timeout_ms: how long to look for a tag
 */
bool fdxb_read(uint8_t *data, uint32_t timeout_ms) {
    fdxb_fold_start(&m_fold);
    m_adc_placed = false;
    m_adc_buffers = 0;

    // FDX-B tags are read at 134.2 kHz. The carrier is changed while the PWM
    // is stopped, and set back to 125 kHz below for the other LF commands.
    lf_radio_set_carrier(LF_CARRIER_134KHZ);

    lf_125khz_radio_counter_enable();
    start_lf_125khz_radio();
    lf_125khz_radio_saadc_enable_sized(fdxb_adc_cb, FDXB_ADC_BUFFER);

    bool ok = false;
    uint8_t searched = 0;
    autotimer *p_at = bsp_obtain_timer(0);
    while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
        // The fold is searched once for each buffer that went into it. A
        // buffer that comes during the search changes the fold under it, and
        // what was found then does not count.
        uint8_t buffers = m_adc_buffers;
        if (buffers == searched) {
            continue;
        }
        searched = buffers;
        uint8_t frame[FDXB_DATA_SIZE];
        if (fdxb_fold_frame(&m_fold, frame) && m_adc_buffers == buffers) {
            memcpy(data, frame, sizeof(frame));
            ok = true;
        }
    }

    bsp_return_timer(p_at);
    stop_lf_125khz_radio();
    lf_125khz_radio_saadc_disable();
    lf_125khz_radio_counter_disable();
    lf_radio_set_carrier(LF_CARRIER_125KHZ);

    return ok;
}
