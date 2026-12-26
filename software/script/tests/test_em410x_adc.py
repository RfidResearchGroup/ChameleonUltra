#!/usr/bin/env python3
"""Check the EM410x ADC decoder on synthetic captures: every clock, weak and noisy signals, and what it must reject."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
LF_READER = ROOT / "firmware/application/src/rfid/reader/lf"

SOURCE = r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lf_em410x_adc.h"

#define N EM410X_ADC_CAPTURE_SAMPLES
static uint8_t cap[N + 256];
static uint64_t seed = 1;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed >> 16; }
static double noise(void) { double s = 0; for (int i = 0; i < 6; i++) s += (rnd() & 0xFFFF) / 65536.0 - 0.5; return s * 1.414; }

static uint64_t frame_of(const uint8_t *id) {
    uint64_t f = 0x1FF; int col = 0;
    for (int i = 0; i < 10; i++) {
        int n = i % 2 ? id[i / 2] & 15 : id[i / 2] >> 4;
        f = f << 5 | n << 1 | (__builtin_popcount(n) & 1); col ^= n;
    }
    return f << 5 | col << 1;
}
typedef struct { int clock; double depth, noise, rc, droop, offset; int start; } channel;
static bool chip(const uint64_t *f, int words, int clock, unsigned t) {
    unsigned bit = t / clock % (64 * words);
    bool b = f[bit / 64] >> (63 - bit % 64) & 1;
    return b ^ (t / (clock / 2) & 1);   /* 1 = high then low */
}
/* Envelope with a slow edge (rc) and an AC coupling that lets the level sag (droop) */
static void make(const uint64_t *f, int words, channel c, unsigned phase, size_t count) {
    double env = 0, base = 0;
    for (int i = -600; i < (int)count; i++) {
        double x = chip(f, words, c.clock, phase + 600 + i) ? 1 : -1;
        env += (x - env) / c.rc; base += (env - base) / c.droop;
        if (i < 0) continue;
        double v = i < c.start ? 255 : c.offset + (env - base) * c.depth / 2 + noise() * c.noise + 60 * exp(-(i - c.start) / 40.0);
        cap[i] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)lrint(v);
    }
}
static int decode(size_t count, uint8_t *id, uint8_t *clock) { *clock = 0; return em410x_adc_decode(cap, count, id, clock); }

int main(void) {
    uint8_t id[5], out[5], clk;
    const uint8_t special[][5] = {{0}, {255,255,255,255,255}, {0x55,0x55,0x55,0x55,0x55}, {0xAA,0xAA,0xAA,0xAA,0xAA},
        {0x10,0x20,0x30,0x40,0x50}, {0,0,0,0,1}, {0x80,0,0,0,0}, {0xF0,0xF0,0xF0,0xF0,0xF0}};
    const int clocks[] = {64, 32, 16};
    /* 1. a normal signal must read at every clock and phase */
    int total = 0;
    for (int c = 0; c < 3; c++) for (int s = 0; s < 8; s++) for (int p = 0; p < 40; p++) {
        channel ch = {clocks[c], 50, 2, clocks[c] / 16.0, 200, 130, 87};
        uint64_t f = frame_of(special[s]);
        make(&f, 1, ch, rnd() % (64 * clocks[c]), N);
        int r = decode(N, out, &clk);
        if (r != EM410X_ADC_OK || memcmp(out, special[s], 5) || clk != clocks[c]) {
            printf("clean: clock %d tag %d phase %d result %d\n", clocks[c], s, p, r); return 1; }
        total++;
    }
    printf("clean signal: %d/%d\n", total, total);
    /* 2. weak and noisy: may fail, must never lie. Weak includes the asymmetric droop that fools a half-bit shift. */
    for (int level = 0; level < 5; level++) {
        const double depth[] = {20, 10, 6, 4, 2}, nz[] = {3, 5, 6, 8, 10};
        int ok = 0, wrong = 0, n = 3000;
        for (int k = 0; k < n; k++) {
            for (int i = 0; i < 5; i++) id[i] = rnd();
            channel ch = {clocks[k % 3], depth[level], nz[level], 1 + rnd() % (clocks[k % 3] / 5), 20 + rnd() % 400, 60 + rnd() % 150, rnd() % 100};
            uint64_t f = frame_of(id);
            make(&f, 1, ch, rnd() % 4096, N);
            if (decode(N, out, &clk) == EM410X_ADC_OK) { if (memcmp(out, id, 5)) wrong++; else ok++; }
        }
        printf("depth %4.0f noise %3.0f: read %d%%, wrong %d\n", depth[level], nz[level], ok * 100 / n, wrong);
        assert(wrong == 0);
    }
    /* 3. nothing on the antenna */
    for (int k = 0; k < 500; k++) {
        for (int i = 0; i < N; i++) { double v = i < 87 ? 255 : 130 + noise() * (k % 8); cap[i] = v > 255 ? 255 : v < 0 ? 0 : v; }
        int r = decode(N, out, &clk);
        assert(k % 8 <= 3 ? r == EM410X_ADC_NO_SIGNAL : r != EM410X_ADC_OK);
    }
    memset(cap, 255, N); assert(decode(N, out, &clk) == EM410X_ADC_NO_SIGNAL);
    memset(cap, 0, N);   assert(decode(N, out, &clk) == EM410X_ADC_NO_SIGNAL);
    puts("no tag, saturated, dead: no signal");
    /* 4. short captures: no read past the end (ASan), no wrong ID */
    for (int i = 0; i < 5; i++) id[i] = 0x41 + i * 17;
    uint64_t f = frame_of(id);
    channel good = {64, 50, 1, 4, 200, 130, 87};
    make(&f, 1, good, 1234, N);
    for (size_t n = 0; n < N; n += 7) {
        uint8_t *exact = malloc(n + 1); memcpy(exact, cap, n);
        int r = em410x_adc_decode(exact, n, out, &clk);
        assert(r != EM410X_ADC_OK || !memcmp(out, id, 5)); free(exact);
    }
    /* 5. lost samples and a tag swapped halfway */
    int accepted = 0;
    for (int k = 0; k < 3000; k++) {
        uint8_t id2[5]; for (int i = 0; i < 5; i++) { id[i] = rnd(); id2[i] = rnd(); }
        f = frame_of(id); uint64_t f2 = frame_of(id2);
        int at = 400 + rnd() % 8000, r;
        if (k % 2) {
            unsigned ph = rnd() % 4096; uint8_t keep[N];
            make(&f2, 1, good, ph, N); memcpy(keep, cap, N); make(&f, 1, good, ph, N); memcpy(cap + at, keep + at, N - at);
        } else {
            int gap = 1 + rnd() % 200; make(&f, 1, good, rnd() % 4096, N + 200); memmove(cap + at, cap + at + gap, N - at);
        }
        r = decode(N, out, &clk);
        if (r == EM410X_ADC_OK) { accepted++; assert(!memcmp(out, id, 5) || (k % 2 && !memcmp(out, id2, 5))); }
    }
    printf("gaps and swapped tags: accepted %d of 3000, all correct\n", accepted);
    /* 6. other tags: Electra (128 bits, starts like EM4100), random 64/96/128-bit frames, FSK, PSK */
    int false_reads = 0, tried = 0;
    for (int k = 0; k < 6000; k++) {
        uint64_t g[2] = {(uint64_t)rnd() << 32 ^ rnd(), (uint64_t)rnd() << 32 ^ rnd()};
        for (int i = 0; i < 5; i++) id[i] = rnd();
        good.clock = clocks[rnd() % 3]; good.rc = good.clock / 16.0;
        if (k % 4 == 0) { g[0] = frame_of(id); make(g, 2, good, rnd() % 8192, N); }
        else if (k % 4 == 1) make(g, 1, good, rnd() % 8192, N);
        else if (k % 4 == 2) make(g, 2, good, rnd() % 8192, N);
        else {
            int fsk = rnd() & 1, clock = fsk ? 50 : 32; double ph = 0;
            for (int i = 0; i < N; i++) {
                int bit = g[0] >> (63 - i / clock % 64) & 1;
                if (fsk) ph += 6.2831853 / (bit ? 10 : 8); else ph = 3.1415927 * (i % 2 + bit);
                double v = i < 87 ? 255 : 130 + 25 * cos(ph) + noise(); cap[i] = v;
            }
        }
        tried++; if (decode(N, out, &clk) == EM410X_ADC_OK) false_reads++;
    }
    printf("other tags: %d false reads of %d\n", false_reads, tried);
    assert(false_reads == 0);
    return 0;
}
"""


class TestEm410xAdc(unittest.TestCase):
    def test_firmware_decoder(self):
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "test.c"
            binary = Path(folder) / "test"
            source.write_text(SOURCE)
            command = [
                os.environ.get("CC", "gcc"),
                "-std=gnu11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-sign-compare",
                "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all",
                f"-I{LF_READER}",
                str(source),
                str(LF_READER / "lf_em410x_adc.c"),
                "-lm",
                "-o",
                str(binary),
            ]
            subprocess.run(command, check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
