// Runs the real firmware main() on a simulated clock, GPIO and PWM, and checks that button presses and commands are
// handled right away while the LEDs are animated, and that the right slot LED is lit afterwards. Start it with run.sh.
#undef main
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sdk_stub.h"
#include "nrf_drv_pwm.h"
#include "dataframe.h"
#include "hw_connect.h"
#include "rfid_main.h"
#include "rgb_marquee.h"
#include "settings.h"

int firmware_main(void);
void nrfx_pwm_1_irq_handler(void);

#define MS 1000ULL
#define CMD_SET_SLOT 1003

// ---------------------------------------------------------------- firmware state owned by files that are not built
bool g_is_ble_connected, g_is_tag_emulating, g_is_low_battery_shutdown;
volatile bool g_usb_led_marquee_enable = true, g_usb_port_opened;
uint16_t batt_lvl_in_milli_volts = 4000;
uint8_t percentage_batt_lvl = 80;
NRF_PWM_Type sim_pwm_registers;
sim_registers_t sim_registers = { .LFCLKSTAT = 0x10001 };
bool sim_pwm_irq_enabled;

// ---------------------------------------------------------------- scenario
static struct {
    const char *name;
    uint32_t wake;
    uint8_t mode, slot, button_a, button_b;
    bool usb;
} cfg;
static uint8_t m_slot;
static uint64_t m_now_us, m_loop_us, m_ready_us, m_off_us;
static unsigned m_slot_changes, m_ready_changes;
static uint64_t m_end_us;
static bool m_check_after_wake;
static jmp_buf m_end;
static struct { uint64_t at_us; void (*run)(int); int arg; } m_events[64];
static unsigned m_event_count, m_event_next;

#define CHECK(condition) do { if (!(condition)) { \
    printf("FAIL %s, line %d at %.1f ms: %s\n", cfg.name, __LINE__, m_now_us / 1e3, #condition); fflush(stdout); _exit(1); } } while (0)

// Add an event. Events have to be added in the order of their time.
static void at(uint64_t us, void (*run)(int), int arg) {
    if (m_event_count > 0 && m_events[m_event_count - 1].at_us > us) abort();
    m_events[m_event_count].at_us = us;
    m_events[m_event_count].run = run;
    m_events[m_event_count++].arg = arg;
}

// ---------------------------------------------------------------- GPIO
static bool m_pins[64];
static gpiote_handler_t m_pin_handler;
void nrf_gpio_pin_set(uint32_t pin) { m_pins[pin] = true; }
void nrf_gpio_pin_clear(uint32_t pin) { m_pins[pin] = false; }
uint32_t nrf_gpio_pin_read(uint32_t pin) { return m_pins[pin]; }
ret_code_t nrf_drv_gpiote_in_init(nrf_drv_gpiote_pin_t pin, const nrf_drv_gpiote_in_config_t *config, gpiote_handler_t handler) {
    m_pin_handler = handler;
    return 0;
}

// ---------------------------------------------------------------- PWM, as in the nRF52840 product specification
static struct {
    bool enabled, running, stopping, holding, late_done;
    uint32_t pins[4], top, load, shorts, interrupts, loop, loops_left;
    nrf_pwm_sequence_t seq[2];
    unsigned current, index, repeat;
    uint16_t values[4];
    bool stopped, loopsdone;
    uint64_t period_end_us;
} pwm;
static bool m_in_isr;

static void pwm_deliver_interrupts(void) {
    if (m_in_isr) return;
    m_in_isr = true;
    while (sim_pwm_irq_enabled && ((pwm.stopped && (pwm.interrupts & NRF_PWM_INT_STOPPED_MASK)) ||
                                   (pwm.loopsdone && (pwm.interrupts & NRF_PWM_INT_LOOPSDONE_MASK)))) {
        nrfx_pwm_1_irq_handler();
    }
    m_in_isr = false;
}

static void pwm_loops_done(void) {
    pwm.loopsdone = true;
    if (pwm.shorts & NRF_PWM_SHORT_LOOPSDONE_STOP_MASK) pwm.stopping = true;
}

// Start a PWM period with the next value from RAM
static void pwm_load(void) {
    const nrf_pwm_sequence_t *seq = &pwm.seq[pwm.current];
    unsigned words = pwm.load == NRF_PWM_LOAD_COMMON ? 1 : pwm.load == NRF_PWM_LOAD_GROUPED ? 2 : 4;
    for (unsigned i = 0; i < 4; i++) pwm.values[i] = seq->values.p_raw[pwm.index + i * words / 4];
    pwm.index += words;
    pwm.repeat = 0;
    // SEQEND, and with it LOOPSDONE, comes when the last value is applied, not when its period ends.
    // PWM_LOOPSDONE_LATE simulates the other reading of the specification.
    if (pwm.index >= seq->length && pwm.current == 1 && --pwm.loops_left == 0) {
        pwm.holding = true;
#ifdef PWM_LOOPSDONE_LATE
        pwm.late_done = true;
#else
        pwm_loops_done();
#endif
    }
}

static void pwm_start(unsigned sequence) {
    pwm.running = true;
    pwm.stopping = pwm.holding = pwm.late_done = false;
    pwm.current = sequence;
    pwm.index = 0;
    pwm.loops_left = pwm.loop;
    pwm.period_end_us = m_now_us + pwm.top;
    pwm_load();
}

static void pwm_period_end(void) {
    pwm.period_end_us += pwm.top;
    if (pwm.late_done) {
        pwm.late_done = false;
        pwm_loops_done();
    }
    if (pwm.stopping) {
        pwm.running = pwm.stopping = false;
        pwm.stopped = true;
    } else if (pwm.holding) {
        if (pwm.shorts & NRF_PWM_SHORT_LOOPSDONE_SEQSTART1_MASK) pwm_start(1);
        else if (pwm.shorts & NRF_PWM_SHORT_LOOPSDONE_SEQSTART0_MASK) pwm_start(0);
    } else if (pwm.repeat++ >= pwm.seq[pwm.current].repeats) {
        if (pwm.index >= pwm.seq[pwm.current].length) {
            pwm.current ^= 1;
            pwm.index = 0;
        }
        pwm_load();
    }
}

void nrf_pwm_pins_set(NRF_PWM_Type *reg, uint32_t out_pins[4]) { memcpy(pwm.pins, out_pins, sizeof(pwm.pins)); }
void nrf_pwm_enable(NRF_PWM_Type *reg) { pwm.enabled = true; }
void nrf_pwm_disable(NRF_PWM_Type *reg) { pwm.enabled = pwm.running = false; }
void nrf_pwm_configure(NRF_PWM_Type *reg, nrf_pwm_clk_t clock, nrf_pwm_mode_t mode, uint16_t top) { pwm.top = top; }
void nrf_pwm_decoder_set(NRF_PWM_Type *reg, nrf_pwm_dec_load_t load, nrf_pwm_dec_step_t step) { pwm.load = load; }
void nrf_pwm_shorts_set(NRF_PWM_Type *reg, uint32_t mask) { pwm.shorts = mask; }
void nrf_pwm_int_set(NRF_PWM_Type *reg, uint32_t mask) { pwm.interrupts = mask; }
void nrf_pwm_loop_set(NRF_PWM_Type *reg, uint16_t count) { pwm.loop = count; }
void nrf_pwm_sequence_set(NRF_PWM_Type *reg, uint8_t id, const nrf_pwm_sequence_t *seq) { pwm.seq[id] = *seq; }
uint32_t nrf_pwm_task_address_get(const NRF_PWM_Type *reg, nrf_pwm_task_t task) { return 0; }
void nrf_pwm_event_clear(NRF_PWM_Type *reg, nrf_pwm_event_t event) {
    if (event == NRF_PWM_EVENT_STOPPED) pwm.stopped = false;
    if (event == NRF_PWM_EVENT_LOOPSDONE) pwm.loopsdone = false;
}
bool nrf_pwm_event_check(const NRF_PWM_Type *reg, nrf_pwm_event_t event) {
    if (!m_in_isr) nrf_delay_us(1); // Polled in a loop
    return event == NRF_PWM_EVENT_STOPPED ? pwm.stopped : event == NRF_PWM_EVENT_LOOPSDONE ? pwm.loopsdone : false;
}
void nrf_pwm_task_trigger(NRF_PWM_Type *reg, nrf_pwm_task_t task) {
    if (!pwm.enabled) return;
    if (task != NRF_PWM_TASK_STOP) pwm_start(task == NRF_PWM_TASK_SEQSTART1);
    else if (pwm.running) pwm.stopping = true;
    pwm_deliver_interrupts();
}

// ---------------------------------------------------------------- what the eye sees
static double led_brightness(unsigned led) {
    uint32_t pin = hw_get_led_array()[led];
    double brightness = -1;
    // The last frame of rgb_marquee_sweep_to() puts the slot LED on two channels. The brighter one is assumed to win.
    for (unsigned i = 0; pwm.enabled && pwm.running && i < 4; i++) {
        double value = pwm.values[i] >= pwm.top ? 0 : 1 - (double)pwm.values[i] / pwm.top;
        if (pwm.pins[i] == pin && value > brightness) brightness = value;
    }
    return brightness < 0 ? m_pins[pin] : brightness;
}

static int led_color(void) { // Bit 0 red, bit 1 green, bit 2 blue
    return (m_pins[LED_R] ? 0 : 1) + (m_pins[LED_G] ? 0 : 2) + (m_pins[LED_B] ? 0 : 4);
}

static bool only_slot_led_lit(unsigned slot) {
    for (unsigned i = 0; i < 8; i++) {
        if (i == slot ? led_brightness(i) < 0.95 : led_brightness(i) > 0) return false;
    }
    return led_color() == 1 << slot % 3; // The simulated slots are dual, HF, LF, dual, ...
}

// LED_TRACE=1 prints every change, to compare animations between two versions
static void trace(void) {
    static char last[80];
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("LED_TRACE") != NULL;
    if (!enabled) return;
    char line[80];
    int n = 0;
    for (unsigned i = 0; i < 8; i++) n += sprintf(line + n, "%3.0f ", led_brightness(i) * 100);
    sprintf(line + n, "%d", led_color());
    if (strcmp(line, last) != 0) printf("%s %8.1f  %s\n", cfg.name, m_now_us / 1e3, line);
    strcpy(last, line);
}

// ---------------------------------------------------------------- clock, timers and interrupts
static app_timer_t *m_timers[8];
static unsigned m_timer_count;

ret_code_t app_timer_create(app_timer_id_t const *id, int mode, app_timer_handler_t handler) {
    (*id)->handler = handler;
    (*id)->repeated = mode == APP_TIMER_MODE_REPEATED;
    m_timers[m_timer_count++] = *id;
    return 0;
}
ret_code_t app_timer_start(app_timer_id_t timer, uint32_t ticks, void *context) {
    if (timer->active) return 0; // As in app_timer2.c, a running timer is not restarted
    timer->active = true;
    timer->context = context;
    timer->period_us = ticks * 1000;
    timer->due_us = m_now_us + timer->period_us;
    return 0;
}
ret_code_t app_timer_stop(app_timer_id_t timer) {
    timer->active = false;
    return 0;
}
uint32_t app_timer_cnt_get(void) { return m_now_us / 1000; }

// Move the clock to the next interrupt, but not past `limit_us`
static void run_until_next(uint64_t limit_us) {
    app_timer_t *timer = NULL;
    uint64_t next = limit_us;
    for (unsigned i = 0; i < m_timer_count; i++) {
        if (m_timers[i]->active && m_timers[i]->due_us <= next) next = (timer = m_timers[i])->due_us;
    }
    bool script = m_event_next < m_event_count && m_events[m_event_next].at_us <= next;
    if (script) next = m_events[m_event_next].at_us;
    bool period = pwm.running && pwm.period_end_us <= next;
    if (period) next = pwm.period_end_us;
    trace();
    m_now_us = next;
    if (m_now_us >= m_end_us) longjmp(m_end, 1);
    if (period) {
        pwm_period_end();
    } else if (script) {
        unsigned i = m_event_next++;
        m_events[i].run(m_events[i].arg);
    } else if (timer) {
        timer->active = timer->repeated;
        timer->due_us += timer->period_us;
        timer->handler(timer->context);
    }
    pwm_deliver_interrupts();
}

void nrf_delay_us(uint32_t us) {
    uint64_t end = m_now_us + us;
    while (m_now_us < end) run_until_next(end);
}

// The main loop has nothing left to do and waits for an interrupt
void nrf_pwr_mgmt_run(void) {
    if (m_loop_us == 0) {
        m_loop_us = m_now_us;
        if (m_check_after_wake) CHECK(only_slot_led_lit(m_slot));
    }
    if (m_ready_changes != m_slot_changes) {
        m_ready_changes = m_slot_changes;
        m_ready_us = m_now_us;
    }
    run_until_next(UINT64_MAX);
}

// ---------------------------------------------------------------- remaining SDK and firmware functions
ret_code_t sd_power_reset_reason_get(uint32_t *reason) { *reason = cfg.wake; return 0; }
ret_code_t sd_power_gpregret_get(uint32_t id, uint32_t *value) { *value = 0; return 0; }
ret_code_t sd_power_system_off(void) { m_off_us = m_now_us; longjmp(m_end, 1); }
ret_code_t nrf_drv_rng_bytes_available(uint8_t *count) { *count = 4; return 0; }
ret_code_t nrf_drv_rng_rand(uint8_t *out, uint8_t size) { memset(out, 1, size); return 0; }
bool nrf_rng_event_get(int event) { return true; }
int nrfx_power_usbstatus_get(void) { return cfg.usb; }
void advertising_start(bool erase_bonds) {}
void ble_slave_init(void) {}
void usb_cdc_init(void) {}
void set_ble_connect_key(uint8_t *key) {}

void settings_load_config(void) {}
uint8_t settings_get_animation_config(void) { return cfg.mode; }
uint8_t settings_get_button_press_config(char which) { return which == 'a' ? cfg.button_a : cfg.button_b; }
uint8_t settings_get_long_button_press_config(char which) { return SettingsButtonShowBattery; }
uint16_t settings_get_long_press_threshold(void) { return 1000; }
uint32_t settings_get_sleep_timeout(void) { return 8000; }
bool settings_get_ble_pairing_enable_first_load(void) { return false; }
uint8_t *settings_get_ble_connect_key(void) { return NULL; }

void tag_emulation_init(void) {}
void tag_emulation_factory_init(void) {}
void tag_emulation_save(void) {}
void tag_emulation_sense_run(void) {}
void tag_emulation_sense_end(void) {}
bool tag_emulation_load_by_buffer(tag_specific_type_t type, bool update_crc) { return true; }
void tag_emulation_change_type(uint8_t slot, tag_specific_type_t type) {}
tag_data_buffer_t *get_buffer_by_tag_type(tag_specific_type_t type) { return NULL; }
uint8_t tag_emulation_get_slot(void) { return m_slot; }
uint8_t tag_emulation_slot_find_next(uint8_t slot) { return (slot + 1) % 8; }
uint8_t tag_emulation_slot_find_prev(uint8_t slot) { return (slot + 7) % 8; }
bool is_slot_enabled(uint8_t slot, tag_sense_type_t sense) { return slot % 3 == 0 || (slot % 3 == 1) == (sense == TAG_SENSE_HF); }
void tag_emulation_get_specific_types_by_slot(uint8_t slot, tag_slot_specific_type_t *types) {
    types->tag_hf = TAG_TYPE_MIFARE_1024;
    types->tag_lf = TAG_TYPE_EM410X;
}
void tag_emulation_change_slot(uint8_t slot, bool sense_disable) {
    m_slot = slot;
    m_slot_changes++;
    rgb_marquee_reset();
}
// change_slot_auto() in app_cmd.c
void on_data_frame_received(uint16_t cmd, uint16_t status, uint16_t length, uint8_t *data) {
    uint8_t slot_now = m_slot;
    CHECK(cmd == CMD_SET_SLOT && length == 1);
    tag_emulation_change_slot(data[0], true);
    apply_slot_change(slot_now, data[0]);
}

#define SDK_STUBS_DEFINE(name) int name() { return 0; }
SDK_STUBS(SDK_STUBS_DEFINE)

// ---------------------------------------------------------------- input events
static void set_button(uint32_t pin, bool pressed) {
    m_pins[pin] = pressed;
    m_pin_handler(pin, 0);
}
static void button_a(int pressed) { set_button(BUTTON_2, pressed); }
static void button_b(int pressed) { set_button(BUTTON_1, pressed); }
static void command_set_slot(int slot) {
    uint8_t data = slot;
    data_frame_tx_t *frame = data_frame_make(CMD_SET_SLOT, 0, 1, &data);
    data_frame_receive(frame->buffer, frame->length);
}
static void set_usb(int connected) { cfg.usb = connected; }

static void press(uint64_t ms, void (*button)(int)) { // 60 ms, a quick tap
    at(ms * MS, button, true);
    at((ms + 60) * MS, button, false);
}
#define RELEASE_US(press_ms) (((press_ms) + 60 + 50) * MS) // The main loop sees a tap after it is released and debounced

// Checks that run as events
static void check_led(int slot) { CHECK(m_slot == slot); CHECK(only_slot_led_lit(slot)); }
static void check_leds_released(int slot) { check_led(slot); CHECK(!pwm.enabled); }
static void check_dimmed(int slot) {
    for (int i = 0; i < 8; i++) CHECK(i == slot ? led_brightness(i) > 0.05 && led_brightness(i) < 0.6 : led_brightness(i) == 0);
}
static void check_usb_effect(int lit) { CHECK(pwm.enabled == lit); }

static void run(uint64_t end_ms) {
    m_slot = cfg.slot;
    m_end_us = end_ms * MS;
    // The first power-up clears the RAM that survives a reset
    if (mmap((void *)0x20038000, 0x8000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) abort();
    if (setjmp(m_end) == 0) firmware_main();
}
static double ready_after(uint64_t since_us) { return ((double)m_ready_us - since_us) / 1e3; }

// ---------------------------------------------------------------- scenarios. Mode None starts the main loop at once.
static double slot_switch(void) {
    cfg.mode = SettingsAnimationModeNone;
    press(100, button_a);
    // Fade: old LED down for 125 ms, then the new one up for 125 ms
    at(RELEASE_US(100) + 50 * MS, check_dimmed, 0);
    at(RELEASE_US(100) + 200 * MS, check_dimmed, 1);
    at(1500 * MS, check_leds_released, 1);
    run(2000);
    return ready_after(RELEASE_US(100));
}
static double press_during_fade(void) {
    cfg.mode = SettingsAnimationModeNone;
    press(100, button_a);
    press(250, button_a);
    at(1500 * MS, check_led, 2);
    run(2000);
    CHECK(m_slot_changes == 2);
    return ready_after(RELEASE_US(250));
}
static double five_quick_presses(void) {
    cfg.mode = SettingsAnimationModeNone;
    for (int i = 0; i < 5; i++) press(100 + 120 * i, button_a);
    at(2500 * MS, check_led, 5);
    run(3000);
    CHECK(m_slot_changes == 5);
    return ready_after(RELEASE_US(100 + 120 * 4));
}
static double both_buttons(void) {
    cfg.mode = SettingsAnimationModeNone;
    cfg.slot = 3;
    press(100, button_a);
    press(220, button_b);
    press(340, button_b);
    at(2500 * MS, check_led, 2);
    run(3000);
    CHECK(m_slot_changes == 3);
    return ready_after(RELEASE_US(340));
}
static double slot_command(void) {
    cfg.mode = SettingsAnimationModeNone;
    at(100 * MS, command_set_slot, 6);
    at(1500 * MS, check_led, 6);
    run(2000);
    return ready_after(100 * MS);
}
static double same_slot_command(void) {
    cfg.mode = SettingsAnimationModeNone;
    at(100 * MS, command_set_slot, 0);
    at(1500 * MS, check_led, 0);
    run(2000);
    return ready_after(100 * MS);
}
static double command_during_fade(void) {
    cfg.mode = SettingsAnimationModeNone;
    press(100, button_a);
    at(RELEASE_US(100) + 100 * MS, command_set_slot, 7);
    at(1500 * MS, check_led, 7);
    run(2000);
    return ready_after(RELEASE_US(100) + 100 * MS);
}
// The battery display draws on the LEDs itself, and must not be disturbed by the fade that runs when it starts
static double battery_during_fade(void) {
    cfg.mode = SettingsAnimationModeNone;
    cfg.button_b = SettingsButtonShowBattery;
    press(100, button_a);
    press(230, button_b);
    at(1000 * MS, check_usb_effect, 0);
    at(9000 * MS, check_led, 1);
    run(9100);
    return 0;
}
static double field_generator_during_fade(void) {
    cfg.mode = SettingsAnimationModeNone;
    cfg.button_b = SettingsButtonNfcFieldGenerator;
    press(100, button_a);
    press(230, button_b);
    at(700 * MS, check_usb_effect, 0);
    run(1000);
    for (int i = 0; i < 8; i++) CHECK(led_brightness(i) == 1);
    return 0;
}
// The host's slot change fades completely before the USB effect goes on. A button press ends the USB effect.
static double usb_slot_command(void) {
    cfg.wake = NRF_POWER_RESETREAS_VBUS_MASK;
    cfg.usb = g_usb_port_opened = true;
    at(500 * MS, command_set_slot, 1);
    at(550 * MS, check_dimmed, 0);
    at(700 * MS, check_dimmed, 1);
    at(1000 * MS, check_usb_effect, 1);
    press(1100, button_a);
    at(2000 * MS, check_led, 2);
    run(2100);
    return 0;
}
static double usb_unplugged_during_fade(void) {
    cfg.wake = NRF_POWER_RESETREAS_VBUS_MASK;
    cfg.usb = g_usb_port_opened = true;
    at(500 * MS, command_set_slot, 1);
    at(600 * MS, set_usb, 0);
    at(1000 * MS, check_led, 1);
    run(1100);
    return 0;
}

static double wake_undisturbed(void) {
    m_check_after_wake = true;
    run(2600);
    CHECK(m_loop_us > 0);
    return 0;
}
static double wake_press(void) {
    press(200, button_a);
    at(3000 * MS, check_led, (cfg.slot + 1) % 8);
    run(3100);
    CHECK(m_slot_changes == 1);
    return ready_after(RELEASE_US(200));
}
static double wake_command(void) {
    at(300 * MS, command_set_slot, 2);
    at(3000 * MS, check_led, 2);
    run(3100);
    return ready_after(300 * MS);
}
static double sleep_undisturbed(void) {
    run(20000);
    CHECK(m_off_us > 8000 * MS);
    for (int i = 0; i < 8; i++) CHECK(led_brightness(i) == 0);
    return m_off_us / 1e3;
}
// The button cuts the power-off animation, and the device stays awake
static double press_during_power_off(void) {
    press(9400, button_a);
    at(12000 * MS, check_led, cfg.slot);
    run(12100);
    CHECK(m_off_us == 0);
    CHECK(m_slot_changes == 0);
    return 0;
}

static int m_failed;

// Every scenario runs in its own process, because the firmware keeps its state in static variables.
// `max_ms` is the longest time a user or host may have to wait.
static void test(const char *name, double (*scenario)(void), uint32_t wake, uint8_t mode, uint8_t slot, double max_ms) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        cfg.name = name;
        cfg.wake = wake;
        cfg.mode = mode;
        cfg.slot = slot;
        cfg.button_a = SettingsButtonCycleSlot;
        cfg.button_b = SettingsButtonCycleSlotDec;
        double ms = scenario();
        if (max_ms > 0) printf("%-4s %s, mode %d, slot %d: %.1f ms\n", ms <= max_ms ? "ok" : "SLOW", name, mode, slot, ms);
        else printf("ok   %s, mode %d, slot %d\n", name, mode, slot);
        fflush(stdout);
        _exit(max_ms > 0 && ms > max_ms);
    }
    int status;
    waitpid(child, &status, 0);
    if (status != 0) {
        printf("^^^^ %s failed, mode %d, slot %d\n", name, mode, slot);
        m_failed++;
    }
}

int main(void) {
    const uint32_t button = NRF_POWER_RESETREAS_OFF_MASK;
    const uint8_t none = SettingsAnimationModeNone;
    printf("Time from the debounced release, or the received command, to the idle main loop\n");
    test("slot switch", slot_switch, button, none, 0, 5);
    test("press during the fade", press_during_fade, button, none, 0, 5);
    test("five quick presses", five_quick_presses, button, none, 0, 5);
    test("both buttons", both_buttons, button, none, 3, 5);
    test("slot command", slot_command, button, none, 0, 5);
    test("command for the active slot", same_slot_command, button, none, 0, 5);
    test("command during the fade", command_during_fade, button, none, 0, 5);
    test("battery display during the fade", battery_during_fade, button, none, 0, 0);
    test("field generator during the fade", field_generator_during_fade, button, none, 0, 0);
    test("slot command with USB effect", usb_slot_command, button, SettingsAnimationModeFull, 0, 0);
    test("USB unplugged during the fade", usb_unplugged_during_fade, button, SettingsAnimationModeFull, 0, 0);
    for (uint8_t mode = 0; mode < SettingsAnimationModeMAX; mode++) {
        test("first power-up", wake_undisturbed, 0, mode, 0, 0);
        test("HF field wake", wake_undisturbed, NRF_POWER_RESETREAS_NFC_MASK, mode, 1, 0); // Slot 1 is green, as the HF animation
        for (uint8_t slot = 0; slot < 8; slot += 5) {
            test("press during the wake animation", wake_press, button, mode, slot, 5);
            test("command during the wake animation", wake_command, button, mode, slot, 5);
            test("button wake", wake_undisturbed, button, mode, slot, 0);
            test("power off", sleep_undisturbed, button, mode, slot, 0);
        }
    }
    test("press during power off", press_during_power_off, button, SettingsAnimationModeFull, 0, 0);
    printf("%d failed\n", m_failed);
    return m_failed != 0;
}
