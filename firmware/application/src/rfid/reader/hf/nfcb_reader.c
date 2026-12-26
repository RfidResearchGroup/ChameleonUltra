/*
 * ISO14443-B reader (REQB/WUPB -> ATQB), ported from SecLabz/ChameleonUnleashed
 * (firmware/application/src/rfid/reader/hf/{rc522_raw.c,hf_radio.c,nfcb_reader.c}).
 *
 * The RC522-class frontend has no usable native Type-B receiver on this
 * hardware, so the TX side bit-bangs ASK10% by toggling CWGsCfgReg at exact
 * ETU boundaries (DWT cycle counter, IRQs off), and the RX side captures the
 * chip's internal 4-bit signed I/Q test ADC (TestADCReg) at 1 MSample/s via
 * raw SPIM DMA, then nfcb_decode.c recovers the BPSK-on-847.5kHz-subcarrier
 * reply in software (the 1 MSa/s sample rate deliberately aliases the
 * subcarrier down to 152.5 kHz).
 *
 * Not ported: ST25TB write/tearoff/repair, NFC-V, DMA-accelerated TX.
 * Each exchange runs in a SoftDevice radio timeslot (BLE coexistence).
 */
#include "nfcb_reader.h"
#include "nfcb_decode.h"
#include "nfcb_tx.h"
#include "hf_iq.h"
#include "rc522.h"
#include "rfid_main.h"
#include "hw_connect.h"
#include "bsp_delay.h"
#include "app_status.h"
#include "nrf.h"
#include "nrf_gpio.h"
#include "timeslot.h"
#include <string.h>
#define NRF_LOG_MODULE_NAME nfcb
#include "nrf_log.h"
NRF_LOG_MODULE_REGISTER();

#define NFCB_ATQB_BYTES 14u
/* ChameleonUnleashed captures 8192 samples (8.2ms) for an ATQB; this is cut
 * to 2048 (~2ms) -- about 0.5ms of search margin past the ATQB response's
 * own ~1.5ms turnaround. Widen if real hardware needs more slack. */
#define NFCB_ATQB_IQ_SAMPLES 2048u
/* st25tb_reader.c's GET_UID exchange (ST25TB_UID_IQ_SAMPLES) needs a longer
 * capture than a plain ATQB scan and rides the same buffers below -- size
 * them off the larger of the two, not just NFCB_ATQB_IQ_SAMPLES, or a UID
 * read overruns this file's static arrays. */
#define NFCB_IQ_BUFFER_SAMPLES 3072u
_Static_assert(NFCB_IQ_BUFFER_SAMPLES >= NFCB_ATQB_IQ_SAMPLES,
               "NFCB_IQ_BUFFER_SAMPLES must cover every nfcb_pcd_exchange() caller");
/* Static RAM cost of the three buffers below at this size: ~16KB
 * (samples + 2x uint16_t integral arrays, roughly NFCB_IQ_BUFFER_SAMPLES*5). */
#define CPU_CYCLES_PER_US 64u
#define SPI_TIMEOUT_CYCLES 64000u
#define READER_RESET_TIMEOUT_CYCLES 640000u
#define NFCB_DMA_TIMEOUT_CYCLES 640000u
/* Each ETU spans 128 carrier cycles at 13.56 MHz; the CPU runs at 64 MHz. */
#define ETU_CYCLES_NUMERATOR 819200u
#define ETU_CYCLES_DENOMINATOR 1356u
#define TX_START_MARGIN_CYCLES 640u
#define FRONTEND_SETTLE_US 1000u
#define NFCB_FIELD_SETTLE_MS 5u
#define SEND_SETTLE_US 200u

enum {
    RC522_SPI_ADDRESS_MASK = 0x7e,
    RC522_SPI_READ = 0x80,
    RC522_POWER_DOWN = 0x10,
    RC522_CLEAR_IRQ_FLAGS = 0x7f,
    RC522_FLUSH_FIFO = 0x80,
    RC522_FIELD_OFF = 0x80,
    RC522_FIELD_ON = 0x83,
    RC522_TX_TYPE_B = 3,
    RC522_TX_CONSTANT_CARRIER = 0x30,
    RC522_CARRIER_LEVEL = 32u,
    RC522_ASK_SHALLOW = 16u,
    RC522_ASK_DEEP = 8u,
    SOFTWARE_RX_MODE = 0x14,
    SOFTWARE_RX_SELECT = 0x84,
    SOFTWARE_RX_THRESHOLD = 0x84,
    SOFTWARE_DEMOD = 0x4d,
    SOFTWARE_RF_GAIN = 0x48,
    SOFTWARE_N_CONDUCTANCE = 0x88,
    NFC_A_TX_AUTO = 0x40,
    NFC_A_MODE = 0x3d,
};

static uint8_t nfcb_samples[NFCB_IQ_BUFFER_SAMPLES + 1u];
static uint16_t nfcb_integral_i[NFCB_IQ_BUFFER_SAMPLES + 1u];
static uint16_t nfcb_integral_q[NFCB_IQ_BUFFER_SAMPLES + 1u];

static uint8_t dma_address;
static bool spi_ok;
extern bool g_is_reader_antenna_on;

uint16_t *hf_iq_integral_i;
uint16_t *hf_iq_integral_q;

uint8_t *hf_iq_prepare(void) {
    hf_iq_integral_i = nfcb_integral_i;
    hf_iq_integral_q = nfcb_integral_q;
    return nfcb_samples;
}

static void delay_us(uint32_t us) {
    uint32_t start = DWT->CYCCNT;
    while (DWT->CYCCNT - start < us * CPU_CYCLES_PER_US) {
    }
}

static uint8_t spi_transfer(uint8_t value) {
    if (!spi_ok) return 0;
    NRF_SPI0->EVENTS_READY = 0;
    NRF_SPI0->TXD = value;
    uint32_t start = DWT->CYCCNT;
    while (!NRF_SPI0->EVENTS_READY) {
        if (DWT->CYCCNT - start > SPI_TIMEOUT_CYCLES) {
            spi_ok = false;
            return 0;
        }
    }
    uint8_t rx = NRF_SPI0->RXD;
    /* rc522.c expects READY cleared. */
    NRF_SPI0->EVENTS_READY = 0;
    return rx;
}

static void write_register(uint8_t reg, uint8_t value) {
    nrf_gpio_pin_clear(HF_SPI_SELECT);
    spi_transfer((reg << 1) & RC522_SPI_ADDRESS_MASK);
    spi_transfer(value);
    nrf_gpio_pin_set(HF_SPI_SELECT);
}

static uint8_t read_register(uint8_t reg) {
    nrf_gpio_pin_clear(HF_SPI_SELECT);
    spi_transfer((reg << 1) | RC522_SPI_READ);
    uint8_t value = spi_transfer(0);
    nrf_gpio_pin_set(HF_SPI_SELECT);
    return value;
}

static void wait_reset(void) {
    uint32_t start = DWT->CYCCNT;
    while (read_register(CommandReg) & RC522_POWER_DOWN) {
        if (!spi_ok || DWT->CYCCNT - start > READER_RESET_TIMEOUT_CYCLES) { spi_ok = false; return; }
    }
}

static void start_dma(unsigned count) {
    if (!spi_ok || !count || count > UINT16_MAX - 1u) {
        spi_ok = false;
        return;
    }
    NRF_SPI0->ENABLE = 0;
    NRF_SPIM0->PSEL.SCK = HF_SPI_SCK;
    NRF_SPIM0->PSEL.MOSI = HF_SPI_MOSI;
    NRF_SPIM0->PSEL.MISO = HF_SPI_MISO;
    NRF_SPIM0->CONFIG = 0;
    NRF_SPIM0->FREQUENCY = SPIM_FREQUENCY_FREQUENCY_M8;
    NRF_SPIM0->TXD.PTR = (uint32_t)&dma_address;
    NRF_SPIM0->TXD.MAXCNT = 1;
    NRF_SPIM0->ORC = dma_address;
    NRF_SPIM0->RXD.PTR = (uint32_t)nfcb_samples;
    /* Discard the RX byte clocked while sending the register address. */
    NRF_SPIM0->RXD.MAXCNT = count + 1;
    NRF_SPIM0->EVENTS_END = 0;
    NRF_SPIM0->ENABLE = SPIM_ENABLE_ENABLE_Enabled;
    nrf_gpio_pin_clear(HF_SPI_SELECT);
    NRF_SPIM0->EVENTS_STOPPED = 0;
    NRF_SPIM0->TASKS_START = 1;
}

static uint32_t dma_started_at;

static void end_dma(void) {
    while (!NRF_SPIM0->EVENTS_END) {
        if (DWT->CYCCNT - dma_started_at > NFCB_DMA_TIMEOUT_CYCLES) {
            spi_ok = false;
            break;
        }
    }
    NRF_SPIM0->TASKS_STOP = 1;
    uint32_t start = DWT->CYCCNT;
    while (!NRF_SPIM0->EVENTS_STOPPED && DWT->CYCCNT - start < SPI_TIMEOUT_CYCLES) {}
    if (!NRF_SPIM0->EVENTS_STOPPED) {
        /* Do not hand the SPI alias or DMA banks to another driver. */
        NVIC_SystemReset();
    }
    nrf_gpio_pin_set(HF_SPI_SELECT);
    NRF_SPIM0->ENABLE = 0;
    NRF_SPI0->ENABLE = SPI_ENABLE_ENABLE_Enabled;
}

static void sample_dma(unsigned count) {
    dma_started_at = DWT->CYCCNT;
    start_dma(count);
    end_dma();
}

static void symbol(uint32_t start, unsigned etu, uint8_t value) {
    uint32_t target = start + (etu * ETU_CYCLES_NUMERATOR) / ETU_CYCLES_DENOMINATOR;
    while ((int32_t)(DWT->CYCCNT - target) < 0) {
    }
    write_register(CWGsCfgReg, value);
}

/* ASK10% TX by directly toggling the carrier conductance register at exact
 * ETU boundaries -- bypasses the chip's own Miller/Manchester encoder, which
 * only knows Type A framing. IRQs off for the frame; call from a timeslot. */
static uint8_t tx_low = RC522_ASK_SHALLOW;

void nfcb_depth(bool deeper) {
    tx_low = deeper ? RC522_ASK_DEEP : RC522_ASK_SHALLOW;
}

static void nfcb_tx(const uint8_t *data, size_t n) {
    write_register(TxSelReg, RC522_TX_CONSTANT_CARRIER);
    write_register(CWGsCfgReg, RC522_CARRIER_LEVEL);
    uint32_t mask = __get_PRIMASK();
    __disable_irq();
    uint32_t start = DWT->CYCCNT + TX_START_MARGIN_CYCLES;
    symbol(start, 0, tx_low);
    symbol(start, NFCB_TX_SOF_LOW_SYMBOLS, RC522_CARRIER_LEVEL);
    unsigned etu = NFCB_TX_SOF_SYMBOLS;
    for (size_t i = 0; i < n; i++) {
        symbol(start, etu++, tx_low);
        for (unsigned b = 0; b < 8; b++)
            symbol(start, etu++, data[i] & (1u << b) ? RC522_CARRIER_LEVEL : tx_low);
        symbol(start, etu++, RC522_CARRIER_LEVEL);
    }
    symbol(start, etu, tx_low);
    symbol(start, etu + NFCB_TX_EOF_LOW_SYMBOLS, RC522_CARRIER_LEVEL);
    __set_PRIMASK(mask);
}

static void prepare_receive(void) {
    write_register(CommandReg, PCD_IDLE);
    write_register(ComIrqReg, RC522_CLEAR_IRQ_FLAGS);
    write_register(FIFOLevelReg, RC522_FLUSH_FIFO);
    write_register(CommandReg, PCD_RECEIVE);
}

#if NFCB_DEBUG
#define NFCB_PROBE_SAMPLES 2048u

static void probe_stats(const char *name) {
    const uint8_t *rx = nfcb_samples + 1;
    int imin = 7, imax = -8, qmin = 7, qmax = -8;
    int32_t si = 0, sq = 0;
    for (unsigned n = 0; n < NFCB_PROBE_SAMPLES; n++) {
        unsigned sample = rx[n];
        int i = (int8_t)sample >> 4;
        int q = (int)((sample & 15u) ^ 8u) - 8;
        si += i;
        sq += q;
        if (i < imin) imin = i;
        if (i > imax) imax = i;
        if (q < qmin) qmin = q;
        if (q > qmax) qmax = q;
    }
    /* NRF_LOG takes at most 6 arguments. */
    NFCB_LOG("14b: probe %s i=%d..%d m10=%d", name, imin, imax,
             (int)(si * 10 / (int)NFCB_PROBE_SAMPLES));
    NFCB_LOG("14b: probe %s q=%d..%d m10=%d", name, qmin, qmax,
             (int)(sq * 10 / (int)NFCB_PROBE_SAMPLES));
}

static void probe_capture(const char *name) {
    prepare_receive();
    delay_us(FRONTEND_SETTLE_US);
    sample_dma(NFCB_PROBE_SAMPLES);
    if (spi_ok) probe_stats(name);
}

/* Receiver sanity check: ADC levels with the carrier on, weaker, and off. If
 * they do not move, the I/Q readout is not seeing the antenna at all. */
static void nfcb_probe(void) {
    NFCB_LOG("14b: regs ver=0x%02x txctl=0x%02x rfcfg=0x%02x cwgs=0x%02x demod=0x%02x rxsel=0x%02x",
             read_register(VersionReg), read_register(TxControlReg), read_register(RFCfgReg),
             read_register(CWGsCfgReg), read_register(DemodReg), read_register(RxSelReg));
    probe_capture("cw32");
    write_register(CWGsCfgReg, 8);
    probe_capture("cw8");
    write_register(CWGsCfgReg, RC522_CARRIER_LEVEL);
    write_register(TxControlReg, RC522_FIELD_OFF);
    probe_capture("off");
    write_register(TxControlReg, RC522_FIELD_ON);
    bsp_delay_ms(NFCB_FIELD_SETTLE_MS);
}
#endif

bool nfcb_open(void) {
    NFCB_LOG("14b: open");
    nfcb_depth(false);
    pcd_14a_reader_antenna_off();
    pcd_14a_reader_uninit();
    dma_address = ((TestADCReg << 1) & RC522_SPI_ADDRESS_MASK) | RC522_SPI_READ;
    NRF_SPIM0->ENABLE = 0;
    NRF_SPI0->ENABLE = 0;
    NRF_SPI0->PSELSCK = HF_SPI_SCK;
    NRF_SPI0->PSELMOSI = HF_SPI_MOSI;
    NRF_SPI0->PSELMISO = HF_SPI_MISO;
    nrf_gpio_cfg_output(HF_SPI_SELECT);
    nrf_gpio_pin_set(HF_SPI_SELECT);
    nrf_gpio_cfg_output(HF_SPI_SCK);
    nrf_gpio_pin_clear(HF_SPI_SCK);
    nrf_gpio_cfg_output(HF_SPI_MOSI);
    nrf_gpio_cfg_input(HF_SPI_MISO, NRF_GPIO_PIN_NOPULL);
    NRF_SPI0->FREQUENCY = SPI_FREQUENCY_FREQUENCY_M8;
    NRF_SPI0->CONFIG = 0;
    NRF_SPI0->ENABLE = SPI_ENABLE_ENABLE_Enabled;
    spi_ok = true;
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    write_register(CommandReg, PCD_RESET);
    wait_reset();
    write_register(TxModeReg, RC522_TX_TYPE_B);
    write_register(RxModeReg, SOFTWARE_RX_MODE);
    write_register(TxAutoReg, 0);
    write_register(TxSelReg, RC522_TX_CONSTANT_CARRIER);
    write_register(RxSelReg, SOFTWARE_RX_SELECT);
    write_register(RxThresholdReg, SOFTWARE_RX_THRESHOLD);
    write_register(DemodReg, SOFTWARE_DEMOD);
    write_register(RFCfgReg, SOFTWARE_RF_GAIN);
    write_register(GsNReg, SOFTWARE_N_CONDUCTANCE);
    write_register(CWGsCfgReg, RC522_CARRIER_LEVEL);
    write_register(ModGsCfgReg, RC522_ASK_SHALLOW);
    write_register(TxControlReg, RC522_FIELD_ON);
    g_is_reader_antenna_on = true;
    bsp_delay_ms(NFCB_FIELD_SETTLE_MS);
#if NFCB_DEBUG
    if (spi_ok) nfcb_probe();
#endif
    NFCB_LOG("14b: open done spi_ok=%d", spi_ok);
    return spi_ok;
}

bool nfcb_spi_ok(void) {
    return spi_ok;
}

void nfcb_close(void) {
    bool needed_recovery = !spi_ok;
    NFCB_LOG("14b: close needed_recovery=%d", needed_recovery);
    if (!spi_ok) {
        /* Lost SPI sync mid-capture: power-cycle the reader IC and let the
         * reinit below re-prove the bus. spi_ok is re-armed here so that
         * proof is real -- the writes/wait_reset() that follow set it back
         * to false themselves if the chip still isn't answering. */
        nrf_gpio_pin_clear(READER_POWER);
        bsp_delay_ms(10);
        nrf_gpio_pin_set(READER_POWER);
        bsp_delay_ms(10);
        spi_ok = true;
    }
    write_register(CommandReg, PCD_IDLE);
    write_register(TxControlReg, RC522_FIELD_OFF);
    write_register(CommandReg, PCD_RESET);
    wait_reset();
    write_register(TxControlReg, RC522_FIELD_OFF);
    write_register(TModeReg, 0);
    write_register(TxAutoReg, NFC_A_TX_AUTO);
    write_register(ModeReg, NFC_A_MODE);
    nrf_gpio_pin_set(HF_SPI_SELECT);
    NRF_SPIM0->ENABLE = 0;
    NRF_SPI0->ENABLE = 0;
    /* Only escalate to a full reboot if recovery itself failed to bring the
     * bus back -- a single transient timeout during capture (which the
     * power cycle above already handles) must not take the whole MCU down. */
    if (needed_recovery && !spi_ok) NVIC_SystemReset();
    g_is_reader_antenna_on = false;
    pcd_14a_reader_init();
    NFCB_LOG("14b: close done");
}

/* payload_len + 2 (CRC-B) must fit; ATTRIB's 9-byte payload is the longest. */
#define NFCB_PCD_FRAME_BYTES 11u

static struct {
    const uint8_t *frame;
    size_t length;
    unsigned samples;
    bool ran;
} xfer;

/* Runs inside a SoftDevice timeslot so a BLE event cannot hit the IRQs-off TX. */
static void xfer_window(void) {
    prepare_receive();
    delay_us(FRONTEND_SETTLE_US);
    if (!spi_ok) return;
    nfcb_tx(xfer.frame, xfer.length);
    sample_dma(xfer.samples);
    xfer.ran = true;
}

bool nfcb_pcd_exchange(const uint8_t *payload, size_t payload_len,
        unsigned iq_samples, size_t expected_bytes, uint8_t *out) {
    uint8_t frame[NFCB_PCD_FRAME_BYTES];
    if (payload_len + 2u > sizeof(frame)) return false;
    if (iq_samples > NFCB_IQ_BUFFER_SAMPLES) return false;
    memcpy(frame, payload, payload_len);
    uint16_t crc = nfcb_crc_b(frame, payload_len);
    frame[payload_len] = (uint8_t)crc;
    frame[payload_len + 1] = (uint8_t)(crc >> 8);
    size_t length = payload_len + 2u;
    xfer.frame = frame;
    xfer.length = length;
    xfer.samples = iq_samples;
    xfer.ran = false;
    request_timeslot(15000u, xfer_window);  /* 15ms covers the largest capture here (NFCB_ATQB_IQ_SAMPLES, ~2ms) with margin */
    if (!xfer.ran) {
        NFCB_LOG("14b: exchange skipped spi_ok=%d", spi_ok);
        return false;
    }
    if (!spi_ok) return false;
    unsigned offset;
    bool crc_error = false;
    bool ok = nfcb_decode_iq_checked(nfcb_samples + 1, iq_samples, expected_bytes,
            out, &offset, &crc_error);
#if NFCB_DEBUG
    {
        /* Peak-to-peak I/Q: a tag reply shows as a swing well above idle noise. */
        const uint8_t *rx = nfcb_samples + 1;
        int imin = 7, imax = -8, qmin = 7, qmax = -8;
        for (unsigned n = 0; n < iq_samples; n++) {
            unsigned sample = rx[n];
            int i = (int8_t)sample >> 4;
            int q = (int)((sample & 15u) ^ 8u) - 8;
            if (i < imin) imin = i;
            if (i > imax) imax = i;
            if (q < qmin) qmin = q;
            if (q > qmax) qmax = q;
        }
        NFCB_LOG("14b: rx exp=%u ok=%d crc_err=%d i_pp=%d q_pp=%d deep=%d", (unsigned)expected_bytes,
                 ok, crc_error, imax - imin, qmax - qmin, tx_low == RC522_ASK_DEEP);
    }
#endif
    if (!ok) return false;
    delay_us(SEND_SETTLE_US);
    return true;
}

#define NFCB_ATTRIB_REPLY_BYTES 3u /* MBLI|CID + CRC-B */

/* ATTRIB with no higher-layer INF: 106 kbit/s both ways, 256-byte PCD frame,
 * CID 0. Only for ISO14443-4 tags; leaves the tag selected until field off. */
static bool nfcb_attrib(const uint8_t *atqb, uint8_t *out_mbli_cid) {
    uint8_t frame[9] = {0x1D, atqb[1], atqb[2], atqb[3], atqb[4], 0x00, 0x08,
                        (uint8_t)(atqb[10] & 0x0F), 0x00};
    uint8_t reply[NFCB_ATTRIB_REPLY_BYTES];
    if (!nfcb_pcd_exchange(frame, sizeof(frame), NFCB_ATQB_IQ_SAMPLES, sizeof(reply), reply)) {
        return false;
    }
    *out_mbli_cid = reply[0];
    return true;
}

uint16_t nfcb_reader_scan(uint8_t *out_atqb, uint8_t *out_len, uint8_t *out_attrib, bool *out_has_attrib) {
    static const uint8_t params[2] = {0x00, 0x08}; /* REQB, WUPB */
    /* Weakest first; 0 is near 100% ASK. */
    static const uint8_t depths[3] = {RC522_ASK_SHALLOW, RC522_ASK_DEEP, 0};
    if (!nfcb_open()) {
        nfcb_close();
        return STATUS_HF_ERR_STAT;
    }
    bool found = false;
    uint8_t frame[3] = {0x05, 0x00, 0x00}; /* APf, AFI, PARAM */
    for (unsigned i = 0; i < 6 && !found && spi_ok; i++) {
        tx_low = depths[i / 2];
        frame[2] = params[i % 2];
        found = nfcb_pcd_exchange(frame, sizeof(frame), NFCB_ATQB_IQ_SAMPLES, NFCB_ATQB_BYTES,
                out_atqb) && out_atqb[0] == 0x50;
    }
    *out_has_attrib = found && (out_atqb[10] & 0x01) && nfcb_attrib(out_atqb, out_attrib);
    uint16_t status = !spi_ok ? STATUS_HF_ERR_STAT : found ? STATUS_HF_TAG_OK : STATUS_HF_TAG_NO;
    NFCB_LOG("14b: scan status=0x%04x found=%d spi_ok=%d", status, found, spi_ok);
    nfcb_close();
    if (status == STATUS_HF_TAG_OK) *out_len = NFCB_ATQB_BYTES;
    return status;
}
