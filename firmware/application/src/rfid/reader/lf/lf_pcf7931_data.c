#include "lf_pcf7931_data.h"

#include <string.h>

#include "app_status.h"
#include "app_util_platform.h"
#include "bsp_delay.h"
#include "bsp_time.h"
#include "bsp_wdt.h"
#include "hw_connect.h"
#include "lf_125khz_radio.h"
#include "nrf_gpio.h"
#include "nrf_pwm.h"
#include "nrfx_pwm.h"

#define NRF_LOG_MODULE_NAME lf_pcf7931
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

/* =======================================================================
 * Timing.  Everything is counted in T0 = one 125 kHz carrier period, which is
 * also one SAADC sample (the SAADC is triggered by every PWM period end) and
 * one step of a PWM sequence, so receive and transmit share one time base.
 * ===================================================================== */
#define PCF_BIT_T0            64u
#define PCF_BLOCK_T0          (128u * PCF_BIT_T0)          /* 8192 */
#define PCF_PMC_T0            384u
#define PCF_BLOCK_PERIOD_T0   (PCF_BLOCK_T0 + PCF_PMC_T0)  /* 8576: block start to block start */

#define PCF_RESET_OFF_MS      100u    /* field off long enough for a power-on reset */
#define PCF_SAADC_BATCH       2048u   /* samples per SAADC callback (ADC_BUF_SIZE)  */

/* ---- receive ----
 * LF_OA (the envelope the SAADC samples) answers each low->high CDP
 * transition with a rise that then decays, while the opposite transitions are
 * mostly hidden under that decay.  So we time the rises: they mark every
 * second transition and are 64, 96 or 128 T0 apart.
 *
 * A real rise is either steep (>= PCF_RX_SLOPE within 3 samples), or leaves
 * the floor (below PCF_RX_FLOOR) and reaches PCF_RX_REACH within
 * PCF_RX_FLOOR_WITHIN samples: some climb slowly in two steps, and the first
 * rise of a block starts from the unmodulated level (~85), not the floor.
 * Antenna ringing rebounds climb gently from ~90-120 and match neither.  The
 * thresholds were set from captures on two devices against a known tag. */
#define PCF_RX_SLOPE          80u
#define PCF_RX_FLOOR          30u
#define PCF_RX_REACH          80u
#define PCF_RX_FLOOR_WITHIN   16u
#define PCF_RX_STEP           15u     /* a steep climb starts at the first step this big */
#define PCF_RX_RISE_LAG       1u      /* rise timestamp lags the transition           */
#define PCF_RX_MIN_IV         56u     /* closer than this: same rise or ringing        */
#define PCF_RX_TOL            10u     /* +/- tolerance on 64/96/128                   */
#define PCF_RX_PMC_IV         300u    /* a rise-to-rise gap this long spans a PMC     */
#define PCF_RX_GRID_TOL       24u     /* a rise this close to the block grid starts a block */
#define PCF_RX_SETTLE         1000u   /* ignore the field start-up                    */
#define PCF_RX_FIRST_MIN      1200u   /* after a power-on reset the first block starts
                                         ~2190 T0 in; earlier means no reset happened */
#define PCF_RX_MAX_SLOTS      32u     /* blocks recorded per session                  */
#define PCF_READ_MS           1500u   /* >= 2 cycles even with 9 blocks per cycle     */

/* ---- transmit (PM3 armsrc/pcf7931.c uses the same frame) ---- */
#define PCF_TX_PROBE_MS       60u     /* enough to see block RFB start (~17.5 ms)     */
#define PCF_TX_PULSE_AT       335u    /* PMC pulse start after the block (319..351)   */
#define PCF_TX_PULSE_LEN      3u      /* 3 T0 = enter/stay in program mode            */
#define PCF_TX_FRAME_LEAD     32u     /* first frame starts 32 T0 after the pulse     */
#define PCF_TX_FRAME          128u
#define PCF_TX_BIT1_AT        34u     /* '1': gap in the 32..40 window                */
#define PCF_TX_BIT0_AT        98u     /* '0': gap in the 96..104 window               */
/* Width of the data gaps.  The tag only accepts a narrow range, and where it
 * lies depends on how fast the reader's antenna decays: 4-5 T0 on the
 * Chameleon Ultra, 6 T0 on the nRF52 devkit.  Tried in this order until the
 * read-after-write echo verifies (a rejected frame leaves the EEPROM alone). */
static const uint8_t PCF_TX_BIT_LENS[] = {5u, 4u, 6u};
#define PCF_TX_EEPROM         640u
/* The read-after-write block follows the frame after the EEPROM time and a
 * PMC: accept a block starting in this window after the end of the frame. */
#define PCF_TX_RB_MIN         (PCF_TX_EEPROM / 2u)
#define PCF_TX_RB_MAX         (PCF_TX_EEPROM + PCF_PMC_T0 + 256u)
#define PCF_TX_DEBUG_LEAD     1500u   /* debug capture starts this long before the pulse */

#define PCF_PWM_ON            2u      /* COUNTERTOP is 4: 50% duty = carrier          */
#define PCF_PWM_OFF           0u      /* 0% duty: driver held low, no field            */

/* One buffer holds the PWM sequence of a write (one uint16 per T0) followed by
 * that session's optional debug capture, or a standalone raw capture. */
#define PCF_BUF_WORDS         32000u
static uint16_t g_buf[PCF_BUF_WORDS];

/* Last raw capture, served by pcf7931_capture_raw(). */
static uint8_t *g_raw_base;
static uint32_t g_raw_len;

/* =======================================================================
 * Receiver.  Runs entirely in the SAADC callback: the driver hands over
 * 2048-sample batches from its ISR, so the samples are consumed right there
 * instead of being queued (a small queue silently dropped most of each batch).
 * ===================================================================== */
typedef struct {
    uint32_t t;                 /* samples (= T0) since the field came up */
    uint8_t  h1, h2, h3;        /* the previous three samples             */
    uint32_t floor_t;           /* last sample below PCF_RX_FLOOR         */
    bool     armed;
    bool     have_rise;
    uint32_t first_rise;
    uint32_t last_rise;

    uint8_t  cur[PCF7931_BLOCK_SIZE];
    uint8_t  nbits;
    uint8_t  phase;             /* 1: last rise on a bit boundary, 2: on a mid-bit */
    bool     bad;
    bool     done;              /* current block finished, waiting for the next */
    int16_t  slot;              /* block index since power-up, -1 before the first */

    uint32_t slot_start[PCF_RX_MAX_SLOTS];
    uint8_t  slot_data[PCF_RX_MAX_SLOTS][PCF7931_BLOCK_SIZE];
    bool     slot_ok[PCF_RX_MAX_SLOTS];

    uint8_t *raw;               /* optional raw capture of the samples ... */
    uint32_t raw_cap;
    uint32_t raw_n;
    uint32_t raw_start;         /* ... from this T0 on                     */
} pcf_rx_t;

static pcf_rx_t g_rx;

static inline uint32_t volatile_read(const uint32_t *p) {
    return *(const volatile uint32_t *)p;
}

static void rx_reset(uint8_t *raw, uint32_t raw_cap, uint32_t raw_start) {
    memset(&g_rx, 0, sizeof(g_rx));
    g_rx.slot = -1;
    g_rx.raw = raw;
    g_rx.raw_cap = raw_cap;
    g_rx.raw_start = raw_start;
}

static uint32_t rx_slot_count(void) {
    uint32_t n = (g_rx.slot < 0) ? 0 : (uint32_t)g_rx.slot + 1u;
    return (n > PCF_RX_MAX_SLOTS) ? PCF_RX_MAX_SLOTS : n;
}

static void rx_push_bit(uint8_t bit) {
    if (g_rx.nbits >= 128) {
        g_rx.bad = true;
        return;
    }
    if (bit) {
        g_rx.cur[g_rx.nbits >> 3] |= (uint8_t)(1u << (g_rx.nbits & 7));  /* LSB first */
    }
    g_rx.nbits++;
}

static void rx_finish_block(void) {
    if (!g_rx.done && g_rx.slot >= 0 && g_rx.slot < (int16_t)PCF_RX_MAX_SLOTS &&
            g_rx.nbits == 128 && !g_rx.bad) {
        memcpy(g_rx.slot_data[g_rx.slot], g_rx.cur, PCF7931_BLOCK_SIZE);
        g_rx.slot_ok[g_rx.slot] = true;
    }
    g_rx.done = true;
}

/* Blocks follow each other every PCF_BLOCK_PERIOD_T0 from the first one, so a
 * block's slot is its start time on that grid.  Numbering by time (never going
 * backwards) means a block start we failed to see costs one copy, not the
 * numbering of everything after it.  A block's first rise is always on a bit
 * boundary: every block starts at the lower clipping level, so its first
 * transition always has the polarity we see as a rise. */
static void rx_start_block(uint32_t t) {
    int32_t k = 0;
    if (g_rx.slot >= 0) {
        k = (int32_t)((t - g_rx.first_rise + PCF_BLOCK_PERIOD_T0 / 2u) / PCF_BLOCK_PERIOD_T0);
        if (k <= g_rx.slot) {
            k = g_rx.slot + 1;
        }
    }
    rx_finish_block();
    g_rx.slot = (int16_t)((k > (int32_t)PCF_RX_MAX_SLOTS) ? (int32_t)PCF_RX_MAX_SLOTS : k);
    memset(g_rx.cur, 0, sizeof(g_rx.cur));
    g_rx.nbits = 0;
    g_rx.phase = 1;
    g_rx.bad = false;
    g_rx.done = g_rx.slot >= (int16_t)PCF_RX_MAX_SLOTS;
    if (!g_rx.done) {
        g_rx.slot_start[g_rx.slot] = t;
    }
}

static uint32_t rx_quantize(uint32_t iv) {
    static const uint32_t steps[] = {64u, 96u, 128u};
    for (size_t i = 0; i < 3; i++) {
        if (iv + PCF_RX_TOL >= steps[i] && iv <= steps[i] + PCF_RX_TOL) {
            return steps[i];
        }
    }
    return 0;
}

/*
 * Rises mark every second transition, and there is a transition on every bit
 * boundary, so a rise sits either on a boundary (phase 1) or mid-bit (phase 2).
 * Given the phase, each rise-to-rise interval decodes unambiguously:
 *   boundary:  64 -> 0      96 -> 1,0 (now mid-bit)   128 -> 1,1
 *   mid-bit:   64 -> 0      96 -> 1   (now boundary)  128 -> impossible
 */
static void rx_interval(uint32_t iv, uint32_t t) {
    if (iv >= PCF_RX_PMC_IV) {
        rx_start_block(t);
        return;
    }
    uint32_t q = rx_quantize(iv);
    if (q == 0) {
        /* Either the PMC lead-in right after a complete block, or a glitch:
         * close the block; a glitched one fails the 128-bit check. */
        rx_finish_block();
        return;
    }
    if (g_rx.done) {
        return;
    }
    if (g_rx.phase == 1) {
        if (q == 64) {
            rx_push_bit(0);
        } else if (q == 96) {
            rx_push_bit(1);
            rx_push_bit(0);
            g_rx.phase = 2;
        } else {
            rx_push_bit(1);
            rx_push_bit(1);
        }
    } else {
        if (q == 64) {
            rx_push_bit(0);
        } else if (q == 96) {
            rx_push_bit(1);
            g_rx.phase = 1;
        } else {
            g_rx.bad = true;
        }
    }
}

static void rx_rise(uint32_t t) {
    if (!g_rx.have_rise) {
        g_rx.have_rise = true;
        g_rx.first_rise = t;
        g_rx.last_rise = t;
        rx_start_block(t);
        return;
    }
    if (t - g_rx.last_rise < PCF_RX_MIN_IV) {
        return;
    }
    /* A rise on the block grid starts that block, even if the PMC gap before
     * it was broken up by a spurious rise. */
    uint32_t d    = t - g_rx.first_rise;
    uint32_t k    = (d + PCF_BLOCK_PERIOD_T0 / 2u) / PCF_BLOCK_PERIOD_T0;
    uint32_t grid = k * PCF_BLOCK_PERIOD_T0;
    if ((int32_t)k > g_rx.slot && d + PCF_RX_GRID_TOL >= grid && d <= grid + PCF_RX_GRID_TOL) {
        rx_start_block(t);
    } else {
        rx_interval(t - g_rx.last_rise, t);
    }
    g_rx.last_rise = t;
}

static void pcf_rx_saadc_cb(nrf_saadc_value_t *vals, size_t size) {
    for (size_t i = 0; i < size; i++) {
        /* 14-bit single-ended: clamp the small negative readings near 0 V
         * and map 0..16383 onto 0..255. */
        int32_t raw = (vals[i] < 0) ? 0 : vals[i];
        uint32_t v = (uint32_t)raw >> 6;
        uint8_t s = (v > 0xff) ? 0xff : (uint8_t)v;

        uint32_t t = g_rx.t++;
        if (t >= g_rx.raw_start && g_rx.raw_n < g_rx.raw_cap) {
            g_rx.raw[g_rx.raw_n++] = s;
        }
        if (t >= PCF_RX_SETTLE) {
            if (s < PCF_RX_FLOOR) {
                g_rx.floor_t = t;
            }
            if (s <= g_rx.h1) {
                g_rx.armed = true;               /* stopped rising */
            } else if (g_rx.armed) {
                if (s >= PCF_RX_REACH && t - g_rx.floor_t <= PCF_RX_FLOOR_WITHIN) {
                    g_rx.armed = false;
                    rx_rise(g_rx.floor_t + 1);
                } else if (s >= g_rx.h3 + PCF_RX_SLOPE) {
                    g_rx.armed = false;
                    uint32_t start = (g_rx.h2 >= g_rx.h3 + PCF_RX_STEP) ? t - 2 :
                                     (g_rx.h1 >= g_rx.h2 + PCF_RX_STEP) ? t - 1 : t;
                    rx_rise(start);
                }
            }
        }
        g_rx.h3 = g_rx.h2;
        g_rx.h2 = g_rx.h1;
        g_rx.h1 = s;
    }
}

/* The SAADC driver restarts conversion from its END interrupt; samples
 * triggered before that interrupt runs are lost.  All app interrupts default
 * to priority 6 and don't preempt each other, so run the SAADC one at the
 * highest app priority while we listen.  Re-initialising the SAADC when the
 * callback is unregistered restores the default. */
static void rx_saadc_enable(void) {
    lf_125khz_radio_saadc_enable(pcf_rx_saadc_cb);
    NVIC_SetPriority(SAADC_IRQn, APP_IRQ_PRIORITY_HIGH);
}

static void wait_ms(uint32_t ms) {
    autotimer *p_at = bsp_obtain_timer(0);
    while (NO_TIMEOUT_1MS(p_at, ms)) {
        bsp_wdt_feed();
    }
    bsp_return_timer(p_at);
}

/* Power the tag with the plain carrier and listen for `ms` milliseconds
 * (or until the raw capture buffer, if any, is full). */
static void rx_session_carrier(uint32_t ms) {
    rx_saadc_enable();
    start_lf_125khz_radio();
    autotimer *p_at = bsp_obtain_timer(0);
    while (NO_TIMEOUT_1MS(p_at, ms)) {
        bsp_wdt_feed();
        if (g_rx.raw_cap && volatile_read(&g_rx.raw_n) >= g_rx.raw_cap) {
            break;
        }
    }
    bsp_return_timer(p_at);
    stop_lf_125khz_radio();
    lf_125khz_radio_saadc_disable();
}

/* Power the tag with a precomputed field waveform (one PWM value per T0,
 * played once by the PWM hardware), then keep the carrier for `tail` more T0,
 * and listen meanwhile.  With no STOP at the end of the sequence the PWM keeps
 * generating periods with the last value, which is carrier-on, so the tail
 * needs no buffer space.  The last partial SAADC batch is never delivered once
 * the PWM stops, so the tail must cover a batch beyond what is to be heard. */
static void rx_session_sequence(const uint16_t *seq, uint16_t len, uint32_t tail) {
    rx_saadc_enable();
    nrfx_pwm_stop(&m_pwm, true);
    nrf_pwm_decoder_set(m_pwm.p_registers, NRF_PWM_LOAD_COMMON, NRF_PWM_STEP_AUTO);

    nrf_pwm_sequence_t const s0 = {
        .values.p_common = seq,
        .length          = len,
        .repeats         = 0,
        .end_delay       = 0,
    };
    TAG_FIELD_LED_ON();
    nrfx_pwm_simple_playback(&m_pwm, &s0, 1, 0);

    uint32_t total = (uint32_t)len + tail;
    autotimer *p_at = bsp_obtain_timer(0);
    while (NO_TIMEOUT_1MS(p_at, total * 8u / 1000u + 50u) &&
            volatile_read(&g_rx.t) + PCF_SAADC_BATCH < total) {
        bsp_wdt_feed();
    }
    bsp_return_timer(p_at);

    nrfx_pwm_stop(&m_pwm, true);
    TAG_FIELD_LED_OFF();
    nrf_pwm_decoder_set(m_pwm.p_registers, NRF_PWM_LOAD_INDIVIDUAL, NRF_PWM_STEP_AUTO);
    lf_125khz_radio_saadc_disable();
}

/* =======================================================================
 * READ
 * ===================================================================== */

/* Block transmitted at position `pos` of the cycle. */
static uint8_t cycle_block(uint8_t rfb, bool rb1, uint32_t pos) {
    if (rb1) {
        return (pos == 0) ? 1u : (uint8_t)((rfb + pos - 1u) & 7u);
    }
    return (uint8_t)((rfb + pos) & 7u);
}

/* Cycle position of slot j, given that slot k is at position pos_k. */
static uint32_t cycle_pos(uint32_t j, uint32_t k, uint32_t pos_k, uint32_t period) {
    return (pos_k + period * PCF_RX_MAX_SLOTS + j - k) % period;
}

/* Find the transmission period: the smallest P for which decoded blocks P
 * slots apart agree.  A rare corrupted copy that still came out as 128 bits
 * spoils at most two pairs, so tolerate up to one disagreement in five. */
static uint32_t rx_period(uint32_t nslots) {
    for (uint32_t p = 1; p <= 9; p++) {
        uint32_t agree = 0, disagree = 0;
        for (uint32_t k = 0; k + p < nslots; k++) {
            if (!g_rx.slot_ok[k] || !g_rx.slot_ok[k + p]) {
                continue;
            }
            if (memcmp(g_rx.slot_data[k], g_rx.slot_data[k + p], PCF7931_BLOCK_SIZE) == 0) {
                agree++;
            } else {
                disagree++;
            }
        }
        if (agree > 0 && disagree * 4u <= agree) {
            return p;
        }
    }
    return 0;
}

/* Look for a decoded block 1 whose RFB/RLB/RB1 match the observed period and
 * that most copies at block 1's cycle positions agree with. */
static bool rx_find_block1(uint32_t nslots, uint32_t period,
                           uint8_t *rfb, bool *rb1, uint32_t *anchor_slot, uint32_t *anchor_pos) {
    for (uint32_t k = 0; k < nslots; k++) {
        if (!g_rx.slot_ok[k]) {
            continue;
        }
        const uint8_t *b = g_rx.slot_data[k];
        bool reserved_clear = (b[14] & 0x78u) == 0 && (b[15] & 0xF8u) == 0;
        for (int i = 8; i <= 13; i++) {
            reserved_clear = reserved_clear && b[i] == 0;
        }
        if (!reserved_clear) {
            continue;
        }
        uint8_t c_rfb = b[14] & 7u;
        bool    c_rb1 = (b[14] & 0x80u) != 0;
        uint8_t c_rlb = b[15] & 7u;
        uint32_t n = ((uint32_t)(c_rlb - c_rfb) & 7u) + 1u;
        if (n + (c_rb1 ? 1u : 0u) != period) {
            continue;
        }
        for (uint32_t pos = 0; pos < period; pos++) {
            if (cycle_block(c_rfb, c_rb1, pos) != 1u) {
                continue;
            }
            uint32_t same = 0, other = 0;
            for (uint32_t j = 0; j < nslots; j++) {
                if (!g_rx.slot_ok[j] || cycle_block(c_rfb, c_rb1, cycle_pos(j, k, pos, period)) != 1u) {
                    continue;
                }
                if (memcmp(g_rx.slot_data[j], b, PCF7931_BLOCK_SIZE) == 0) {
                    same++;
                } else {
                    other++;
                }
            }
            if (same > other) {
                *rfb = c_rfb;
                *rb1 = c_rb1;
                *anchor_slot = k;
                *anchor_pos = pos;
                return true;
            }
        }
    }
    return false;
}

uint8_t scan_pcf7931(pcf7931_data_t *out) {
    memset(out, 0, sizeof(*out));

    wait_ms(PCF_RESET_OFF_MS);   /* start from a power-on reset */
    rx_reset(NULL, 0, 0);
    rx_session_carrier(PCF_READ_MS);
    rx_finish_block();

    uint32_t nslots = rx_slot_count();
    uint32_t nok = 0;
    for (uint32_t k = 0; k < nslots; k++) {
        nok += g_rx.slot_ok[k];
    }
    if (nok == 0) {
        NRF_LOG_INFO("pcf7931: no block decoded (%u slots)", (unsigned)nslots);
        return STATUS_LF_TAG_NO_FOUND;
    }

    uint32_t period = rx_period(nslots);
    if (period == 0) {
        period = (nslots < 9) ? nslots : 9;   /* not repeated yet: take slots as seen */
    }

    /* Block numbering: from block 1's RFB/RLB/RB1 if it was decoded,
     * otherwise slot 0 (the first block after reset) is taken as block 0. */
    uint8_t  rfb = 0;
    bool     rb1 = false;
    uint32_t anchor_slot = 0, anchor_pos = 0;
    bool numbered = rx_find_block1(nslots, period, &rfb, &rb1, &anchor_slot, &anchor_pos);

    uint8_t slot_blk[PCF_RX_MAX_SLOTS];     /* block number per slot, 0xff = none */
    for (uint32_t j = 0; j < nslots; j++) {
        slot_blk[j] = g_rx.slot_ok[j] ? cycle_block(rfb, rb1, cycle_pos(j, anchor_slot, anchor_pos, period))
                                      : 0xffu;
    }

    /* Majority vote per block number. */
    for (uint8_t blk = 0; blk < PCF7931_BLOCK_COUNT; blk++) {
        uint32_t total = 0, best = 0;
        int32_t  best_slot = -1;
        for (uint32_t j = 0; j < nslots; j++) {
            if (slot_blk[j] != blk) {
                continue;
            }
            total++;
            uint32_t same = 0;
            for (uint32_t i = 0; i < nslots; i++) {
                if (slot_blk[i] == blk && memcmp(g_rx.slot_data[i], g_rx.slot_data[j], PCF7931_BLOCK_SIZE) == 0) {
                    same++;
                }
            }
            if (same > best) {
                best = same;
                best_slot = (int32_t)j;
            }
        }
        if (best_slot >= 0 && best * 2u > total) {
            memcpy(&out->mem[blk * PCF7931_BLOCK_SIZE], g_rx.slot_data[best_slot], PCF7931_BLOCK_SIZE);
            out->block_valid |= (uint8_t)(1u << blk);
            out->copies[blk] = (uint8_t)best;
        }
    }

    out->period = (uint8_t)period;
    out->flags  = numbered ? PCF7931_FLAG_NUMBERED : 0;
    NRF_LOG_INFO("pcf7931: slots=%u ok=%u period=%u valid=0x%02x numbered=%u",
                 (unsigned)nslots, (unsigned)nok, (unsigned)period, out->block_valid, numbered);
    return out->block_valid ? STATUS_LF_TAG_OK : STATUS_LF_TAG_NO_FOUND;
}

/* =======================================================================
 * WRITE
 * The whole programming frame is rendered into a PWM sequence and played by
 * the hardware, so every field gap is exact to the carrier period (the tag
 * counts carrier periods) and immune to interrupt/SoftDevice latency.  The
 * PMC the gap must hit is found by first measuring when block RFB starts
 * after power-up, which is deterministic for a given tag.
 * ===================================================================== */
static void seq_fill(uint32_t from, uint32_t len, uint16_t v) {
    for (uint32_t i = 0; i < len; i++) {
        g_buf[from + i] = v;
    }
}

static uint32_t put_bits_lsb(uint8_t *bits, uint32_t n, uint32_t value, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        bits[n++] = (uint8_t)((value >> i) & 1u);
    }
    return n;
}

/* When does block RFB start after power-up?  Samples lost at a SAADC buffer
 * switch can only make it look early, so take the latest of two probes.
 * Returns 0 if the tag never showed up. */
static uint32_t probe_first_rise(void) {
    uint32_t first_rise = 0;
    int good = 0;
    for (int attempt = 0; attempt < 4 && good < 2; attempt++) {
        wait_ms(PCF_RESET_OFF_MS);
        rx_reset(NULL, 0, 0);
        rx_session_carrier(PCF_TX_PROBE_MS);
        if (g_rx.have_rise && g_rx.first_rise >= PCF_RX_FIRST_MIN) {
            if (g_rx.first_rise > first_rise) {
                first_rise = g_rx.first_rise;
            }
            good++;
        }
    }
    return first_rise;
}

uint8_t pcf7931_write_byte(uint8_t block, uint8_t byte_addr, uint8_t data,
                           const uint8_t pwd[PCF7931_PASSWORD_LEN], bool use_pwd,
                           bool debug, pcf7931_write_result_t *res) {
    memset(res, 0, sizeof(*res));
    if (block >= PCF7931_BLOCK_COUNT || byte_addr >= PCF7931_BLOCK_SIZE || (use_pwd && pwd == NULL)) {
        return STATUS_PAR_ERR;
    }

    /* 1. Locate the PMC after block RFB. */
    uint32_t first_rise = probe_first_rise();
    if (first_rise == 0) {
        return STATUS_LF_TAG_NO_FOUND;
    }
    res->first_rise_a = (uint16_t)first_rise;
    wait_ms(PCF_RESET_OFF_MS);

    /* 2. Bits: password indication, [password], mode, block, byte, data, parity. */
    uint8_t  bits[1 + 56 + 1 + 6 + 4 + 8 + 1];
    uint32_t n = 0;
    bits[n++] = use_pwd ? 1u : 0u;
    if (use_pwd) {
        for (uint32_t i = 0; i < PCF7931_PASSWORD_LEN; i++) {
            n = put_bits_lsb(bits, n, pwd[i], 8);
        }
    }
    uint32_t parity_from = n;
    bits[n++] = 0u;                                /* MODE 0 = bytewise */
    n = put_bits_lsb(bits, n, block, 6);
    n = put_bits_lsb(bits, n, byte_addr, 4);
    n = put_bits_lsb(bits, n, data, 8);
    uint8_t parity = 0;
    for (uint32_t i = parity_from; i < n; i++) {
        parity ^= bits[i];
    }
    bits[n++] = parity;                            /* even parity */

    /* 3. Render the field waveform up to the end of the frame; the carrier
     *    tail (EEPROM time, PMC, read-after-write block) is played without
     *    being stored. */
    uint32_t pulse  = first_rise - PCF_RX_RISE_LAG + PCF_BLOCK_T0 + PCF_TX_PULSE_AT;
    uint32_t frame0 = pulse + PCF_TX_FRAME_LEAD;
    uint32_t tx_end = frame0 + n * PCF_TX_FRAME;
    uint32_t len    = tx_end + 64u;
    uint32_t tail   = PCF_TX_RB_MAX + PCF_BLOCK_T0 + PCF_SAADC_BATCH;
    if (len > PCF_BUF_WORDS) {
        return STATUS_PAR_ERR;
    }
    res->pulse_at = (uint16_t)pulse;
    res->tx_end   = (uint16_t)tx_end;

    for (uint32_t attempt = 0; attempt < ARRAY_SIZE(PCF_TX_BIT_LENS) && !res->verified; attempt++) {
        if (attempt > 0) {
            wait_ms(PCF_RESET_OFF_MS);
        }
        seq_fill(0, len, PCF_PWM_ON);
        seq_fill(pulse, PCF_TX_PULSE_LEN, PCF_PWM_OFF);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = frame0 + i * PCF_TX_FRAME + (bits[i] ? PCF_TX_BIT1_AT : PCF_TX_BIT0_AT);
            seq_fill(at, PCF_TX_BIT_LENS[attempt], PCF_PWM_OFF);
        }

        /* 4. Program, listening for the read-after-write block.  In debug
         *    mode the envelope from shortly before the pulse on is kept in
         *    the unused part of the buffer. */
        if (debug) {
            g_raw_base = (uint8_t *)&g_buf[len];
            rx_reset(g_raw_base, sizeof(g_buf) - len * sizeof(uint16_t), pulse - PCF_TX_DEBUG_LEAD);
            res->raw_start = (uint16_t)(pulse - PCF_TX_DEBUG_LEAD);
        } else {
            rx_reset(NULL, 0, 0);
        }
        rx_session_sequence(g_buf, (uint16_t)len, tail);
        rx_finish_block();
        g_raw_len = debug ? g_rx.raw_n : 0;     /* the buffer now holds this write */
        res->first_rise_b = (uint16_t)(g_rx.have_rise ? g_rx.first_rise : 0u);

        res->rb_valid = false;
        uint32_t nslots = rx_slot_count();
        for (uint32_t k = 0; k < nslots; k++) {
            if (g_rx.slot_ok[k] && g_rx.slot_start[k] > tx_end + PCF_TX_RB_MIN) {
                res->rb_valid = true;
                memcpy(res->rb_block, g_rx.slot_data[k], PCF7931_BLOCK_SIZE);
                res->rb_offset = (uint16_t)(g_rx.slot_start[k] - tx_end);
                break;
            }
        }
        res->verified = res->rb_valid && res->rb_offset < PCF_TX_RB_MAX && res->rb_block[byte_addr] == data;
        NRF_LOG_INFO("pcf7931 write gap %u T0: rb=%u off=%u verified=%u",
                     PCF_TX_BIT_LENS[attempt], res->rb_valid, res->rb_offset, res->verified);
    }

    NRF_LOG_INFO("pcf7931 write blk%u[%u]=%02x: rise %u/%u",
                 block, byte_addr, data, res->first_rise_a, res->first_rise_b);
    return STATUS_LF_TAG_OK;
}

/* =======================================================================
 * DEBUG: raw envelope
 * ===================================================================== */
uint16_t pcf7931_capture_raw(uint8_t *out, uint16_t maxlen, uint16_t offset, uint8_t source) {
    if (source == PCF7931_RAW_CAPTURE && offset == 0) {
        wait_ms(PCF_RESET_OFF_MS);   /* start from a power-on reset */
        g_raw_base = (uint8_t *)g_buf;
        rx_reset(g_raw_base, sizeof(g_buf), 0);
        rx_session_carrier(1000u);
        g_raw_len = g_rx.raw_n;
    }
    if (g_raw_base == NULL || offset >= g_raw_len) {
        return 0;
    }
    uint32_t avail = g_raw_len - offset;
    uint16_t n = (maxlen < avail) ? maxlen : (uint16_t)avail;
    memcpy(out, &g_raw_base[offset], n);
    return n;
}
