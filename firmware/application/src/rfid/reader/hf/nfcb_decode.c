/* BPSK recovery from the RC522's signed four-bit I/Q test ADC at 1 MSample/s.
 * The 847.5 kHz subcarrier aliases to 152.5 kHz. No native Type-B decoder is
 * used. From SecLabz/ChameleonUnleashed, without the live decode path.
 */
#include "hf_iq.h"
#include "nfcb_decode.h"

uint16_t nfcb_crc_b(const uint8_t *bytes, size_t size) {
    uint16_t crc = 0xffff;
    while (size--) {
        crc ^= *bytes++;
        for (unsigned i = 0; i < 8; i++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
    }
    return ~crc;
}

static unsigned etu_sample(unsigned etu) {
    return (etu * 12800u + 678u) / 1356u;
}

/* The 1 MSample/s alias completes 61 subcarrier cycles every 400 samples. */
#define SUBCARRIER_PERIOD 400u
#define SUBCARRIER_STEP 61u
#define SUBCARRIER_QUARTER 100u
/* Fixed-point mixer: Q10 DC-removed ADC samples times Q14 cosine, emitted at
 * the 1/16 integral scale shared with the float candidate checks. */
#define MEAN_SHIFT 10
#define COSINE_SHIFT 14
#define MIX_SHIFT (MEAN_SHIFT + COSINE_SHIFT - 4)

static int16_t cosine[SUBCARRIER_PERIOD];
/* Frontend ADC orientation is stable across exchanges; learn it from CRC-B. */
static bool conjugate_first;

static void build_cosine(void) {
    if (cosine[0]) return;
    /* cos/sin(2*pi/400); one recurrence pass avoids libm and a constant table. */
    const float dc = 0.9998766325f, ds = 0.0157073173f;
    float c = 1, s = 0;
    for (unsigned k = 0; k < SUBCARRIER_PERIOD; k++) {
        cosine[k] = (int16_t)(c * (1 << COSINE_SHIFT) + (c < 0 ? -0.5f : 0.5f));
        float next = c * dc - s * ds;
        s = s * dc + c * ds;
        c = next;
    }
}

static int32_t mean_q10(int32_t sum, size_t count) {
    int32_t half = (int32_t)count / 2;
    return (sum * (1 << MEAN_SHIFT) + (sum < 0 ? -half : half)) / (int32_t)count;
}

static float project(unsigned begin, unsigned end, float ri, float rq) {
    return hf_iq_difference(hf_iq_integral_i, begin, end) * ri +
           hf_iq_difference(hf_iq_integral_q, begin, end) * rq;
}

/* Longest pause before a character: PICC EGT is 0..19 us (about 2 ETU). */
#define MAX_GAP_SAMPLES 21u

/* Find the falling edge of the next start bit at or after 'from'. */
static bool next_start(unsigned from, unsigned avail, float ri, float rq, unsigned *start) {
    unsigned width = etu_sample(1), half = width / 2;
    unsigned first = from - half - 1, last = from - half + MAX_GAP_SAMPLES;
    for (unsigned x = first; x <= last && x + width <= avail; x++) {
        if (project(x, x + width, ri, rq) <= 0) {
            *start = x + half;
            return true;
        }
    }
    return false;
}

/* Parse characters and EOF after the SOF at 'pos'. 'track' resyncs on each
 * start bit, otherwise characters are exactly 10 ETU apart. */
static bool parse_frame(unsigned pos, unsigned avail, size_t expected, float ri, float rq,
        bool track, uint8_t *out) {
    unsigned start = 0;
    for (unsigned b = 0; b <= expected; b++) {
        unsigned base = pos, etu = 12 + b * 10;
        if (track) {
            unsigned from = b ? start + etu_sample(10) : pos + etu_sample(12);
            if (!next_start(from, avail, ri, rq, &start)) return false;
            base = start;
            etu = 0;
        }
        if (base + etu_sample(etu + 10) > avail) return false;
        if (b == expected) {
            for (unsigned bit = 0; bit < 10; bit++)
                if (project(base + etu_sample(etu + bit), base + etu_sample(etu + bit + 1),
                            ri, rq) >= 0)
                    return false;
            break;
        }
        if (project(base + etu_sample(etu), base + etu_sample(etu + 1), ri, rq) > 0 ||
                project(base + etu_sample(etu + 9), base + etu_sample(etu + 10), ri, rq) <= 0)
            return false;
        uint8_t byte = 0;
        for (unsigned bit = 0; bit < 8; bit++)
            if (project(base + etu_sample(etu + bit + 1), base + etu_sample(etu + bit + 2),
                        ri, rq) > 0)
                byte |= 1u << bit;
        out[b] = byte;
    }
    return true;
}

static bool crc_matches(const uint8_t *out, size_t expected) {
    uint16_t crc = nfcb_crc_b(out, expected - 2);
    return out[expected - 2] == (uint8_t)crc && out[expected - 1] == (uint8_t)(crc >> 8);
}

/* Match the SOF at 'pos' and decode the frame behind it. */
static bool try_frame(unsigned pos, unsigned avail, size_t expected, uint8_t *out,
        bool *crc_error) {
    unsigned low_end = etu_sample(10), high_end = etu_sample(12);
    /* Reject mismatched SOF phases before float normalization. ADC/window
     * bounds keep the dot product in int32_t; leave rounding margin at zero. */
    int16_t low_i = (uint16_t)(hf_iq_integral_i[pos + low_end] - hf_iq_integral_i[pos]);
    int16_t low_q = (uint16_t)(hf_iq_integral_q[pos + low_end] - hf_iq_integral_q[pos]);
    int16_t high_i = (uint16_t)(hf_iq_integral_i[pos + high_end] - hf_iq_integral_i[pos + low_end]);
    int16_t high_q = (uint16_t)(hf_iq_integral_q[pos + high_end] - hf_iq_integral_q[pos + low_end]);
    if ((int32_t)low_i * high_i + (int32_t)low_q * high_q > 1024) return false;
    float low_scale = 1.0f / low_end;
    float high_scale = 1.0f / (high_end - low_end);
    float li = hf_iq_difference(hf_iq_integral_i, pos, pos + low_end) * low_scale;
    float lq = hf_iq_difference(hf_iq_integral_q, pos, pos + low_end) * low_scale;
    float hi = hf_iq_difference(hf_iq_integral_i, pos + low_end, pos + high_end) * high_scale;
    float hq = hf_iq_difference(hf_iq_integral_q, pos + low_end, pos + high_end) * high_scale;
    float ll = li * li + lq * lq, hh = hi * hi + hq * hq;
    if (ll < 0.01f || hh < 0.01f || li * hi + lq * hq >= 0 ||
            hh < ll * 0.04f || ll < hh * 0.04f)
        return false;
    float ri = hi - li, rq = hq - lq;
    for (unsigned track = 0; track < 2; track++) {
        if (!parse_frame(pos, avail, expected, ri, rq, track, out)) continue;
        if (crc_matches(out, expected)) return true;
        if (crc_error) *crc_error = true;
    }
    return false;
}

static bool decode_iq(const uint8_t *samples, size_t count, size_t expected, uint8_t *out,
        unsigned *offset, bool conjugate, int32_t mean_i, int32_t mean_q, bool *crc_error) {
    if (!samples || !out || !offset || count > 8192 ||
            (expected != 3 && expected != 6 && expected != 10 && expected != 14))
        return false;
    unsigned total = etu_sample(12 + expected * 10 + 10);
    unsigned longest = total + (expected + 1) * MAX_GAP_SAMPLES;
    if (count < total)
        return false;
    hf_iq_prepare();
    build_cosine();
    /* Reversing the oscillator conjugates the recovered Q axis: sin(x) is
     * cos(x - pi/2), and -sin(x) is cos(x + pi/2). */
    unsigned phase = 0, sine_offset = conjugate ? SUBCARRIER_QUARTER : 3 * SUBCARRIER_QUARTER;
    hf_iq_integral_i[0] = hf_iq_integral_q[0] = 0;
    unsigned pos = 0;
    for (size_t n = 0; n < count; n++) {
        unsigned sample = samples[n];
        int32_t i = ((int8_t)sample >> 4) * (1 << MEAN_SHIFT) - mean_i;
        int32_t q = ((int)((sample & 15u) ^ 8u) - 8) * (1 << MEAN_SHIFT) - mean_q;
        unsigned sine = phase + sine_offset;
        if (sine >= SUBCARRIER_PERIOD) sine -= SUBCARRIER_PERIOD;
        int32_t c = cosine[phase], s = cosine[sine];
        const int32_t round = 1 << (MIX_SHIFT - 1);
        hf_iq_integral_i[n + 1] = (uint16_t)(hf_iq_integral_i[n] + ((i * c + q * s + round) >> MIX_SHIFT));
        hf_iq_integral_q[n + 1] = (uint16_t)(hf_iq_integral_q[n] + ((q * c - i * s + round) >> MIX_SHIFT));
        phase += SUBCARRIER_STEP;
        if (phase >= SUBCARRIER_PERIOD) phase -= SUBCARRIER_PERIOD;
        for (; pos + longest <= n + 1; pos++) {
            if (try_frame(pos, n + 1, expected, out, crc_error)) {
                *offset = pos;
                return true;
            }
        }
    }
    /* Frames near the end of the capture. */
    for (; pos + total <= count; pos++) {
        if (try_frame(pos, count, expected, out, crc_error)) {
            *offset = pos;
            return true;
        }
    }
    return false;
}

bool nfcb_decode_iq(const uint8_t *samples, size_t count, size_t expected,
                    uint8_t *out, unsigned *offset) {
    return nfcb_decode_iq_checked(samples, count, expected, out, offset, NULL);
}

bool nfcb_decode_iq_checked(const uint8_t *samples, size_t count, size_t expected,
        uint8_t *out, unsigned *offset, bool *crc_error) {
    if (!samples || !count || count > 8192) return false;
    int32_t sum_i = 0, sum_q = 0;
    for (size_t n = 0; n < count; n++) {
        unsigned sample = samples[n];
        sum_i += (int8_t)sample >> 4;
        sum_q += (int)((sample & 15u) ^ 8u) - 8;
    }
    int32_t mean_i = mean_q10(sum_i, count), mean_q = mean_q10(sum_q, count);
    if (decode_iq(samples, count, expected, out, offset, conjugate_first, mean_i, mean_q,
                  crc_error))
        return true;
    if (!decode_iq(samples, count, expected, out, offset, !conjugate_first, mean_i, mean_q,
                   crc_error))
        return false;
    conjugate_first = !conjugate_first;
    return true;
}
