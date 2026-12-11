#include <string.h>

#include "usb_ccid.h"
#include "usb_main.h"

#include "app_usbd.h"
#include "app_usbd_core.h"
#include "app_usbd_class_base.h"
#include "app_usbd_descriptor.h"
#include "nrf_drv_usbd.h"

#if defined(PROJECT_CHAMELEON_ULTRA)

#include "rfid_main.h"
#include "settings.h"
#include "rc522.h"
#include "bsp_time.h"
#include "bsp_delay.h"
#include "bsp_wdt.h"

extern volatile bool m_is_field_on;     // NFC field generator button (app_main.c)

#define NRF_LOG_MODULE_NAME usb_ccid
#include "nrf_log.h"
NRF_LOG_MODULE_REGISTER();

/* ------------------------------------------------------------------------ */
/* USB class                                                                */
/* ------------------------------------------------------------------------ */

#define CCID_INTERFACE          2               // CDC ACM uses interfaces 0 and 1
#define CCID_EPIN               NRF_DRV_USBD_EPIN3
#define CCID_EPOUT              NRF_DRV_USBD_EPOUT3
#define CCID_EPINT              NRF_DRV_USBD_EPIN4

#define CCID_HDR                10
#define CCID_MAX_DATA           (3072 - CCID_HDR)
#define CCID_MAX_MSG            (CCID_HDR + CCID_MAX_DATA)

// CCID 1.1 message types (section 6)
#define PC_TO_RDR_SET_PARAMETERS        0x61
#define PC_TO_RDR_ICC_POWER_ON          0x62
#define PC_TO_RDR_ICC_POWER_OFF         0x63
#define PC_TO_RDR_GET_SLOT_STATUS       0x65
#define PC_TO_RDR_SECURE                0x69
#define PC_TO_RDR_T0_APDU               0x6A
#define PC_TO_RDR_ESCAPE                0x6B
#define PC_TO_RDR_GET_PARAMETERS        0x6C
#define PC_TO_RDR_RESET_PARAMETERS      0x6D
#define PC_TO_RDR_ICC_CLOCK             0x6E
#define PC_TO_RDR_XFR_BLOCK             0x6F
#define PC_TO_RDR_ABORT                 0x72
#define PC_TO_RDR_SET_DATA_RATE         0x73
#define RDR_TO_PC_DATA_BLOCK            0x80
#define RDR_TO_PC_SLOT_STATUS           0x81
#define RDR_TO_PC_PARAMETERS            0x82
#define RDR_TO_PC_ESCAPE                0x83
#define RDR_TO_PC_DATA_RATE             0x84
#define RDR_TO_PC_NOTIFY_SLOT_CHANGE    0x50
#define CCID_REQ_ABORT                  0x01    // class request on EP0

// bStatus: bmCommandStatus (bits 6-7) | bmICCStatus (bits 0-1)
#define CCID_CMD_OK                     0x00
#define CCID_CMD_FAILED                 0x40
#define CCID_CMD_TIME_EXTENSION         0x80
#define CCID_ICC_ACTIVE                 0x00
#define CCID_ICC_INACTIVE               0x01
#define CCID_ICC_ABSENT                 0x02
// bError
#define CCID_ERR_CMD_NOT_SUPPORTED      0x00
#define CCID_ERR_BAD_SLOT               0x05
#define CCID_ERR_BAD_LEVEL_PARAMETER    0x08
#define CCID_ERR_ICC_MUTE               0xFE
#define CCID_ERR_CMD_ABORTED            0xFF

// ISO14443-4 (T=CL) block types (PCB)
#define TCL_I_BLOCK                     0x02
#define TCL_I_BLOCK_CHAINING            0x12
#define TCL_R_ACK                       0xA2
#define TCL_R_NAK                       0xB2
#define TCL_S_DESELECT                  0xC2
#define TCL_S_WTX                       0xF2

APP_USBD_CLASS_FORWARD(app_usbd_ccid);

typedef struct {
    uint8_t none;
} app_usbd_ccid_inst_t;

typedef struct {
    uint8_t none;
} app_usbd_ccid_ctx_t;

APP_USBD_CLASS_TYPEDEF(app_usbd_ccid,
                       ((0, NRF_DRV_USBD_EPIN3, NRF_DRV_USBD_EPOUT3, NRF_DRV_USBD_EPIN4)),
                       app_usbd_ccid_inst_t inst;,
                       app_usbd_ccid_ctx_t ctx;);

static ret_code_t ccid_event_handler(app_usbd_class_inst_t const *p_inst, app_usbd_complex_evt_t const *p_event);
static bool ccid_feed_descriptors(app_usbd_class_descriptor_ctx_t *p_ctx, app_usbd_class_inst_t const *p_inst,
                                  uint8_t *p_buff, size_t max_size);

static const app_usbd_class_methods_t m_ccid_methods = {
    .event_handler    = ccid_event_handler,
    .feed_descriptors = ccid_feed_descriptors,
};

APP_USBD_CLASS_INST_GLOBAL_DEF(m_app_ccid,
                               app_usbd_ccid,
                               &m_ccid_methods,
                               ((CCID_INTERFACE, CCID_EPIN, CCID_EPOUT, CCID_EPINT)),
                               (.inst = { .none = 0 }));

// Interface + CCID class descriptor + 3 endpoints
static const uint8_t m_ccid_desc_tail[] = {
    /* CCID class descriptor (CCID 1.1, section 5.1) */
    0x36, 0x21,             // bLength, bDescriptorType
    0x10, 0x01,             // bcdCCID 1.10
    0x00,                   // bMaxSlotIndex
    0x07,                   // bVoltageSupport 5V/3V/1.8V
    0x03, 0x00, 0x00, 0x00, // dwProtocols T=0, T=1
    0xFC, 0x0D, 0x00, 0x00, // dwDefaultClock 3580 kHz
    0xFC, 0x0D, 0x00, 0x00, // dwMaximumClock
    0x00,                   // bNumClockSupported
    0x10, 0x9E, 0x01, 0x00, // dwDataRate 106 kbps
    0x10, 0x9E, 0x01, 0x00, // dwMaxDataRate
    0x00,                   // bNumDataRatesSupported
    0xFE, 0x00, 0x00, 0x00, // dwMaxIFSD
    0x00, 0x00, 0x00, 0x00, // dwSynchProtocols
    0x00, 0x00, 0x00, 0x00, // dwMechanical
    0xBA, 0x00, 0x04, 0x00, // dwFeatures: automatic params/voltage/clock/baud/PPS, short+extended APDU level
    (uint8_t)(CCID_MAX_MSG & 0xFF), (uint8_t)((CCID_MAX_MSG >> 8) & 0xFF), 0x00, 0x00, // dwMaxCCIDMessageLength
    0xFF,                   // bClassGetResponse: echo
    0xFF,                   // bClassEnvelope: echo
    0x00, 0x00,             // wLcdLayout: none
    0x00,                   // bPINSupport: none
    0x01,                   // bMaxCCIDBusySlots
    /* Bulk IN */
    0x07, APP_USBD_DESCRIPTOR_ENDPOINT, CCID_EPIN, APP_USBD_DESCRIPTOR_EP_ATTR_TYPE_BULK, NRF_DRV_USBD_EPSIZE, 0x00, 0x00,
    /* Bulk OUT */
    0x07, APP_USBD_DESCRIPTOR_ENDPOINT, CCID_EPOUT, APP_USBD_DESCRIPTOR_EP_ATTR_TYPE_BULK, NRF_DRV_USBD_EPSIZE, 0x00, 0x00,
    /* Interrupt IN: RDR_to_PC_NotifySlotChange, polled every 16 ms */
    0x07, APP_USBD_DESCRIPTOR_ENDPOINT, CCID_EPINT, APP_USBD_DESCRIPTOR_EP_ATTR_TYPE_INTERRUPT, 0x08, 0x00, 0x10,
};

static bool ccid_feed_descriptors(app_usbd_class_descriptor_ctx_t *p_ctx, app_usbd_class_inst_t const *p_inst,
                                  uint8_t *p_buff, size_t max_size) {
    static app_usbd_class_iface_conf_t const *p_iface = NULL;
    static size_t i = 0;
    p_iface = app_usbd_class_iface_get(p_inst, 0);

    APP_USBD_CLASS_DESCRIPTOR_BEGIN(p_ctx, p_buff, max_size)
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x09);                                   // bLength
    APP_USBD_CLASS_DESCRIPTOR_WRITE(APP_USBD_DESCRIPTOR_INTERFACE);          // bDescriptorType
    APP_USBD_CLASS_DESCRIPTOR_WRITE(app_usbd_class_iface_number_get(p_iface)); // bInterfaceNumber
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x00);                                   // bAlternateSetting
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x03);                                   // bNumEndpoints
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x0B);                                   // bInterfaceClass: Smart Card
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x00);                                   // bInterfaceSubClass
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x00);                                   // bInterfaceProtocol
    APP_USBD_CLASS_DESCRIPTOR_WRITE(0x00);                                   // iInterface
    for (i = 0; i < sizeof(m_ccid_desc_tail); i++) {
        APP_USBD_CLASS_DESCRIPTOR_WRITE(m_ccid_desc_tail[i]);
    }
    APP_USBD_CLASS_DESCRIPTOR_END();
}

/* ------------------------------------------------------------------------ */
/* State                                                                    */
/* ------------------------------------------------------------------------ */

static uint8_t m_pkt[NRF_DRV_USBD_EPSIZE];
static uint8_t m_rx[CCID_MAX_MSG];
static uint8_t m_tx[CCID_MAX_MSG];
static uint8_t m_ext[CCID_HDR];          // time extension message
static uint8_t m_notify[2];
static volatile size_t m_rx_len;
static volatile bool m_msg_ready;
static volatile bool m_out_armed;
static volatile bool m_in_busy;
static volatile bool m_int_busy;
static volatile bool m_notify_pending;
static volatile bool m_suspended;       // USB bus suspended
static volatile bool m_resumed;         // USB bus resumed, handled in the main loop

// Abort handshake (CCID 1.1, section 5.3.1): a control ABORT request and a
// PC_to_RDR_Abort message with the same bSeq, in either order.
static volatile bool m_abort_ctrl;      // control ABORT received, bulk part missing
static volatile uint8_t m_abort_ctrl_seq;
static volatile bool m_abort_bulk;      // PC_to_RDR_Abort received, control part missing
static volatile uint8_t m_abort_bulk_seq;
static volatile bool m_abort_reply_due; // both parts received: send RDR_to_PC_SlotStatus

static bool m_was_configured;
static bool m_entered_reader;            // we switched to reader mode, so we switch back
static bool m_paused;                    // host selected emulator mode over CDC
static bool m_present;                   // supported card in the field
static bool m_active;                    // card powered (selected + RATS) for the host

static autotimer *m_poll_timer;
static autotimer *m_cmd_timer;           // time since last reader command over CDC/BLE
static bool m_cmd_recent;

typedef enum {
    CARD_NONE,
    CARD_ISO14443_4,            // ISO14443-4 (T=CL) smart card, APDUs go to the card
    CARD_MIFARE_CLASSIC,        // storage cards: the reader answers PC/SC
    CARD_MIFARE_ULTRALIGHT,     // pseudo-APDUs (PC/SC part 3) itself
} card_kind_t;

static picc_14a_tag_t m_tag;
static card_kind_t m_kind;
static uint8_t m_hist_idx;               // historical bytes in m_tag.ats (ISO14443-4)
static uint8_t m_hist_len;
static uint8_t m_atr[32];
static uint8_t m_atr_len;
static uint8_t m_blk;                    // T=CL block number of our next I-block
static uint8_t m_send_chunk;             // INF bytes per I-block we send
static uint16_t m_fwt_ms;
static uint8_t m_cur_seq;
static uint8_t m_presence_fails;

#define POLL_INTERVAL_MS        400     // looking for a card
#define POLL_PRESENT_MS         2000    // card present but not used by the host
#define PRESENCE_INTERVAL_MS    1000
#define CMD_QUIET_MS            3000

/* ------------------------------------------------------------------------ */
/* USB transfers                                                            */
/* ------------------------------------------------------------------------ */

static void ccid_arm_out(void) {
    if (m_out_armed || m_msg_ready) {
        return;
    }
    NRF_DRV_USBD_TRANSFER_OUT(transfer, m_pkt, sizeof(m_pkt));
    if (app_usbd_ep_transfer(CCID_EPOUT, &transfer) == NRF_SUCCESS) {
        m_out_armed = true;
    }
}

static void ccid_out_done(bool ok) {
    m_out_armed = false;
    if (!ok) {
        m_rx_len = 0;
        return;
    }
    size_t size = 0;
    if (nrf_drv_usbd_ep_status_get(CCID_EPOUT, &size) != NRF_USBD_EP_OK) {
        size = 0;
    }
    if (m_rx_len + size > sizeof(m_rx)) {
        NRF_LOG_INFO("CCID: message too long, dropped");
        m_rx_len = 0;
    } else {
        memcpy(m_rx + m_rx_len, m_pkt, size);
        m_rx_len += size;
    }
    if (m_rx_len >= CCID_HDR) {
        uint32_t total = CCID_HDR + (m_rx[1] | (m_rx[2] << 8) | (m_rx[3] << 16) | ((uint32_t)m_rx[4] << 24));
        if (m_rx_len >= total) {
            m_msg_ready = true;
            return;
        }
        if (size < NRF_DRV_USBD_EPSIZE) {   // short packet but message incomplete
            m_rx_len = 0;
        }
    }
    // next transfer is set up from the main loop (usb_ccid_process)
}

static void ccid_usb_reset(void) {
    m_out_armed = false;
    m_in_busy = false;
    m_int_busy = false;
    m_msg_ready = false;
    m_rx_len = 0;
    m_suspended = false;
    m_resumed = false;
    m_abort_ctrl = false;
    m_abort_bulk = false;
    m_abort_reply_due = false;
}

static void ccid_abort_request(uint8_t slot, uint8_t seq) {
    if (slot != 0) {
        return;
    }
    if (m_abort_bulk && m_abort_bulk_seq == seq) {
        m_abort_bulk = false;
        m_abort_reply_due = true;           // sent from the main loop
    } else {
        m_abort_ctrl = true;
        m_abort_ctrl_seq = seq;
    }
}

static ret_code_t ccid_event_handler(app_usbd_class_inst_t const *p_inst, app_usbd_complex_evt_t const *p_event) {
    switch (p_event->app_evt.type) {
        case APP_USBD_EVT_DRV_RESET:
        case APP_USBD_EVT_STOPPED:
            ccid_usb_reset();
            return NRF_SUCCESS;

        case APP_USBD_EVT_DRV_SETUP: {
            app_usbd_setup_evt_t const *p_setup = (app_usbd_setup_evt_t const *)p_event;
            if (app_usbd_setup_req_typ(p_setup->setup.bmRequestType) == APP_USBD_SETUP_REQTYPE_CLASS &&
                    p_setup->setup.bRequest == CCID_REQ_ABORT) {
                // wValue: bSeq in the high byte, bSlot in the low byte
                ccid_abort_request(p_setup->setup.wValue.lb, p_setup->setup.wValue.hb);
                return NRF_SUCCESS;
            }
            return NRF_ERROR_NOT_SUPPORTED;
        }

        case APP_USBD_EVT_DRV_EPTRANSFER: {
            nrf_drv_usbd_ep_t ep = p_event->drv_evt.data.eptransfer.ep;
            bool ok = p_event->drv_evt.data.eptransfer.status == NRF_USBD_EP_OK;
            if (ep == CCID_EPOUT) {
                if (p_event->drv_evt.data.eptransfer.status == NRF_USBD_EP_WAITING) {
                    // Data arrived before a transfer was set up: not an error.
                    // The main loop sets up the next transfer (keeps a partly
                    // received message).
                    m_out_armed = false;
                } else {
                    ccid_out_done(ok);
                }
            } else if (ep == CCID_EPIN) {
                m_in_busy = false;
            } else if (ep == CCID_EPINT) {
                m_int_busy = false;
            } else {
                return NRF_ERROR_NOT_SUPPORTED;
            }
            return NRF_SUCCESS;
        }

        case APP_USBD_EVT_DRV_SUSPEND:
            m_suspended = true;
            return NRF_SUCCESS;

        case APP_USBD_EVT_DRV_RESUME:
            if (m_suspended) {
                m_suspended = false;
                m_resumed = true;
            }
            return NRF_SUCCESS;

        case APP_USBD_EVT_INST_APPEND:
        case APP_USBD_EVT_INST_REMOVE:
        case APP_USBD_EVT_STARTED:
        case APP_USBD_EVT_DRV_SOF:
            return NRF_SUCCESS;

        default:
            return NRF_ERROR_NOT_SUPPORTED;
    }
}

static autotimer *m_wait_timer;

static bool ccid_wait_in_idle(uint32_t timeout_ms) {
    if (!m_in_busy) {
        return true;
    }
    bsp_set_timer(m_wait_timer, 0);
    while (m_in_busy && NO_TIMEOUT_1MS(m_wait_timer, timeout_ms)) {
        while (app_usbd_event_queue_process());
        bsp_wdt_feed();
    }
    return !m_in_busy;
}

static void ccid_send(const uint8_t *buf, size_t len) {
    if (!ccid_wait_in_idle(2000)) {
        NRF_LOG_INFO("CCID: IN endpoint stuck");
        return;
    }
    // nrfx's ZLP feeder always appends a zero-length packet. The host must only
    // get one when the message ends exactly on a full packet.
    NRF_DRV_USBD_TRANSFER_IN_FLAGS(transfer, buf, len,
                                   (len % NRF_DRV_USBD_EPSIZE) == 0 ? NRF_DRV_USBD_TRANSFER_ZLP_FLAG : 0);
    m_in_busy = true;
    if (app_usbd_ep_transfer(CCID_EPIN, &transfer) != NRF_SUCCESS) {
        m_in_busy = false;
    }
}

static void ccid_notify_send(void) {
    if (m_int_busy) {
        m_notify_pending = true;
        return;
    }
    m_notify[0] = RDR_TO_PC_NOTIFY_SLOT_CHANGE;
    m_notify[1] = (m_present ? 0x01 : 0x00) | 0x02;  // slot 0: card present, state changed
    NRF_DRV_USBD_TRANSFER_IN(transfer, m_notify, sizeof(m_notify));
    m_int_busy = true;
    m_notify_pending = false;
    if (app_usbd_ep_transfer(CCID_EPINT, &transfer) != NRF_SUCCESS) {
        m_int_busy = false;
        m_notify_pending = true;
    }
}

static void set_present(bool present) {
    if (present != m_present) {
        m_present = present;
        NRF_LOG_INFO("CCID: card %s", present ? "present" : "removed");
        ccid_notify_send();
    }
}

/* ------------------------------------------------------------------------ */
/* ISO14443-4 (T=CL)                                                       */
/* ------------------------------------------------------------------------ */

// While the CCID code uses the reader, keep processing USB events (CDC port
// open/close, serial data) so the serial interface stays as responsive as
// without CCID. Not used for reader commands that come in over CDC/BLE.
static bool m_pump_usb;

void pcd_14a_reader_wait_hook(void) {
    if (m_pump_usb) {
        while (app_usbd_event_queue_process());
    }
}

static void delay_pumping(uint32_t ms) {
    for (uint32_t i = 0; i < ms * 10; i++) {
        bsp_delay_us(100);
        pcd_14a_reader_wait_hook();
    }
    bsp_wdt_feed();
}

static uint8_t m_frame_tx[DEF_FIFO_LENGTH];
static uint8_t m_frame_rx[DEF_FIFO_LENGTH + 2];

static autotimer *m_field_timer;        // time since the field was switched off
static bool m_field_was_on;

static void field_off(void) {
    if (m_is_field_on) {
        return;         // the field generator button owns the field
    }
    pcd_14a_reader_antenna_off();
    if (m_field_was_on && m_field_timer) {
        bsp_set_timer(m_field_timer, 0);
    }
    m_field_was_on = false;
}

static card_kind_t classify_card(const picc_14a_tag_t *tag) {
    if ((tag->sak & 0x20) && tag->ats_len >= 1) {
        return CARD_ISO14443_4;
    }
    if (tag->sak & 0x08) {
        return CARD_MIFARE_CLASSIC;
    }
    if (tag->sak == 0x00) {
        return CARD_MIFARE_ULTRALIGHT;
    }
    return CARD_NONE;
}

static bool scan_card(void) {
    // The card only resets if the field was really off for a few ms. Polling
    // switches the field off right before the host's IccPowerOn may arrive.
    pcd_14a_reader_antenna_off();
    if (m_field_was_on || !m_field_timer || NO_TIMEOUT_1MS(m_field_timer, 10)) {
        delay_pumping(8);
    }
    pcd_14a_reader_antenna_on();
    m_field_was_on = true;
    delay_pumping(10);                      // larger chips (e.g. EMV cards) need time to power up
    if (pcd_14a_reader_scan_auto(&m_tag) != STATUS_HF_TAG_OK) {
        return false;
    }
    m_kind = classify_card(&m_tag);
    return m_kind != CARD_NONE;
}

static void tcl_chain_reset(void);

static void card_deactivate(void) {
    pcd_14a_reader_mf1_unauth();
    if (m_active && m_kind == CARD_ISO14443_4) {
        m_frame_tx[0] = TCL_S_DESELECT;
        uint16_t rx_len = 0;
        pcd_14a_reader_raw_cmd(false, true, true, false, true, true, 50, 8, m_frame_tx, m_frame_rx, &rx_len, sizeof(m_frame_rx) * 8);
    }
    m_active = false;
    tcl_chain_reset();
    field_off();
}

static void storage_card_reset_state(void);
static void build_storage_card_atr(void);

static bool card_activate(void) {
    static const uint16_t fsc_table[] = { 16, 24, 32, 40, 48, 64, 96, 128, 256 };
    if (!scan_card()) {
        field_off();
        return false;
    }
    m_presence_fails = 0;
    tcl_chain_reset();
    if (m_kind != CARD_ISO14443_4) {
        storage_card_reset_state();
        build_storage_card_atr();
        return true;
    }
    // Parse ATS: TL T0 [TA] [TB] [TC] historical bytes
    const uint8_t *ats = m_tag.ats;
    uint8_t tl = ats[0] <= m_tag.ats_len ? ats[0] : m_tag.ats_len;
    uint8_t fsci = 2, fwi = 4, idx = 1;
    if (tl > 1) {
        uint8_t t0 = ats[1];
        fsci = t0 & 0x0F;
        idx = 2;
        if (t0 & 0x10) {
            idx++;
        }
        if (t0 & 0x20) {
            if (idx < tl) {
                fwi = ats[idx] >> 4;
            }
            idx++;
        }
        if (t0 & 0x40) {
            idx++;
        }
    }
    if (fsci > 8) {
        fsci = 8;
    }
    if (fwi > 14) {
        fwi = 4;
    }
    uint16_t fsc = fsc_table[fsci];
    m_send_chunk = (fsc - 3) < 48 ? (fsc - 3) : 48;   // PCB + CRC, RC522 FIFO is 64 bytes
    uint32_t fwt_us = 302UL << fwi;
    uint32_t to = fwt_us / 1000 * 2 + 50;
    m_fwt_ms = to > 5000 ? 5000 : (uint16_t)to;

    // ATR for a contactless ISO14443-4A card (PC/SC part 3, 3.1.3.2.3.1)
    uint8_t hist_len = idx < tl ? tl - idx : 0;
    if (hist_len > 15) {
        hist_len = 15;
    }
    m_hist_idx = idx;
    m_hist_len = hist_len;
    m_atr[0] = 0x3B;
    m_atr[1] = 0x80 | hist_len;
    m_atr[2] = 0x80;
    m_atr[3] = 0x01;
    memcpy(&m_atr[4], &ats[idx], hist_len);
    uint8_t tck = 0;
    for (uint8_t i = 1; i < 4 + hist_len; i++) {
        tck ^= m_atr[i];
    }
    m_atr[4 + hist_len] = tck;
    m_atr_len = 5 + hist_len;

    m_blk = 0;
    return true;
}

static void ccid_time_extension(uint8_t mult) {
    m_ext[0] = RDR_TO_PC_DATA_BLOCK;
    memset(&m_ext[1], 0, 4);
    m_ext[5] = 0;
    m_ext[6] = m_cur_seq;
    m_ext[7] = CCID_CMD_TIME_EXTENSION | CCID_ICC_ACTIVE;
    m_ext[8] = mult ? mult : 1;
    m_ext[9] = 0;
    ccid_send(m_ext, sizeof(m_ext));
}

// Send one block, answer S(WTX) requests, return the card's block length (0 = error)
static uint16_t frame_exchange(const uint8_t *tx, uint8_t tx_len, bool from_host) {
    uint16_t timeout = m_fwt_ms;
    memcpy(m_frame_tx, tx, tx_len);
    for (;;) {
        uint16_t rx_len = 0;
        bsp_wdt_feed();
        uint8_t st = pcd_14a_reader_raw_cmd(false, true, true, false, true, true, timeout,
                                            tx_len * 8, m_frame_tx, m_frame_rx, &rx_len, sizeof(m_frame_rx) * 8);
        if (st != STATUS_HF_TAG_OK || rx_len == 0) {
            return 0;
        }
        if ((m_frame_rx[0] & 0xF7) == TCL_S_WTX && rx_len >= 2) {   // waiting time extension request
            uint8_t wtxm = m_frame_rx[1] & 0x3F;
            if (from_host) {
                ccid_time_extension(wtxm);
            }
            m_frame_tx[0] = m_frame_rx[0];
            m_frame_tx[1] = m_frame_rx[1];
            tx_len = 2;
            uint32_t t = (uint32_t)m_fwt_ms * (wtxm ? wtxm : 1);
            timeout = t > 10000 ? 10000 : (uint16_t)t;
            continue;
        }
        return rx_len;
    }
}

// Extended APDUs may not fit in one CCID message. The host then splits them
// (CCID 1.1, sections 6.1.4 and 6.2.1), and the pieces are passed on to the
// card as chained I-blocks, so no APDU has to be buffered as a whole.
static bool m_cmd_chaining;              // the host is sending a command APDU in pieces
static bool m_rsp_held;                  // m_frame_rx holds a response block not passed on yet
static uint16_t m_rsp_held_len;

static void tcl_chain_reset(void) {
    m_cmd_chaining = false;
    m_rsp_held = false;
}

// Send data to the card as I-blocks. With more == true the last block is
// chained as well, as the APDU continues in the next piece. Otherwise the
// card's first response block is kept in m_frame_rx for tcl_receive().
static bool tcl_send(const uint8_t *data, uint32_t len, bool more) {
    uint8_t block[DEF_FIFO_LENGTH];
    uint32_t off = 0;

    do {
        uint32_t n = len - off;
        bool last = n <= m_send_chunk;
        if (!last) {
            n = m_send_chunk;
        }
        bool chained = !last || more;
        block[0] = (chained ? TCL_I_BLOCK_CHAINING : TCL_I_BLOCK) | m_blk;
        memcpy(&block[1], data + off, n);
        uint16_t rx_len = frame_exchange(block, n + 1, true);
        if (rx_len == 0) {
            return false;
        }
        off += n;
        if (chained) {
            if ((m_frame_rx[0] & 0xF6) != TCL_R_ACK) {
                return false;
            }
            m_blk ^= 1;
        } else {
            m_rsp_held = true;
            m_rsp_held_len = rx_len;
        }
    } while (off < len);
    return true;
}

// Copy response blocks to resp, starting with the one in m_frame_rx, until
// the response ends or resp is full. *more tells if the card has more.
// Returns the length, or -1 if the card is gone.
static int32_t tcl_receive(uint8_t *resp, uint32_t resp_max, bool *more) {
    uint32_t out = 0;

    while (m_rsp_held) {
        if ((m_frame_rx[0] & 0xE2) != TCL_I_BLOCK || m_rsp_held_len == 0) {
            break;
        }
        uint16_t inf = m_rsp_held_len - 1;
        if (out + inf > resp_max) {
            if (out == 0) {
                break;
            }
            *more = true;                   // pass this block on with the next piece
            return (int32_t)out;
        }
        memcpy(resp + out, &m_frame_rx[1], inf);
        out += inf;
        m_blk = (m_frame_rx[0] & 1) ^ 1;
        if (!(m_frame_rx[0] & 0x10)) {
            m_rsp_held = false;
            *more = false;
            return (int32_t)out;
        }
        uint8_t ack = TCL_R_ACK | m_blk;    // next chained block please
        m_rsp_held_len = frame_exchange(&ack, 1, true);
        if (m_rsp_held_len == 0) {
            break;
        }
    }
    m_rsp_held = false;
    return -1;
}

// wLevelParameter of PC_to_RDR_XfrBlock and bChainParameter of RDR_to_PC_DataBlock
#define CCID_CHAIN_NONE                 0x00    // complete APDU
#define CCID_CHAIN_BEGIN                0x01    // begins, more follows
#define CCID_CHAIN_END                  0x02    // continues and ends
#define CCID_CHAIN_CONTINUE             0x03    // continues, more follows
#define CCID_CHAIN_NEXT                 0x10    // empty, next piece expected

#define XFR_CARD_LOST                   (-1)
#define XFR_BAD_LEVEL                   (-2)

// One PC_to_RDR_XfrBlock for an ISO14443-4 card. Returns the response length,
// XFR_CARD_LOST or XFR_BAD_LEVEL; *chain is the bChainParameter of the reply.
static int32_t tcl_xfr(uint16_t level, const uint8_t *data, uint32_t len, uint8_t *resp, uint8_t *chain) {
    bool more = false;
    int32_t n;

    if (m_rsp_held && level != CCID_CHAIN_NEXT) {
        // The host did not fetch the rest of the last response: read it from
        // the card, so the card is ready for the next command.
        do {
            if (tcl_receive(resp, CCID_MAX_DATA, &more) < 0) {
                return XFR_CARD_LOST;
            }
        } while (more);
    }

    switch (level) {
        case CCID_CHAIN_NONE:
        case CCID_CHAIN_BEGIN:
            if (m_cmd_chaining || len == 0) {
                return XFR_BAD_LEVEL;
            }
            break;
        case CCID_CHAIN_CONTINUE:
        case CCID_CHAIN_END:
            if (!m_cmd_chaining) {
                return XFR_BAD_LEVEL;
            }
            break;
        case CCID_CHAIN_NEXT:
            if (!m_rsp_held || len != 0) {
                return XFR_BAD_LEVEL;
            }
            n = tcl_receive(resp, CCID_MAX_DATA, &more);
            *chain = more ? CCID_CHAIN_CONTINUE : CCID_CHAIN_END;
            return n;
        default:
            return XFR_BAD_LEVEL;
    }

    // Contactless cards behind the Chameleon's antenna answer slowly
    // (30-100 ms per frame). Ask the host to wait before starting.
    ccid_time_extension(0x10);
    bool cmd_more = level == CCID_CHAIN_BEGIN || level == CCID_CHAIN_CONTINUE;
    if (!tcl_send(data, len, cmd_more)) {
        return XFR_CARD_LOST;
    }
    m_cmd_chaining = cmd_more;
    if (cmd_more) {
        *chain = CCID_CHAIN_NEXT;
        return 0;
    }
    n = tcl_receive(resp, CCID_MAX_DATA, &more);
    *chain = more ? CCID_CHAIN_BEGIN : CCID_CHAIN_NONE;
    return n;
}

static bool storage_card_still_there(void);

// T=CL presence check with R(NAK); the card answers R(ACK)
static bool card_still_there(void) {
    if (m_kind != CARD_ISO14443_4) {
        return storage_card_still_there();
    }
    uint8_t block[1] = { TCL_R_NAK | m_blk };
    uint16_t rx_len = frame_exchange(block, 1, false);
    return rx_len >= 1 && (m_frame_rx[0] & 0xF6) == TCL_R_ACK;
}

/* ------------------------------------------------------------------------ */
/* PC/SC part 3: UID and storage cards                                      */
/* ------------------------------------------------------------------------ */

// Pseudo-APDUs with CLA FF are answered by the reader (PC/SC part 3, 3.2.2):
// GET DATA (UID / historical bytes) for all cards, and LOAD KEYS, GENERAL
// AUTHENTICATE, READ BINARY, UPDATE BINARY for MIFARE Classic and Ultralight.
#define PCSC_CLA                        0xFF
#define PCSC_INS_GET_DATA               0xCA
#define PCSC_INS_LOAD_KEYS              0x82
#define PCSC_INS_GENERAL_AUTHENTICATE   0x86
#define PCSC_INS_AUTHENTICATE_OBSOLETE  0x88
#define PCSC_INS_READ_BINARY            0xB0
#define PCSC_INS_UPDATE_BINARY          0xD6

#define PCSC_KEY_TYPE_A                 0x60
#define PCSC_KEY_TYPE_B                 0x61
#define PCSC_KEY_SLOTS                  2

#define SW_OK                           0x9000
#define SW_END_OF_DATA                  0x6282  // fewer bytes than Le
#define SW_WARNING_FAILED               0x6300  // operation failed
#define SW_WRONG_LENGTH                 0x6700
#define SW_INCOMPATIBLE                 0x6981  // command incompatible with the card
#define SW_SECURITY_NOT_SATISFIED       0x6982  // block not authenticated
#define SW_NOT_ALLOWED                  0x6986  // key not loaded
#define SW_FUNC_NOT_SUPPORTED           0x6A81
#define SW_WRONG_P1P2                   0x6B00
#define SW_WRONG_LE                     0x6C00  // | correct length
#define SW_INS_NOT_SUPPORTED            0x6D00
#define SW_CLA_NOT_SUPPORTED            0x6E00

#define MF_BLOCK_SIZE                   16
#define MF_UL_PAGE_SIZE                 4

static uint8_t m_keys[PCSC_KEY_SLOTS][6];
static bool m_key_loaded[PCSC_KEY_SLOTS];
static bool m_mf_authenticated;
static uint8_t m_mf_auth_sector;
static bool m_mf_reselect;               // card left the selected state, select again

static int32_t sw_append(uint8_t *out, uint32_t n, uint16_t sw) {
    out[n] = sw >> 8;
    out[n + 1] = sw & 0xFF;
    return (int32_t)n + 2;
}

static void storage_card_reset_state(void) {
    m_mf_authenticated = false;
    m_mf_reselect = false;
}

// ATR for storage cards (PC/SC part 3, 3.1.3.2.3.2), card names from the
// PC/SC part 3 supplemental document
static void build_storage_card_atr(void) {
    static const uint8_t prefix[] = {
        0x3B, 0x8F, 0x80, 0x01, 0x80, 0x4F, 0x0C, 0xA0, 0x00, 0x00, 0x03, 0x06,
    };
    uint16_t name = 0x0003;                 // MIFARE Ultralight (also NTAG)
    if (m_kind == CARD_MIFARE_CLASSIC) {
        if (m_tag.sak == 0x09) {
            name = 0x0026;                  // MIFARE Mini
        } else if (m_tag.sak & 0x10) {
            name = 0x0002;                  // MIFARE Classic 4K
        } else {
            name = 0x0001;                  // MIFARE Classic 1K
        }
    }
    memcpy(m_atr, prefix, sizeof(prefix));
    m_atr[12] = 0x03;                       // standard: ISO14443-A, part 3
    m_atr[13] = name >> 8;
    m_atr[14] = name & 0xFF;
    memset(&m_atr[15], 0, 4);               // RFU
    uint8_t tck = 0;
    for (uint8_t i = 1; i < 19; i++) {
        tck ^= m_atr[i];
    }
    m_atr[19] = tck;
    m_atr_len = 20;
}

// Bring the card back to the selected (unauthenticated) state: HALT + WUPA,
// or a field reset if that does not work. Fails if the card is gone.
static bool storage_card_reselect(void) {
    uint8_t uid[sizeof(m_tag.uid)];
    uint8_t uid_len = m_tag.uid_len;
    memcpy(uid, m_tag.uid, sizeof(uid));

    pcd_14a_reader_mf1_unauth();
    m_mf_authenticated = false;
    pcd_14a_reader_halt_tag();
    if (pcd_14a_reader_fast_select(&m_tag) != STATUS_HF_TAG_OK) {
        if (!scan_card() || m_tag.uid_len != uid_len || memcmp(m_tag.uid, uid, uid_len) != 0) {
            return false;
        }
    }
    m_mf_reselect = false;
    return true;
}

// Presence check while the host holds the card. An authenticated MIFARE
// Classic card is not touched: selecting it again would end the session.
static bool storage_card_still_there(void) {
    if (m_mf_authenticated) {
        return true;
    }
    return storage_card_reselect();
}

static uint8_t mf_sector_of_block(uint8_t block) {
    return block < 128 ? block / 4 : 32 + (block - 128) / 16;
}

static int32_t storage_card_authenticate(uint8_t *out, uint8_t block, uint8_t key_type, uint8_t key_slot) {
    if (m_kind != CARD_MIFARE_CLASSIC) {
        return sw_append(out, 0, SW_INCOMPATIBLE);
    }
    if (key_slot >= PCSC_KEY_SLOTS || !m_key_loaded[key_slot]) {
        return sw_append(out, 0, SW_NOT_ALLOWED);
    }
    if (key_type == 0x0A) {                 // some applications use 0x0A/0x0B
        key_type = PCSC_KEY_TYPE_A;
    } else if (key_type == 0x0B) {
        key_type = PCSC_KEY_TYPE_B;
    }
    if (key_type != PCSC_KEY_TYPE_A && key_type != PCSC_KEY_TYPE_B) {
        return sw_append(out, 0, SW_WRONG_P1P2);
    }
    if ((m_mf_authenticated || m_mf_reselect) && !storage_card_reselect()) {
        return -1;
    }
    if (pcd_14a_reader_mf1_auth(&m_tag, key_type, block, m_keys[key_slot]) != STATUS_HF_TAG_OK) {
        m_mf_authenticated = false;
        m_mf_reselect = true;               // a failed authentication halts the card
        return sw_append(out, 0, SW_WARNING_FAILED);
    }
    m_mf_authenticated = true;
    m_mf_auth_sector = mf_sector_of_block(block);
    return sw_append(out, 0, SW_OK);
}

static int32_t storage_card_read(uint8_t *out, uint8_t block, uint16_t le) {
    if (le == 0 || le == 256) {
        le = MF_BLOCK_SIZE;
    }
    if (le > MF_BLOCK_SIZE) {
        return sw_append(out, 0, SW_WRONG_LE | MF_BLOCK_SIZE);
    }
    if (m_kind == CARD_MIFARE_CLASSIC) {
        if (!m_mf_authenticated || m_mf_auth_sector != mf_sector_of_block(block)) {
            return sw_append(out, 0, SW_SECURITY_NOT_SATISFIED);
        }
    } else if (m_mf_reselect && !storage_card_reselect()) {
        return -1;
    }
    // MIFARE Classic: one block; Ultralight: four pages starting at "block"
    if (pcd_14a_reader_mf1_read(block, out) != STATUS_HF_TAG_OK) {
        m_mf_authenticated = false;
        m_mf_reselect = true;
        return sw_append(out, 0, SW_WARNING_FAILED);
    }
    return sw_append(out, le, SW_OK);
}

static int32_t storage_card_write(uint8_t *out, uint8_t block, const uint8_t *data, uint8_t lc) {
    if (m_kind == CARD_MIFARE_CLASSIC) {
        if (lc != MF_BLOCK_SIZE) {
            return sw_append(out, 0, SW_WRONG_LENGTH);
        }
        if (!m_mf_authenticated || m_mf_auth_sector != mf_sector_of_block(block)) {
            return sw_append(out, 0, SW_SECURITY_NOT_SATISFIED);
        }
        if (pcd_14a_reader_mf1_write(block, (uint8_t *)data) != STATUS_HF_TAG_OK) {
            m_mf_authenticated = false;
            m_mf_reselect = true;
            return sw_append(out, 0, SW_WARNING_FAILED);
        }
        return sw_append(out, 0, SW_OK);
    }
    // Ultralight: one page, or four pages for a full 16-byte block
    if (lc != MF_UL_PAGE_SIZE && lc != MF_BLOCK_SIZE) {
        return sw_append(out, 0, SW_WRONG_LENGTH);
    }
    if (m_mf_reselect && !storage_card_reselect()) {
        return -1;
    }
    for (uint8_t i = 0; i < lc / MF_UL_PAGE_SIZE; i++) {
        uint8_t page[MF_UL_PAGE_SIZE];
        memcpy(page, &data[i * MF_UL_PAGE_SIZE], MF_UL_PAGE_SIZE);
        if (pcd_14a_reader_mf0_ult_write_page(block + i, page) != STATUS_HF_TAG_OK) {
            m_mf_reselect = true;
            return sw_append(out, 0, SW_WARNING_FAILED);
        }
    }
    return sw_append(out, 0, SW_OK);
}

static int32_t pcsc_get_data(uint8_t *out, uint8_t p1, uint8_t p2, uint16_t le) {
    const uint8_t *data;
    uint8_t n;
    if (p2 != 0x00) {
        return sw_append(out, 0, SW_WRONG_P1P2);
    }
    if (p1 == 0x00) {                       // UID
        data = m_tag.uid;
        n = m_tag.uid_len;
    } else if (p1 == 0x01 && m_kind == CARD_ISO14443_4) {   // ATS historical bytes
        data = &m_tag.ats[m_hist_idx];
        n = m_hist_len;
    } else {
        return sw_append(out, 0, SW_FUNC_NOT_SUPPORTED);
    }
    if (le != 0 && le != 256 && le < n) {
        return sw_append(out, 0, SW_WRONG_LE | n);
    }
    memcpy(out, data, n);
    return sw_append(out, n, (le != 256 && le > n) ? SW_END_OF_DATA : SW_OK);
}

// Handle an APDU with CLA FF. Returns the response length, or -1 if the card is gone.
static int32_t pcsc_pseudo_apdu(const uint8_t *apdu, uint32_t len, uint8_t *out) {
    uint8_t ins = apdu[1];
    uint8_t p1 = apdu[2];
    uint8_t p2 = apdu[3];

    // Obsolete AUTHENTICATE: FF 88 00 block key_type key_slot (no Lc)
    if (ins == PCSC_INS_AUTHENTICATE_OBSOLETE) {
        if (len != 6) {
            return sw_append(out, 0, SW_WRONG_LENGTH);
        }
        return storage_card_authenticate(out, p2, apdu[4], apdu[5]);
    }

    // Short APDU: header [Lc data] [Le]
    uint8_t lc = 0;
    const uint8_t *data = NULL;
    uint16_t le = 0;
    if (len == 5) {
        le = apdu[4] ? apdu[4] : 256;
    } else if (len > 5) {
        lc = apdu[4];
        data = &apdu[5];
        if (len == 6u + lc) {
            le = apdu[5 + lc] ? apdu[5 + lc] : 256;
        } else if (len != 5u + lc) {
            return sw_append(out, 0, SW_WRONG_LENGTH);
        }
    }

    switch (ins) {
        case PCSC_INS_GET_DATA:
            return pcsc_get_data(out, p1, p2, le);

        case PCSC_INS_LOAD_KEYS:            // keys are kept in RAM only
            if (lc != 6) {
                return sw_append(out, 0, SW_WRONG_LENGTH);
            }
            if (p2 >= PCSC_KEY_SLOTS) {
                return sw_append(out, 0, SW_WRONG_P1P2);
            }
            memcpy(m_keys[p2], data, 6);
            m_key_loaded[p2] = true;
            return sw_append(out, 0, SW_OK);

        case PCSC_INS_GENERAL_AUTHENTICATE: // data: 01 00 block key_type key_slot
            if (lc != 5 || data[0] != 0x01 || data[1] != 0x00) {
                return sw_append(out, 0, SW_WRONG_LENGTH);
            }
            return storage_card_authenticate(out, data[2], data[3], data[4]);

        case PCSC_INS_READ_BINARY:
            if (m_kind == CARD_ISO14443_4) {
                return sw_append(out, 0, SW_INCOMPATIBLE);
            }
            if (p1 != 0x00) {
                return sw_append(out, 0, SW_WRONG_P1P2);
            }
            return storage_card_read(out, p2, le);

        case PCSC_INS_UPDATE_BINARY:
            if (m_kind == CARD_ISO14443_4) {
                return sw_append(out, 0, SW_INCOMPATIBLE);
            }
            if (p1 != 0x00 || data == NULL) {
                return sw_append(out, 0, data == NULL ? SW_WRONG_LENGTH : SW_WRONG_P1P2);
            }
            return storage_card_write(out, p2, data, lc);

        default:
            return sw_append(out, 0, SW_INS_NOT_SUPPORTED);
    }
}

/* ------------------------------------------------------------------------ */
/* CCID messages                                                            */
/* ------------------------------------------------------------------------ */

static uint8_t icc_status(void) {
    return m_active ? CCID_ICC_ACTIVE : (m_present ? CCID_ICC_INACTIVE : CCID_ICC_ABSENT);
}

static void reply(uint8_t type, uint8_t seq, uint8_t status, uint8_t error, uint8_t specific, uint32_t len) {
    if (m_abort_ctrl) {
        // The host aborted the slot: fail everything until PC_to_RDR_Abort arrives
        status = CCID_CMD_FAILED;
        error = CCID_ERR_CMD_ABORTED;
        specific = 0;
        len = 0;
    }
    m_tx[0] = type;
    m_tx[1] = len & 0xFF;
    m_tx[2] = (len >> 8) & 0xFF;
    m_tx[3] = (len >> 16) & 0xFF;
    m_tx[4] = (len >> 24) & 0xFF;
    m_tx[5] = 0;
    m_tx[6] = seq;
    m_tx[7] = status | icc_status();
    m_tx[8] = error;
    m_tx[9] = specific;
    ccid_send(m_tx, CCID_HDR + len);
}

// Message type of the reply to a command (CCID 1.1, table 6.1-1)
static uint8_t reply_type(uint8_t cmd) {
    switch (cmd) {
        case PC_TO_RDR_ICC_POWER_ON:
        case PC_TO_RDR_XFR_BLOCK:
        case PC_TO_RDR_SECURE:
            return RDR_TO_PC_DATA_BLOCK;
        case PC_TO_RDR_SET_PARAMETERS:
        case PC_TO_RDR_GET_PARAMETERS:
        case PC_TO_RDR_RESET_PARAMETERS:
            return RDR_TO_PC_PARAMETERS;
        case PC_TO_RDR_ESCAPE:
            return RDR_TO_PC_ESCAPE;
        case PC_TO_RDR_SET_DATA_RATE:
            return RDR_TO_PC_DATA_RATE;
        default:
            return RDR_TO_PC_SLOT_STATUS;
    }
}

static bool reader_available(void) {
    return !m_paused && !m_is_field_on && settings_get_usb_ccid_enable() && get_device_mode() == DEVICE_MODE_READER;
}

static void handle_message(void) {
    uint8_t type = m_rx[0];
    uint32_t len = m_rx[1] | (m_rx[2] << 8) | (m_rx[3] << 16) | ((uint32_t)m_rx[4] << 24);
    uint8_t slot = m_rx[5];
    uint8_t seq = m_rx[6];
    m_cur_seq = seq;

    if (slot != 0) {
        reply(reply_type(type), seq, CCID_CMD_FAILED, CCID_ERR_BAD_SLOT, 0, 0);
        return;
    }
    if (m_abort_ctrl && type != PC_TO_RDR_ABORT) {
        reply(reply_type(type), seq, CCID_CMD_FAILED, CCID_ERR_CMD_ABORTED, 0, 0);
        return;
    }

    switch (type) {
        case PC_TO_RDR_ICC_POWER_ON:
            if (m_active) {
                card_deactivate();
            }
            if (!reader_available() || !card_activate()) {
                set_present(false);
                reply(RDR_TO_PC_DATA_BLOCK, seq, CCID_CMD_FAILED, CCID_ERR_ICC_MUTE, 0, 0);
                break;
            }
            m_active = true;
            set_present(true);
            NRF_LOG_INFO("CCID: card powered");
            memcpy(&m_tx[CCID_HDR], m_atr, m_atr_len);
            reply(RDR_TO_PC_DATA_BLOCK, seq, CCID_CMD_OK, 0, 0, m_atr_len);
            break;

        case PC_TO_RDR_ICC_POWER_OFF:
            card_deactivate();
            reply(RDR_TO_PC_SLOT_STATUS, seq, CCID_CMD_OK, 0, 0, 0);
            break;

        case PC_TO_RDR_ABORT:
            if (m_abort_ctrl && m_abort_ctrl_seq == seq) {
                m_abort_ctrl = false;
                reply(RDR_TO_PC_SLOT_STATUS, seq, CCID_CMD_OK, 0, 0, 0);
            } else {
                m_abort_bulk = true;        // answered when the control ABORT arrives
                m_abort_bulk_seq = seq;
            }
            break;

        case PC_TO_RDR_GET_SLOT_STATUS:
        case PC_TO_RDR_ICC_CLOCK:
            reply(RDR_TO_PC_SLOT_STATUS, seq, CCID_CMD_OK, 0, 0, 0);
            break;

        case PC_TO_RDR_XFR_BLOCK: {
            uint16_t level = m_rx[8] | (m_rx[9] << 8);
            if (!m_active) {
                reply(RDR_TO_PC_DATA_BLOCK, seq, CCID_CMD_FAILED, CCID_ERR_ICC_MUTE, 0, 0);
                break;
            }
            const uint8_t *apdu = &m_rx[CCID_HDR];
            uint8_t chain = CCID_CHAIN_NONE;
            int32_t n;
            if (m_kind == CARD_ISO14443_4 && !(level == CCID_CHAIN_NONE && len >= 4 && apdu[0] == PCSC_CLA)) {
                n = tcl_xfr(level, apdu, len, &m_tx[CCID_HDR], &chain);
            } else if (level != CCID_CHAIN_NONE || len == 0) {
                n = XFR_BAD_LEVEL;              // pseudo-APDUs are never chained
            } else if (len >= 4 && apdu[0] == PCSC_CLA) {
                // PC/SC part 3 pseudo-APDU: handled by the reader, not the card
                n = pcsc_pseudo_apdu(apdu, len, &m_tx[CCID_HDR]);
            } else {
                n = sw_append(&m_tx[CCID_HDR], 0, SW_CLA_NOT_SUPPORTED);   // storage card: no APDUs
            }
            if (n == XFR_BAD_LEVEL) {
                reply(RDR_TO_PC_DATA_BLOCK, seq, CCID_CMD_FAILED, CCID_ERR_BAD_LEVEL_PARAMETER, 0, 0);
                break;
            }
            if (n < 0) {
                NRF_LOG_INFO("CCID: card lost");
                m_active = false;
                tcl_chain_reset();
                field_off();
                set_present(false);
                reply(RDR_TO_PC_DATA_BLOCK, seq, CCID_CMD_FAILED, CCID_ERR_ICC_MUTE, 0, 0);
                break;
            }
            reply(RDR_TO_PC_DATA_BLOCK, seq, CCID_CMD_OK, 0, chain, (uint32_t)n);
            break;
        }

        case PC_TO_RDR_SET_PARAMETERS:
        case PC_TO_RDR_GET_PARAMETERS:
        case PC_TO_RDR_RESET_PARAMETERS: {
            // T=1 defaults; the contactless link does not use them
            static const uint8_t t1[] = { 0x11, 0x10, 0x00, 0x45, 0x00, 0xFE, 0x00 };
            memcpy(&m_tx[CCID_HDR], t1, sizeof(t1));
            reply(RDR_TO_PC_PARAMETERS, seq, CCID_CMD_OK, 0, 0x01 /* T=1 */, sizeof(t1));
            break;
        }

        default:
            reply(reply_type(type), seq, CCID_CMD_FAILED, CCID_ERR_CMD_NOT_SUPPORTED, 0, 0);
            break;
    }
}

/* ------------------------------------------------------------------------ */
/* Main loop                                                                */
/* ------------------------------------------------------------------------ */

static void on_configured(void) {
    m_was_configured = true;
    NRF_LOG_INFO("CCID: host configured device");
    bsp_set_timer(m_poll_timer, POLL_INTERVAL_MS + 1);   // poll at once
}

// Follow the "USB CCID" setting (hw settings ccid / GUI): switch to reader mode
// while enabled, give the device back to tag emulation when disabled.
static void update_mode(void) {
    if (!settings_get_usb_ccid_enable()) {
        if (m_active) {
            card_deactivate();
        }
        if (m_entered_reader) {
            field_off();
            if (get_device_mode() == DEVICE_MODE_READER) {
                tag_mode_enter();
            }
            m_entered_reader = false;
        }
        set_present(false);
        return;
    }
    if (!m_paused && !m_entered_reader && get_device_mode() != DEVICE_MODE_READER) {
        reader_mode_enter();
        m_entered_reader = true;
        bsp_set_timer(m_poll_timer, POLL_INTERVAL_MS + 1);   // poll at once
    }
}

static void on_unconfigured(void) {
    m_was_configured = false;
    NRF_LOG_INFO("CCID: host gone");
    m_active = false;
    m_present = false;
    if (m_entered_reader && get_device_mode() == DEVICE_MODE_READER) {
        field_off();
        tag_mode_enter();
    }
    m_entered_reader = false;
    m_paused = false;
}

// CCID 1.1, section 3.3: after a resume the host treats all cards as powered
// down and expects occupied slots to be reported as newly inserted.
static void on_resumed(void) {
    m_resumed = false;
    // The USB driver aborts all transfers when the bus suspends; an armed OUT
    // transfer is dropped without an event, so set it up again.
    nrf_drv_usbd_ep_abort(CCID_EPOUT);
    m_out_armed = false;
    m_rx_len = 0;
    m_msg_ready = false;
    if (m_present) {
        ccid_notify_send();
    }
}

static void poll_card(void) {
    if (!reader_available()) {
        m_active = false;
        set_present(false);
        return;
    }
    if (m_cmd_recent) {
        if (NO_TIMEOUT_1MS(m_cmd_timer, CMD_QUIET_MS)) {
            return;     // CLI or bridge is using the reader
        }
        m_cmd_recent = false;
    }
    if (m_active) {
        if (m_cmd_chaining || m_rsp_held) {
            return;     // the card is in the middle of a chained exchange
        }
        if (!NO_TIMEOUT_1MS(m_poll_timer, PRESENCE_INTERVAL_MS)) {
            bsp_set_timer(m_poll_timer, 0);
            if (card_still_there()) {
                m_presence_fails = 0;
            } else if (++m_presence_fails >= 2) {
                NRF_LOG_INFO("CCID: card removed");
                m_active = false;
                field_off();
                set_present(false);
            }
        }
        return;
    }
    if (is_usb_working()) {
        return;     // a CLI/app has the serial port open: leave the reader to it
    }
    if (!NO_TIMEOUT_1MS(m_poll_timer, m_present ? POLL_PRESENT_MS : POLL_INTERVAL_MS)) {
        bsp_set_timer(m_poll_timer, 0);
        bool found = scan_card();
        field_off();
        set_present(found);
    }
}

static bool m_appended;     // CCID interface is part of the USB configuration

void usb_ccid_init(void) {
    // The interface is only offered when the setting is on, so the USB device
    // stays exactly as before for everybody else. Enabling it therefore takes
    // effect at the next USB connection; disabling it takes effect at once.
    if (!settings_get_usb_ccid_enable()) {
        return;
    }
    ret_code_t ret = app_usbd_class_append(&m_app_ccid.base);
    APP_ERROR_CHECK(ret);
    m_appended = true;
}

static void usb_ccid_process_configured(void);

void usb_ccid_process(void) {
    if (!m_appended) {
        return;
    }
    if (m_poll_timer == NULL) {
        m_poll_timer = bsp_obtain_timer(0);
        m_cmd_timer = bsp_obtain_timer(0);
        m_wait_timer = bsp_obtain_timer(0);
        m_field_timer = bsp_obtain_timer(0);
    }
    bool configured = app_usbd_core_state_get() == APP_USBD_STATE_Configured;
    if (!configured) {
        if (m_was_configured) {
            on_unconfigured();
        }
        return;
    }
    if (m_suspended) {
        if (m_active) {
            card_deactivate();          // the host treats cards as powered down
        }
        return;
    }
    if (m_resumed) {
        on_resumed();
    }
    if (m_abort_reply_due && !m_in_busy) {
        m_abort_reply_due = false;
        reply(RDR_TO_PC_SLOT_STATUS, m_abort_bulk_seq, CCID_CMD_OK, 0, 0, 0);
    }
    ccid_arm_out();                     // be ready for host messages at once
    m_pump_usb = true;
    usb_ccid_process_configured();
    m_pump_usb = false;
}

static void usb_ccid_process_configured(void) {
    if (!m_was_configured) {
        on_configured();
        return;                         // answer messages first, poll later
    }
    if (!m_msg_ready) {
        update_mode();
    }
    if (m_msg_ready) {
        if (m_in_busy) {
            // A new command while our last reply is still unread: the host has
            // given up on it. Drop it, or the host would read it as the answer
            // to this command (sequence mismatch).
            nrf_drv_usbd_ep_abort(CCID_EPIN);
            m_in_busy = false;
        }
        handle_message();
        m_rx_len = 0;
        m_msg_ready = false;
        ccid_arm_out();
        return;
    }
    if (m_notify_pending) {
        ccid_notify_send();
    }
    poll_card();
    ccid_arm_out();
}

void usb_ccid_note_reader_command(uint16_t cmd) {
    if (cmd < 2000 || cmd >= 4000) {
        return;         // not a reader command
    }
    usb_ccid_reader_taken();
}

void usb_ccid_reader_taken(void) {
    if (m_poll_timer == NULL) {
        return;
    }
    m_active = false;   // the RF state will change; the host has to power on again
    m_cmd_recent = true;
    bsp_set_timer(m_cmd_timer, 0);
}

void usb_ccid_mode_changed_by_host(bool reader_mode) {
    m_paused = !reader_mode;
    if (!reader_mode) {
        m_active = false;
        m_entered_reader = false;
    }
}

#else   // Chameleon Lite has no reader

void usb_ccid_init(void) {}
void usb_ccid_process(void) {}
void usb_ccid_note_reader_command(uint16_t cmd) { (void)cmd; }
void usb_ccid_reader_taken(void) {}
void usb_ccid_mode_changed_by_host(bool reader_mode) { (void)reader_mode; }

#endif
