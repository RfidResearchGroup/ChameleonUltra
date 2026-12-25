#!/usr/bin/env python3
"""Runs the firmware's real nus_data_response() against a fake SoftDevice notification queue.

The function and its timeouts are taken from ble_main.c at test time, so the firmware is what gets tested.
"""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

BLE_MAIN = Path(__file__).resolve().parents[3] / "firmware/application/src/ble_main.c"

HOST_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t ret_code_t;
typedef struct { volatile uint32_t time; uint8_t busy; } autotimer;

#define NRF_SUCCESS                   0
#define NRF_ERROR_NOT_FOUND           5
#define NRF_ERROR_INVALID_STATE       8
#define NRF_ERROR_RESOURCES           19
#define BLE_ERROR_INVALID_CONN_HANDLE 0x3002
#define MIN(a, b)                     ((a) < (b) ? (a) : (b))
#define NO_TIMEOUT_1MS(timer, count)  ((timer)->time <= (count))
#define APP_ERROR_CHECK(err)          assert((err) == NRF_SUCCESS)
#define NRF_LOG_INFO(...)
#define NRF_LOG_WARNING(...)
#define NRF_LOG_HEXDUMP_DEBUG(...)

#define NEVER      UINT32_MAX
#define WAKE_MS    10    // The firmware's 10 ms timer tick
#define WDT_MS     5000
#define RUNAWAY    1000000

static int m_nus;
static uint16_t m_conn_handle;
static uint16_t m_ble_nus_max_data_len;
static volatile bool g_is_ble_connected;

// One test case. The defaults set in run() describe a healthy link.
typedef struct {
    uint32_t length, mtu, queue_size, interval_ms, per_event;
    uint32_t notify_off_at, notify_on_at;       // Notifications are refused in between
    uint32_t link_down_at, disconnect_event_at; // The link can fail before its event arrives
    uint32_t stall_at;                          // The peer stops accepting packets
    uint32_t accept_max;                        // Bytes taken per call
} link_t;

static link_t m_link;
static autotimer m_timer;
static uint32_t m_now, m_last_feed, m_calls, m_queued, m_received_len;
static uint8_t m_received[8192];

autotimer *bsp_obtain_timer(uint32_t start) {
    assert(!m_timer.busy);
    m_timer = (autotimer){ .time = start, .busy = 1 };
    return &m_timer;
}
void bsp_set_timer(autotimer *timer, uint32_t start) { timer->time = start; }
void bsp_return_timer(autotimer *timer) { timer->busy = 0; }
void bsp_wdt_feed(void) { m_last_feed = m_now; }

// Sleep until the next tick. Connection events drain the queue meanwhile.
void nrf_pwr_mgmt_run(void) {
    m_now += WAKE_MS;
    m_timer.time += WAKE_MS;
    assert(m_now - m_last_feed < WDT_MS && "watchdog reset");
    if (m_now % m_link.interval_ms == 0 && m_now < m_link.stall_at) {
        m_queued -= MIN(m_queued, m_link.per_event);
    }
    if (m_now >= m_link.disconnect_event_at) {
        g_is_ble_connected = false;
    }
}

ret_code_t ble_nus_data_send(int *nus, uint8_t *data, uint16_t *length, uint16_t conn_handle) {
    (void)nus; (void)conn_handle;
    assert(++m_calls < RUNAWAY && "spins without sleeping");
    if (m_now >= m_link.link_down_at) return BLE_ERROR_INVALID_CONN_HANDLE;
    if (m_now >= m_link.notify_off_at && m_now < m_link.notify_on_at) return NRF_ERROR_INVALID_STATE;
    if (m_queued == m_link.queue_size) return NRF_ERROR_RESOURCES;
    assert(*length > 0 && *length <= m_link.mtu - 3);
    *length = MIN(*length, m_link.accept_max);
    memcpy(m_received + m_received_len, data, *length);
    m_received_len += *length;
    m_queued++;
    return NRF_SUCCESS;
}

#include "nus_data_response.inc"

// Send one response, check that the client got a clean prefix of it and return how many bytes that was.
static uint32_t run(link_t link) {
    static uint8_t data[4106]; // The largest frame
    for (uint32_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 31 + (i >> 8));

    if (!link.length) link.length = sizeof(data);
    if (!link.mtu) link.mtu = 247;
    if (!link.queue_size) link.queue_size = 10;
    if (!link.interval_ms) link.interval_ms = 30;
    if (!link.per_event) link.per_event = 4;
    if (!link.accept_max) link.accept_max = NEVER;
    if (!link.link_down_at) link.link_down_at = NEVER;
    if (!link.disconnect_event_at) link.disconnect_event_at = NEVER;
    if (!link.stall_at) link.stall_at = NEVER;
    m_link = link;
    m_now = m_last_feed = m_calls = m_queued = m_received_len = 0;
    m_ble_nus_max_data_len = link.mtu - 3;
    g_is_ble_connected = true;

    nus_data_response(data, link.length);

    assert(!m_timer.busy);
    assert(memcmp(data, m_received, m_received_len) == 0);
    return m_received_len;
}

int main(void) {
    const uint32_t queue_sizes[] = { 1, 2, 10, 20 }, mtus[] = { 23, 185, 247 };
    const uint32_t lengths[] = { 1, 10, 20, 21, 244, 245, 488, 4106 };
    for (int q = 0; q < 4; q++) {
        for (int m = 0; m < 3; m++) {
            for (int l = 0; l < 8; l++) {
                assert(run((link_t){ .queue_size = queue_sizes[q], .mtu = mtus[m], .length = lengths[l] }) == lengths[l]);
            }
        }
    }
    puts("complete and in order for every queue size, MTU and length");

    assert(run((link_t){ .accept_max = 100 }) == 4106);
    puts("partly accepted chunks");

    assert(run((link_t){ .mtu = 23, .queue_size = 1, .per_event = 1, .interval_ms = 100 }) == 4106);
    assert(m_now > 4 * WDT_MS);
    puts("slow transfer outlives the watchdog period");

    assert(run((link_t){ .notify_off_at = 0, .notify_on_at = NEVER }) == 0);
    assert(m_now < 1000);
    puts("notifications never enabled");

    uint32_t received = run((link_t){ .notify_off_at = 60, .notify_on_at = NEVER });
    assert(received > 0 && received < 4106 && m_now < 1000);
    puts("notifications disabled mid-transfer");

    assert(run((link_t){ .notify_off_at = 30, .notify_on_at = 330 }) == 4106);
    puts("refused during an MTU exchange, then resumed");

    received = run((link_t){ .disconnect_event_at = 60 });
    assert(received > 0 && received < 4106 && m_now == 60);
    received = run((link_t){ .link_down_at = 60, .disconnect_event_at = 70 });
    assert(received > 0 && received < 4106 && m_now == 60);
    puts("disconnected mid-transfer");

    assert(run((link_t){ .stall_at = 60, .disconnect_event_at = 6060 }) < 4106);
    assert(m_now == 6060);
    assert(run((link_t){ .stall_at = 60 }) < 4106);
    assert(m_now > 10000 && m_now < 11000);
    puts("peer stops accepting packets");
    return 0;
}
"""


class NusResponseTest(unittest.TestCase):
    def test_against_fake_softdevice_queue(self):
        source = BLE_MAIN.read_text()
        defines = re.findall(r"^#define NUS_\w+_TIMEOUT_MS\b.*$", source, re.MULTILINE)
        function = re.search(
            r"^void nus_data_response\(.*?^}\n", source, re.MULTILINE | re.DOTALL
        )
        assert function is not None

        with tempfile.TemporaryDirectory() as temp:
            build = Path(temp)
            (build / "nus_data_response.inc").write_text(
                "\n".join([*defines, function.group()])
            )
            (build / "test.c").write_text(HOST_TEST)
            subprocess.run(
                ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare"]
                + ["-Wno-type-limits", "-fsanitize=address,undefined"]
                + ["test.c", "-o", "test"],
                cwd=build,
                check=True,
            )
            result = subprocess.run(
                [build / "test"],
                check=False,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
