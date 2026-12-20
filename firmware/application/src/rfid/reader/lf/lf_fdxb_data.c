#include "lf_reader_data.h"

#include <string.h>

#include "bsp_time.h"
#include "circular_buffer.h"
#include "lf_125khz_radio.h"
#include "protocols/fdxb.h"
#include "protocols/protocols.h"

#define NRF_LOG_MODULE_NAME fdxb_reader
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

#define FDXB_BUFFER_SIZE (256)

static circular_buffer cb;
// The count of carrier cycles at the last edge that went into the buffer, or
// when the scan began.
static uint32_t last_count;

/*
 * The decoder finds the place of an edge in the frame from the carrier cycles
 * counted since the scan began, so the counter is left to run. Clearing it at
 * each edge would lose the cycle that ends between the capture and the clear.
 * An edge that finds the buffer full is left out, and the next interval then
 * spans it.
 */
static void fdxb_gpio_int0_cb(void) {
    uint32_t count = get_lf_counter_value();
    uint16_t val = (uint16_t)(count - last_count);
    if (cb_push_back(&cb, &val)) {
        last_count = count;
    }
}

static void init_fdxb_hw(void) {
    register_rio_callback(fdxb_gpio_int0_cb);
    lf_125khz_radio_gpiote_enable();
}

static void uninit_fdxb_hw(void) {
    lf_125khz_radio_gpiote_disable();
    unregister_rio_callback();
}

/**
 * Read an FDX-B tag.
 *
 * @param data: output, the 13 bytes of frame data (see fdxb.h)
 */
bool fdxb_read(uint8_t *data, uint32_t timeout_ms) {
    void *codec = fdxb.alloc();
    if (codec == NULL) {
        return false;
    }
    fdxb.decoder.start(codec, 0);

    cb_init(&cb, FDXB_BUFFER_SIZE, sizeof(uint16_t));

    // FDX-B tags are read at 134.2 kHz. The carrier is changed while the PWM
    // is stopped, and set back to 125 kHz below for the other LF commands.
    lf_radio_set_carrier(LF_CARRIER_134KHZ);

    last_count = get_lf_counter_value();
    init_fdxb_hw();
    start_lf_125khz_radio();

    bool ok = false;
    autotimer *p_at = bsp_obtain_timer(0);
    while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
        uint16_t val = 0;
        while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms) && cb_pop_front(&cb, &val)) {
            if (fdxb.decoder.feed(codec, val)) {
                memcpy(data, fdxb.get_data(codec), fdxb.data_size);
                ok = true;
                break;
            }
        }
    }

    bsp_return_timer(p_at);
    stop_lf_125khz_radio();
    uninit_fdxb_hw();
    lf_radio_set_carrier(LF_CARRIER_125KHZ);
    cb_free(&cb);

    fdxb.free(codec);
    return ok;
}
