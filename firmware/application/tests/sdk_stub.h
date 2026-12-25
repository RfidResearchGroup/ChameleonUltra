// Host replacement for the nRF SDK headers used by the sources under test. See run.sh.
#ifndef SDK_STUB_H
#define SDK_STUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t ret_code_t;
typedef uint32_t nrfx_err_t;
#define NRF_SUCCESS 0
#define NRFX_SUCCESS 0
#define NRFX_ERROR_INVALID_STATE 8
#define APP_ERROR_CHECK(err) ((void)(err))
#define UNUSED_VARIABLE(x) ((void)(x))
#define UNUSED_PARAMETER(x) ((void)(x))
#define STATIC_ASSERT(...) _Static_assert(__VA_ARGS__, "")
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define APP_IRQ_PRIORITY_LOWEST 7

#define NRF_LOG_MODULE_REGISTER() extern int unused_log_module
#define NRF_LOG_INFO(...)
#define NRF_LOG_DEBUG(...)
#define NRF_LOG_ERROR(...)
#define NRF_LOG_HEXDUMP_DEBUG(...)
#define NRF_LOG_INIT(...) 0
#define NRF_LOG_DEFAULT_BACKENDS_INIT()
#define NRF_LOG_PROCESS() false
#define NRF_LOG_FLUSH()

// GPIO, buttons and timers, simulated in test_led_animations.c
#define NRF_GPIO_PIN_MAP(port, pin) (((port) << 5) | (pin))
#define NRF_GPIO_PIN_PULLDOWN 1
void nrf_gpio_pin_set(uint32_t pin);
void nrf_gpio_pin_clear(uint32_t pin);
uint32_t nrf_gpio_pin_read(uint32_t pin);
#define nrf_gpio_cfg_output(pin) ((void)(pin))
#define nrf_gpio_cfg_default(pin) ((void)(pin))

typedef uint32_t nrf_drv_gpiote_pin_t;
typedef int nrf_gpiote_polarity_t;
typedef struct { int pull; } nrf_drv_gpiote_in_config_t;
typedef void (*gpiote_handler_t)(nrf_drv_gpiote_pin_t, nrf_gpiote_polarity_t);
#define NRFX_GPIOTE_CONFIG_IN_SENSE_TOGGLE(accuracy) { 0 }
ret_code_t nrf_drv_gpiote_in_init(nrf_drv_gpiote_pin_t pin, const nrf_drv_gpiote_in_config_t *config, gpiote_handler_t handler);

typedef void (*app_timer_handler_t)(void *);
typedef struct {
    app_timer_handler_t handler;
    void *context;
    uint64_t due_us;
    uint32_t period_us;
    bool repeated, active;
} app_timer_t;
typedef app_timer_t *app_timer_id_t;
#define APP_TIMER_DEF(id) static app_timer_t id##_data; static const app_timer_id_t id = &id##_data
#define APP_TIMER_MODE_SINGLE_SHOT 0
#define APP_TIMER_MODE_REPEATED 1
#define APP_TIMER_TICKS(ms) (ms) // The simulated RTC ticks once per ms
ret_code_t app_timer_create(app_timer_id_t const *id, int mode, app_timer_handler_t handler);
ret_code_t app_timer_start(app_timer_id_t timer, uint32_t ticks, void *context);
ret_code_t app_timer_stop(app_timer_id_t timer);
uint32_t app_timer_cnt_get(void);
#define app_timer_cnt_diff_compute(to, from) ((uint32_t)((to) - (from)))
void nrf_delay_us(uint32_t us);

// PWM: the real nrfx_pwm.c driver runs on a simulated peripheral
#define NRFX_CHECK(x) (x)
#define NRFX_PWM_ENABLED 1
#define NRFX_PWM0_ENABLED 0
#define NRFX_PWM1_ENABLED 1
#define NRFX_PWM2_ENABLED 0
#define NRFX_PWM3_ENABLED 0
#define NRFX_PWM_NRF52_ANOMALY_109_WORKAROUND_ENABLED 0
#define NRFX_CONCAT_2(a, b) a##b
#define NRFX_CONCAT_3(a, b, c) a##b##c
#define NRFX_ASSERT(x)
#define NRFX_LOG_INFO(...)
#define NRFX_LOG_DEBUG(...)
#define NRFX_LOG_WARNING(...)
#define NRFX_LOG_HEXDUMP_DEBUG(...)
#define NRFX_LOG_ERROR_STRING_GET(x) ""
typedef enum { NRFX_DRV_STATE_UNINITIALIZED, NRFX_DRV_STATE_INITIALIZED, NRFX_DRV_STATE_POWERED_ON } nrfx_drv_state_t;
#define SUPPRESS_INLINE_IMPLEMENTATION // Declares the register access functions, the simulator defines them
#define __STATIC_INLINE
typedef struct {
    uint32_t reserved, TASKS_STOP, TASKS_SEQSTART[2], TASKS_NEXTSTEP;
    uint32_t EVENTS_STOPPED, EVENTS_SEQSTARTED[2], EVENTS_SEQEND[2], EVENTS_PWMPERIODEND, EVENTS_LOOPSDONE;
} NRF_PWM_Type;
extern NRF_PWM_Type sim_pwm_registers;
#define NRF_PWM1 (&sim_pwm_registers)
#define nrfx_get_irq_number(reg) 0
#define NRFX_IRQ_PRIORITY_SET(irq, priority)
extern bool sim_pwm_irq_enabled;
#define NRFX_IRQ_ENABLE(irq) (sim_pwm_irq_enabled = true)
#define NRFX_IRQ_DISABLE(irq) (sim_pwm_irq_enabled = false)
#include "nrf52840_bitfields.h"

// Reset reason and power
#define NRF_POWER_RESETREAS_OFF_MASK 1
#define NRF_POWER_RESETREAS_NFC_MASK 2
#define NRF_POWER_RESETREAS_LPCOMP_MASK 4
#define NRF_POWER_RESETREAS_VBUS_MASK 8
#define NRFX_POWER_USB_STATE_DISCONNECTED 0
#define NRF_PWR_MGMT_SHUTDOWN_RESET 0
#define NRF_SDH_CLOCK_LF_SRC 1
#define NRF_RNG_EVENT_VALRDY 0
#define NRF_RNG_TASK_START 0
#define NRF_RNG_TASK_STOP 0
#define NRF_CLOCK_TASK_LFCLKSTART 0
#define NRF_NFCT_DISABLE_ALL_INT 0
#define NRF_LPCOMP_INPUT_0 0
#define NRF_SAADC_INPUT_AIN2 0
typedef int nrf_lpcomp_input_t;
typedef int nrf_saadc_input_t;
typedef int nrf_saadc_value_t;
typedef int nrf_clock_lfclk_t;
typedef struct { uint32_t INTENCLR, LFCLKSTAT, DCDCEN, DCDCEN0, REGOUT0, CONFIG, READY; } sim_registers_t;
extern sim_registers_t sim_registers;
#define NRF_NFCT (&sim_registers)
#define NRF_LPCOMP (&sim_registers)
#define NRF_CLOCK (&sim_registers)
#define NRF_POWER (&sim_registers)
#define NRF_UICR (&sim_registers)
#define NRF_NVMC (&sim_registers)
ret_code_t sd_power_reset_reason_get(uint32_t *reason);
ret_code_t sd_power_gpregret_get(uint32_t id, uint32_t *value);
ret_code_t sd_power_system_off(void);
ret_code_t nrf_drv_rng_bytes_available(uint8_t *count);
ret_code_t nrf_drv_rng_rand(uint8_t *out, uint8_t size);
bool nrf_rng_event_get(int event);
void nrf_pwr_mgmt_run(void);

// Tag types, only what app_main.c looks into
typedef struct {
    uint8_t size, atqa[2], sak[1], uid[10];
    struct { uint8_t length, data[254]; } ats;
} nfc_tag_14a_coll_res_entity_t;
typedef struct { nfc_tag_14a_coll_res_entity_t res_coll; } nfc_tag_mf1_information_t, nfc_tag_mf0_ntag_information_t;
typedef struct { uint8_t uid[10], uid_len, atqa[2], sak, ats[254], ats_len; } picc_14a_tag_t;
typedef struct { uint16_t id, key; } fds_slot_record_map_t;
#define STATUS_LF_TAG_OK 0x40
#define STATUS_LF_TAG_NO_FOUND 0x41
#define STATUS_HF_TAG_OK 0x00
#define LF_HIDPROX_TAG_ID_SIZE 13
#define LF_IOPROX_TAG_ID_SIZE 16
#define LF_PARADOX_TAG_ID_SIZE 8
#define LF_EM410X_TAG_ID_SIZE 5
#define LF_EM410X_ELECTRA_TAG_ID_SIZE 13
#define LF_VIKING_TAG_ID_SIZE 4
#define LF_JABLOTRON_TAG_ID_SIZE 5

// Everything else does nothing and returns 0
#define SDK_STUBS(X) \
    X(NVIC_SystemReset) X(app_error_handler) X(app_timer_init) X(app_timer_stop_all) X(app_usbd_event_queue_process) \
    X(app_usbd_power_events_enable) X(bsp_wdt_feed) X(bsp_wdt_init) X(fds_util_init) \
    X(fds_write_sync) X(get_fds_map_by_slot_sense_type_for_nick) X(is_lf_field_exists) \
    X(lf_125khz_radio_init) X(lf_125khz_radio_uninit) X(nfc_tag_mf1_prng_seed) X(nrf_ble_lesc_request_handler) \
    X(nrf_clock_lf_src_set) X(nrf_clock_task_trigger) X(nrf_drv_gpiote_in_event_enable) X(nrf_drv_gpiote_init) \
    X(nrf_drv_lpcomp_disable) X(nrf_drv_rng_init) X(nrf_pwr_mgmt_init) X(nrf_pwr_mgmt_shutdown) \
    X(nrf_rng_event_clear) X(nrf_rng_random_value_get) X(nrf_rng_task_trigger) X(pcd_14a_reader_antenna_off) \
    X(pcd_14a_reader_antenna_on) X(pcd_14a_reader_init) X(pcd_14a_reader_reset) X(pcd_14a_reader_scan_auto) \
    X(pcd_14a_reader_uninit) X(scan_em410x) X(scan_hidprox) X(scan_ioprox) X(scan_jablotron) X(scan_paradox) \
    X(scan_viking) X(sd_power_gpregret_clr) X(sd_power_gpregret_set) X(sd_power_ram_power_set) \
    X(sd_power_reset_reason_clr)
#define DECLARE_STUB(name) int name();
SDK_STUBS(DECLARE_STUB)
int nrfx_power_usbstatus_get(void);

#endif
