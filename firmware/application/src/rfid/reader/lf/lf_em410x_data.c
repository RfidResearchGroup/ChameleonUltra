#include "lf_reader_data.h"

#include "bsp_delay.h"
#include "bsp_time.h"
#include "circular_buffer.h"
#include "lf_125khz_radio.h"
#include "lf_reader_data.h"
#include "protocols/em410x.h"
#include "protocols/protocols.h"

#define NRF_LOG_MODULE_NAME em410x
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

#define EM410X_BUFFER_SIZE (128)
#define EM410X_ELECTRA_ID_SIZE (13)
// An Electra frame starts with a whole EM410x/64 frame. The second of two clean Electra frames ends 192 bits
// (98 ms) after that first part. The wait is one frame (66 ms) longer than that, because a damaged frame gives
// no read.
#define EM410X_ELECTRA_WAIT_MS (170)
// An EM410x/64 frame repeats every 33 ms on a plain tag and every 66 ms on an Electra tag. The timer steps in 10 ms.
#define EM410X_64_REPEAT_MS (50)
// At RF/64 the time between falling edges is 64, 96 or 128 carrier cycles. A noise spike adds an edge and splits one
// interval in two. Usually one of the two parts is shorter than this. The filter misses a split near the middle of
// a 96 or 128.
#define EM410X_64_SPIKE (48)
// More short intervals than this among the last 64 mean that the tag is RF/32 or RF/16, or that the signal is very
// noisy. The joined intervals of an RF/32 or RF/16 tag can hold a false RF/64 or Electra frame that repeats. Keep this
// below eight: an RF/32 frame has at least eight short intervals, all in its header.
#define EM410X_64_MAX_SHORT (6)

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

// How far an RF/64 interval is from the nearest of 64, 96 and 128 cycles.
static uint16_t em410x_64_error(uint16_t v) {
    uint16_t best = 0xffff;
    for (uint16_t t = 64; t <= 128; t += 32) {
        uint16_t d = v > t ? v - t : t - v;
        if (d < best) {
            best = d;
        }
    }
    return best;
}

// Joins the two parts of an interval that a noise spike split. The filter holds up to two intervals, and passes on
// at most one for each interval it takes. A short part joins the next interval if that one is short too. Otherwise it
// joins the neighbour that leaves the two resulting intervals closer to 64, 96 or 128 cycles.
typedef struct {
    uint16_t held[2];
    uint8_t count;
} em410x_spike_filter;

static uint8_t em410x_spike_filter_feed(em410x_spike_filter *f, uint16_t v, uint16_t *out) {
    if (f->count == 0) {
        f->held[0] = v;
        f->count = 1;
        return 0;
    }
    if (f->count == 1) {
        if (f->held[0] < EM410X_64_SPIKE) {
            f->held[0] += v;
            return 0;
        }
        if (v < EM410X_64_SPIKE) {
            f->held[1] = v;
            f->count = 2;
            return 0;
        }
        *out = f->held[0];
        f->held[0] = v;
        return 1;
    }
    uint16_t p = f->held[0];
    uint16_t s = f->held[1];
    if (v < EM410X_64_SPIKE) {
        f->held[1] = s + v;
        if (s + v < EM410X_64_SPIKE) {
            return 0;
        }
        *out = p;
        f->held[0] = s + v;
    } else if (em410x_64_error(p + s) + em410x_64_error(v) <= em410x_64_error(p) + em410x_64_error(s + v)) {
        *out = p + s;
        f->held[0] = v;
    } else {
        *out = p;
        f->held[0] = s + v;
    }
    f->count = 1;
    return 1;
}

typedef struct {
    const protocol *p;
    void *codec;
    bool filtered;
    uint8_t id[EM410X_ELECTRA_ID_SIZE];
    uint8_t reads;     // how many times in a row the decoder has read this ID
    uint32_t read_ms;  // when it last read an ID
} em410x_decoder;

bool em410x_read(uint8_t *data, uint32_t timeout_ms) {
    // The protocol list's decoders get the intervals as they arrive. The RF/64 decoders also run on the joined
    // intervals, which suit RF/64 only. The EM410x/64 decoder keeps its Manchester phase after a bad interval, even a
    // wrong one. Each decoder here therefore runs once in each phase.
    const protocol *filtered[] = {&em410x_electra, &em410x_electra, &em410x_64, &em410x_64};
    size_t count = em410x_protocols_size + sizeof(filtered) / sizeof(filtered[0]);
    em410x_decoder *decoders = calloc(count, sizeof(em410x_decoder));
    for (size_t i = 0; i < count; i++) {
        em410x_decoder *d = &decoders[i];
        d->filtered = i >= em410x_protocols_size;
        d->p = d->filtered ? filtered[i - em410x_protocols_size] : em410x_protocols[i];
        d->codec = d->p->alloc();
        d->p->decoder.start(d->codec, 0);
        if (d->filtered && (i - em410x_protocols_size) % 2) {
            d->p->decoder.feed(d->codec, 96);  // a 1.5T interval switches to the other phase
        }
    }

    cb_init(&cb, EM410X_BUFFER_SIZE, sizeof(uint16_t));
    init_em410x_hw();
    start_lf_125khz_radio();

    bool ok = false;
    bool done = false;
    uint32_t deadline_ms = timeout_ms;
    em410x_spike_filter spikes = {0};
    bool noisy = false;
    uint64_t short_history = 0;  // one bit for each of the last 64 intervals, set if the interval was short
    autotimer *p_at = bsp_obtain_timer(0);
    while (!done && NO_TIMEOUT_1MS(p_at, deadline_ms)) {
        uint16_t val = 0;
        while (!done && NO_TIMEOUT_1MS(p_at, deadline_ms) && cb_pop_front(&cb, &val)) {
            short_history = (short_history << 1) | (val < EM410X_64_SPIKE);
            bool many_short = __builtin_popcountll(short_history) > EM410X_64_MAX_SHORT;
            noisy |= many_short;
            uint16_t joined = 0;
            bool have_joined = em410x_spike_filter_feed(&spikes, val, &joined) == 1;
            if (joined > 0xff) {
                joined = 0xff;
            }
            for (size_t i = 0; i < count; i++) {
                em410x_decoder *d = &decoders[i];
                if (d->filtered && !have_joined) {
                    continue;
                }
                if (!d->p->decoder.feed(d->codec, d->filtered ? joined : val)) {
                    continue;
                }
                if (d->filtered && many_short) {
                    continue;
                }
                const protocol *p = d->p;
                uint8_t *id = p->get_data(d->codec);
                d->reads = d->reads && memcmp(d->id, id, p->data_size) == 0 ? d->reads + 1 : 1;
                memcpy(d->id, id, p->data_size);
                uint32_t since_ms = p_at->time - d->read_ms;
                d->read_ms = p_at->time;
                // The joined intervals give more reads than the raw ones, and more false reads too. Two equal reads in
                // a row are needed before one counts.
                if (d->filtered && d->reads < 2) {
                    continue;
                }
                // If the same decoder reads the same EM410x/64 ID again one frame later, the tag is plain EM410x and
                // the wait can end.
                if (p == &em410x_64 && d->reads > 1 && since_ms < EM410X_64_REPEAT_MS &&
                    (!ok || memcmp(data + 2, id, p->data_size) == 0)) {
                    done = true;
                }
                // Electra's last 64 bits have no parity, and a bit error can make an EM410x/64 tag look like Electra.
                // Until one decoder reads the same Electra ID twice in a row, report only the EM410x part. A spike in
                // the middle of a 128 clears a bit. In a noisy signal the same bit can go twice, so ask for three.
                if (p == &em410x_electra && d->reads < (noisy ? 3 : 2)) {
                    p = &em410x_64;
                }
                // Two joined RF/32 intervals can pass for one RF/64 interval. An RF/32 or RF/16 read therefore
                // replaces an RF/64 result.
                if (ok && p == &em410x_64) {
                    if (done) {
                        break;
                    }
                    continue;
                }
                data[0] = p->tag_type >> 8;
                data[1] = p->tag_type;
                memcpy(data + 2, id, p->data_size);
                ok = true;
                if (p == &em410x_64 && !done) {
                    deadline_ms = p_at->time + EM410X_ELECTRA_WAIT_MS;
                    continue;
                }
                done = true;
                break;
            }
        }
    }

    bsp_return_timer(p_at);
    stop_lf_125khz_radio();
    uninit_em410x_hw();
    cb_free(&cb);

    for (size_t i = 0; i < count; i++) {
        decoders[i].p->free(decoders[i].codec);
    }
    free(decoders);
    return ok;
}
