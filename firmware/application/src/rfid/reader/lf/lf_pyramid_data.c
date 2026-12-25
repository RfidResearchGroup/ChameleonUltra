#include "bsp_delay.h"
#include "bsp_time.h"
#include "circular_buffer.h"
#include "lf_125khz_radio.h"
#include "lf_reader_data.h"
#include "lf_reader_main.h"
#include "nrfx_saadc.h"
#include "protocols/pyramid.h"
#include "time.h"
#include "rfid_main.h"

#define NRF_LOG_MODULE_NAME lf_pyramid
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

#define PYRAMID_BUFFER_SIZE (6144)
// The decoder reads a bit from each group of samples, counting from the read's first sample. If the read starts
// near the middle of a bit, each group holds parts of two bits. The decoder can then miss every frame. A second
// decoder starts half a bit later.
#define PYRAMID_PHASE_OFFSET (FSK_BITRATE_HID / 2)

static circular_buffer cb;

// Generation counters used to disarm the SAADC callback without a mutex.
// g_lf_gen is bumped on each new read. g_lf_active_gen is set to the current
// generation before enabling SAADC; the callback drops samples whose generation
// no longer matches.
static volatile uint32_t g_lf_gen        = 0;
static volatile uint32_t g_lf_active_gen = 0;

static void saadc_cb(nrf_saadc_value_t *vals, size_t size) {
    // Snapshot the generation counter once to avoid repeated volatile reads
    uint32_t gen = g_lf_active_gen;
    if (gen == 0) return; // Not armed, ignore

    for (size_t i = 0; i < size; i++) {
        // Check if we were disarmed mid-batch
        if (g_lf_active_gen != gen) return;
        uint16_t v = (uint16_t)vals[i];
        cb_push_back(&cb, &v);
    }
}

static void init_pyramid_hw(void) {
    uint16_t dump   = 0;
    uint32_t my_gen = 0;

    // Stop the radio and disable SAADC before restarting. No time without a field is needed: the card
    // repeats its frame for as long as it has power, so a read can start anywhere in it.
    stop_lf_125khz_radio();
    lf_125khz_radio_saadc_disable();

    // Flush any stale samples from the circular buffer
    while (cb_pop_front(&cb, &dump)) {}

    // Arm the SAADC callback before enabling RF so no early samples are missed
    my_gen          = ++g_lf_gen;
    g_lf_active_gen = my_gen;

    // Start the RF field and let the antenna settle (~1.2 ms, see raw_read_to_buffer()). The card may
    // still be powering up after that. The decoder rejects the bits it reads until then.
    start_lf_125khz_radio();
    bsp_delay_ms(2);

    lf_125khz_radio_saadc_enable(saadc_cb);
}

static void uninit_pyramid_hw(void) {
    uint16_t dump = 0;

    // Disarm first to stop the SAADC callback from pushing new samples
    g_lf_active_gen = 0;

    // Stop RF field and SAADC
    stop_lf_125khz_radio();
    lf_125khz_radio_saadc_disable();

    // Flush samples that arrived between disarm and SAADC stop
    while (cb_pop_front(&cb, &dump)) {}
}

bool pyramid_read(uint8_t *data, uint32_t timeout_ms) {
    void      *codec = NULL;
    void      *codec_late = NULL;
    uint32_t   skipped = 0;
    autotimer *p_at  = NULL;
    uint16_t   val   = 0;
    bool       ok    = false;

    codec = pyramid.alloc();
    pyramid.decoder.start(codec, 0);
    codec_late = pyramid.alloc();
    pyramid.decoder.start(codec_late, 0);

    cb_init(&cb, PYRAMID_BUFFER_SIZE, sizeof(uint16_t));
    init_pyramid_hw();

    p_at = bsp_obtain_timer(0);

    while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms)) {
        while (!ok && NO_TIMEOUT_1MS(p_at, timeout_ms) && cb_pop_front(&cb, &val)) {
            if (pyramid.decoder.feed(codec, val)) {
                memcpy(data, pyramid.get_data(codec), pyramid.data_size);
                ok = true;
            } else if (skipped < PYRAMID_PHASE_OFFSET) {
                skipped++;
            } else if (pyramid.decoder.feed(codec_late, val)) {
                memcpy(data, pyramid.get_data(codec_late), pyramid.data_size);
                ok = true;
            }
        }
    }

    bsp_return_timer(p_at);
    uninit_pyramid_hw();
    cb_free(&cb);
    pyramid.free(codec);
    pyramid.free(codec_late);

    return ok;
}
