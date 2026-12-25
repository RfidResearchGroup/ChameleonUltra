#include "math.h"
#include "nrf_gpio.h"
#include "hw_connect.h"
#include "bsp_delay.h"
#include "rgb_marquee.h"
#include "bsp_time.h"


#define NRF_LOG_MODULE_NAME rgb
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();


#define PWM_MAX 1000 // PWM Maximum
#define LIGHT_LEVEL_MAX 99 // The maximum value of brightness level
static nrf_drv_pwm_t pwm0_ins = NRF_DRV_PWM_INSTANCE(1);
nrf_pwm_values_individual_t pwm_sequ_val; // PWM control 4 channels in the independent mode
nrf_pwm_sequence_t const seq = { //Configure the structure of PWM output
    .values.p_individual = &pwm_sequ_val,
    .length          = 4,
    .repeats         = 0,
    .end_delay       = 0
};
nrf_drv_pwm_config_t pwm_config = {//PWM configuration structure
    .irq_priority = APP_IRQ_PRIORITY_LOWEST,
    .base_clock = NRF_PWM_CLK_1MHz,
    .count_mode = NRF_PWM_MODE_UP,
    .top_value = PWM_MAX,
    .load_mode = NRF_PWM_LOAD_INDIVIDUAL, // 4 channels for four values
    .step_mode = NRF_PWM_STEP_AUTO
};
static autotimer *timer;
static uint8_t rgb_marquee_usb_idle_step = 0;
static uint8_t rgb_marquee_usb_idle_color = RGB_RED;
static uint8_t rgb_marquee_usb_open_step = 0;
extern bool g_usb_led_marquee_enable;

// Slot switch fade. The PWM plays one brightness value per period by itself, and its interrupt moves on from
// the old LED to the new one and then hands the new LED back to the GPIO.
#define FADE_STEPS 100
#define FADE_PWM_TOP 1250 // At 1MHz: 1.25 ms per step, 250 ms for both LEDs
static uint16_t m_fade_down[FADE_STEPS]; // In RAM because the PWM reads them by DMA
static uint16_t m_fade_up[FADE_STEPS];
static uint32_t m_fade_led_up;
static uint8_t m_fade_color_up;
static volatile enum { FADE_IDLE, FADE_DOWN, FADE_UP } m_fade_state = FADE_IDLE;

static bool (*m_is_work_waiting)(void);


/**
 * @param is_work_waiting Tells the blocking animations to end early because the main loop has something to do
 */
void rgb_marquee_init(bool (*is_work_waiting)(void)) {
    timer = bsp_obtain_timer(0);
    m_is_work_waiting = is_work_waiting;
}

void rgb_marquee_stop(void) {
    m_fade_state = FADE_IDLE; // First, so that the fade interrupt can't start the next LED while we wait for the stop
    nrfx_pwm_stop(&pwm0_ins, true);
    nrfx_pwm_uninit(&pwm0_ins);//turn off pwm output
    rgb_marquee_usb_idle_step = 0;
    rgb_marquee_usb_open_step = 0;
}

// reset RGB state machines to force a refresh of the LED color
void rgb_marquee_reset(void) {
    rgb_marquee_usb_idle_step = 0;
    rgb_marquee_usb_open_step = 0;
}

// Brightness to PWM value
uint16_t get_pwmduty(uint8_t light_level) {
    return PWM_MAX - (PWM_MAX * pow(((double)light_level / LIGHT_LEVEL_MAX), 2.2));
}

// Show the current frame of a blocking animation.
// Returns false, with the PWM stopped, if the animation has to end now. The caller then lights the slot LED.
static bool rgb_marquee_show_frame(uint16_t ms) {
    for (; ms > 0; ms--) {
        if (m_is_work_waiting()) {
            rgb_marquee_stop();
            return false;
        }
        bsp_delay_ms(1);
    }
    return true;
}

// 4 Lights and the level of brightness levels (no return)
//COLOR 0-R,1-G,2-B
void rgb_marquee_usb_open_sweep(uint8_t color, uint8_t dir) {
    static uint8_t startled = 0;
    static uint8_t setled = 0;
    uint32_t *led_pins_arr;

    if (!g_usb_led_marquee_enable && rgb_marquee_usb_open_step != 0) {
        startled = 0;
        setled = 0;
        rgb_marquee_stop();
        return;
    }

    //Processing direction
    if (dir == 0) {
        led_pins_arr = hw_get_led_array();
    } else {
        led_pins_arr = hw_get_led_reversal_array();
    }

    if (rgb_marquee_usb_open_step == 0) {
        //Adjust the color
        set_slot_light_color(color);
        pwm_sequ_val.channel_0 = 1;
        pwm_sequ_val.channel_1 = 1;
        pwm_sequ_val.channel_2 = 1;
        pwm_sequ_val.channel_3 = 1;
        bsp_set_timer(timer, 0);
        rgb_marquee_usb_open_step = 1;

        // Reset the state of the light when the USB is turned on to open the communication
        rgb_marquee_usb_idle_step = 0;
    }

    if (rgb_marquee_usb_open_step == 1) {
        setled = startled;
        for (uint8_t i = 0; i < 4; i++) {
            pwm_config.output_pins[i] = led_pins_arr[setled];
            setled++;
            if (setled > 7)setled = 0;
        }
        startled++;
        if (startled > 7)startled = 0;
        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);

        bsp_set_timer(timer, 0);
        rgb_marquee_usb_open_step = 2;
    }

    if (rgb_marquee_usb_open_step == 2) {
        if (!(NO_TIMEOUT_1MS(timer, 80))) {
            rgb_marquee_usb_open_step = 1;
        }
    }
}

void rgb_marquee_usb_open_symmetric(uint8_t color) {
    static uint8_t startled = 0;
    static uint8_t setled = 0;
    uint32_t *led_pins_arr = hw_get_led_array();

    if (!g_usb_led_marquee_enable && rgb_marquee_usb_open_step != 0) {
        startled = 0;
        setled = 0;
        rgb_marquee_stop();
        return;
    }

    if (rgb_marquee_usb_open_step == 0) {
        //Adjust the color
        set_slot_light_color(color);
        pwm_sequ_val.channel_0 = 1;
        pwm_sequ_val.channel_1 = 1;
        pwm_sequ_val.channel_2 = 1;
        pwm_sequ_val.channel_3 = 1;
        bsp_set_timer(timer, 0);
        rgb_marquee_usb_open_step = 1;

        // Reset the state of the light when the USB is turned on to open the communication
        rgb_marquee_usb_idle_step = 0;
    }

    if (rgb_marquee_usb_open_step == 1) {
        setled = startled < 4 ? startled : (4 - (startled - 3));
        pwm_config.output_pins[0] = led_pins_arr[setled];
        pwm_config.output_pins[1] = led_pins_arr[7 - setled];
        pwm_config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;
        startled++;
        if (startled > 7)startled = 0;
        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);

        bsp_set_timer(timer, 0);
        rgb_marquee_usb_open_step = 2;
    }

    if (rgb_marquee_usb_open_step == 2) {
        if (!(NO_TIMEOUT_1MS(timer, 100))) {
            rgb_marquee_usb_open_step = 1;
        }
    }
}

// 4 Lights Dragon Tail horizontal movement cycle (not returning), including the disappearance of the tail and the head of the head slowly
//dir 0-from 1 card slot to 8 card slot, 1-from 8 card slot to 1 card slot (Direction, the end point is determined by the END parameter)
//end To scan the number of lamps, decide the final animation area with the direction
void rgb_marquee_sweep_to(uint8_t color, uint8_t dir, uint8_t end) {
    uint8_t startled = 0;
    uint8_t setled = 0;
    uint8_t leds2turnon = 0;
    uint8_t i = 0;
    uint32_t *led_pins_arr;
    //Processing direction
    if (dir == 0) {
        led_pins_arr = hw_get_led_array();
    } else {
        led_pins_arr = hw_get_led_reversal_array();
    }

    //Adjust the color
    set_slot_light_color(color);
    pwm_sequ_val.channel_3 = 1; //Brightest
    pwm_sequ_val.channel_2 = 600;
    pwm_sequ_val.channel_1 = 880;
    pwm_sequ_val.channel_0 = 980; // The darkest
    while (1) {
        //Close all channels
        pwm_config.output_pins[0] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[1] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;

        setled = startled;
        if (setled < 3) { //During the positive period, only the first few LEDs can be on during 0, 1, 2
            //First determine that you can light a few lights
            leds2turnon = setled + 1; //1,2,3
            //Then set the PWM output channel
            for (i = 0; i < leds2turnon; i++) {
                pwm_config.output_pins[3 - i] = led_pins_arr[setled - i];
            }
        } else if (setled <= 7) { //During the positive period, it can light up 4 LEDs when it is greater than 4 less than 4
            // Set the PWM output channel
            for (i = 0; i < 4; i++) {
                pwm_config.output_pins[3 - i] = led_pins_arr[setled];
                setled--;
            }
        } else if (setled > 7 && setled <= 10) { // During the positive period, only a few LEDs can be lit at 8.9.10
            //First determine that you can light a few lights
            leds2turnon = 11 - setled;
            //Then set the PWM output channel
            for (i = 0; i < leds2turnon; i++) {
                pwm_config.output_pins[i] = led_pins_arr[setled - 3 + i];
            }

        } else { //During the positive period, reach 11
            //
        }
        //Process stop condition
        if (startled >= end) {
            //Calculation needs to hide a few lights
            leds2turnon = startled - end;
            //Hidden all those who go out
            for (i = 0; i < leds2turnon; i++) {
                pwm_config.output_pins[3 - i] = NRF_DRV_PWM_PIN_NOT_USED;
            }
            //Re -setting the specified position is the brightest
            if (end <= 7) {
                pwm_config.output_pins[3] = led_pins_arr[end];
            }

        }
        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
        if (!rgb_marquee_show_frame(40)) return;
        startled++;
        if (startled - end >= 4)break;
        if (startled > 11)break;
    }
}

//Switch card slot animation
//led_up The LED to be lit
//color_led_up The color of the lit LED 0-R,1-G,2-B
//led_down LED to be extinguished
//color_led_down The color of the LED to be extinguished 0-R,1-G,2-B
static void rgb_marquee_fade_callback(nrfx_pwm_evt_type_t event_type);

static void rgb_marquee_fade_led(uint32_t led, uint8_t color, const uint16_t *values) {
    nrf_drv_pwm_config_t config = pwm_config;
    config.output_pins[0] = led;
    config.output_pins[1] = NRF_DRV_PWM_PIN_NOT_USED;
    config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
    config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;
    config.top_value = FADE_PWM_TOP;
    config.load_mode = NRF_PWM_LOAD_COMMON; // One value per period
    const nrf_pwm_sequence_t fade = {
        .values.p_common = values,
        .length = FADE_STEPS,
    };
    set_slot_light_color(color);
    nrf_drv_pwm_init(&pwm0_ins, &config, rgb_marquee_fade_callback);
    // Without a flag, the PWM holds the last value until the interrupt takes over
    nrf_drv_pwm_simple_playback(&pwm0_ins, &fade, 1, 0);
}

static void rgb_marquee_fade_callback(nrfx_pwm_evt_type_t event_type) {
    if (event_type != NRF_DRV_PWM_EVT_FINISHED || m_fade_state == FADE_IDLE) {
        return;
    }
    if (m_fade_state == FADE_DOWN) {
        nrfx_pwm_uninit(&pwm0_ins);
        m_fade_state = FADE_UP;
        rgb_marquee_fade_led(m_fade_led_up, m_fade_color_up, m_fade_up);
    } else {
        nrf_gpio_pin_set(m_fade_led_up);
        nrfx_pwm_uninit(&pwm0_ins);
        m_fade_state = FADE_IDLE;
    }
}

// Returns at once, the fade runs in the background. rgb_marquee_stop() ends it early.
void rgb_marquee_slot_switch(uint8_t led_down, uint8_t color_led_down, uint8_t led_up, uint8_t color_led_up) {
    uint32_t *led_pins = hw_get_led_array();

    rgb_marquee_stop();
    for (uint8_t i = 0; i < RGB_LIST_NUM; i++) {
        nrf_gpio_pin_clear(led_pins[i]);
    }

    if (m_fade_up[0] == 0) { // Not filled in yet. The darkest value is FADE_PWM_TOP.
        for (uint8_t i = 0; i < FADE_STEPS; i++) {
            m_fade_up[i] = (uint32_t)get_pwmduty(i) * FADE_PWM_TOP / PWM_MAX;
            m_fade_down[FADE_STEPS - 1 - i] = m_fade_up[i];
        }
    }

    m_fade_led_up = led_pins[led_up];
    m_fade_color_up = color_led_up;
    m_fade_state = FADE_DOWN;
    rgb_marquee_fade_led(led_pins[led_down], color_led_down, m_fade_down);
}

bool rgb_marquee_is_fading(void) {
    return m_fade_state != FADE_IDLE;
}

// 4 Light Tail horizontal movement cycle (not returning), does not include the disappearance of the tail, but includes the head of the head (for the type of playback type animation)
//dir 0-from 1 card slot to 8 card slot, 1-from 8 card slot to 1 card slot (Direction, the end point is determined by the END parameter)
//end To scan the number of lamps, decide the final animation area with the direction
//start_light stop_light 0-99 Indicate gradient brightness
void rgb_marquee_sweep_fade(uint8_t color, uint8_t dir, uint8_t end, uint8_t start_light, uint8_t stop_light) {
    uint8_t startled = 0;
    uint8_t setled = 0;
    uint8_t leds2turnon = 0;
    uint8_t i = 0;
    uint32_t *led_pins_arr;
    volatile double light_cnd;
    //Processing direction
    if (dir == 0) {
        led_pins_arr = hw_get_led_array();
    } else {
        led_pins_arr = hw_get_led_reversal_array();
    }

    //Adjust the color
    set_slot_light_color(color);
    while (1) {
        //Set the brightness
        // The current brightness coefficient
        // Start reaches STOP through END times
        light_cnd = (((double)stop_light - (double)start_light) / end) * startled + start_light;
        pwm_sequ_val.channel_3 = get_pwmduty((uint8_t)(0.99 * light_cnd)); //1; //Brightest
        pwm_sequ_val.channel_2 = get_pwmduty((uint8_t)(0.60 * light_cnd)); //600;
        pwm_sequ_val.channel_1 = get_pwmduty((uint8_t)(0.30 * light_cnd)); //880;
        pwm_sequ_val.channel_0 = get_pwmduty((uint8_t)(0.01 * light_cnd)); // 980; // The darkest
        //Close all channels
        pwm_config.output_pins[0] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[1] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;

        setled = startled;
        if (setled < 3) { //During the positive period, only the first few LEDs can be on during 0, 1, 2
            //First determine that you can light a few lights
            leds2turnon = setled + 1; //1,2,3
            //Then set the PWM output channel
            for (i = 0; i < leds2turnon; i++) {
                pwm_config.output_pins[3 - i] = led_pins_arr[setled - i];
            }
        } else if (setled <= 7) { //During the positive period, it can light up 4 LEDs when it is greater than 4 less than 4
            //Set the PWM output channel
            for (i = 0; i < 4; i++) {
                pwm_config.output_pins[3 - i] = led_pins_arr[setled];
                setled--;
            }
        } else if (setled > 7 && setled <= 10) { // During the positive period, only a few LEDs can be lit at 8.9.10
            //First determine that you can light a few lights
            leds2turnon = 11 - setled;
            //Then set the PWM output channel
            for (i = 0; i < leds2turnon; i++) {
                pwm_config.output_pins[i] = led_pins_arr[setled - 3 + i];
            }

        } else { //During the positive period, reach 11
            //Nothing
        }
        //Process stop condition
        if (startled == end) {
            break;
        }
        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
        if (!rgb_marquee_show_frame(50)) return;
        startled++;
        if (startled - end >= 4)break;
        if (startled > 11)break;
    }
}

//Single light level movement
//color The color of the lit LED 0-R,1-G,2-B
//start Start the lamp position
//stop Stop lamp position
void rgb_marquee_sweep_from_to(uint8_t color, uint8_t start, uint8_t stop) {
    int8_t setled = start;
    uint32_t *led_pins = hw_get_led_array();
    //Set the brightness
    pwm_sequ_val.channel_3 = 0;
    pwm_sequ_val.channel_2 = 0;
    pwm_sequ_val.channel_1 = 0;
    pwm_sequ_val.channel_0 = get_pwmduty(99);
    //Adjust the color
    set_slot_light_color(color);
    while (start < stop ? (setled < stop + 1) : (setled > (int8_t)stop - 1)) {
        //Close all channels
        pwm_config.output_pins[0] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[1] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[0] = led_pins[setled];
        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
        if (!rgb_marquee_show_frame(50)) return;
        setled = start < stop ? setled + 1 : setled - 1;
    }
}


// Charging animation
// the current percentage of the battery 0-4 4 represents full electric breathing light
volatile bool callback_waiting6 = 0;
void rgb_marquee_usb_idle_pwm_callback(nrfx_pwm_evt_type_t event_type) {
    if (event_type == NRF_DRV_PWM_EVT_FINISHED) {
        callback_waiting6 = 1;
    }
}
void rgb_marquee_usb_idle(void) {
    uint32_t *led_array = hw_get_led_array();
    const uint16_t delay_time = 25;
    static int16_t light_level = 99; //LED brightness value

    if (!g_usb_led_marquee_enable && rgb_marquee_usb_idle_step != 0) {
        light_level = 99;
        callback_waiting6 = 0;
        rgb_marquee_stop();
        return;
    }

    if (rgb_marquee_usb_idle_step == 0) {
        set_slot_light_color(rgb_marquee_usb_idle_color);
        for (uint8_t i = 0; i < RGB_LIST_NUM; i++) {
            nrf_gpio_pin_clear(led_array[i]);
        }
        pwm_config.output_pins[0] = led_array[2];
        pwm_config.output_pins[1] = led_array[3];
        pwm_config.output_pins[2] = led_array[4];
        pwm_config.output_pins[3] = led_array[5];
        rgb_marquee_usb_idle_step = 1;

        // Reset the state of the lamp when the USB is not turned on
        rgb_marquee_usb_open_step = 0;
    }

    if (rgb_marquee_usb_idle_step == 1) {
        light_level  = 0;
        rgb_marquee_usb_idle_step = 2;
    }

    if (rgb_marquee_usb_idle_step == 2 || rgb_marquee_usb_idle_step == 3 || rgb_marquee_usb_idle_step == 4) {
        if (light_level <= 99) {
            if (rgb_marquee_usb_idle_step == 2) {
                //Treatment brightness
                pwm_sequ_val.channel_0 = get_pwmduty(light_level);
                pwm_sequ_val.channel_1 = pwm_sequ_val.channel_0;
                pwm_sequ_val.channel_2 = pwm_sequ_val.channel_0;
                pwm_sequ_val.channel_3 = pwm_sequ_val.channel_0;
                nrfx_pwm_uninit(&pwm0_ins); //Close PWM output
                set_slot_light_color(rgb_marquee_usb_idle_color);
                nrf_drv_pwm_init(&pwm0_ins, &pwm_config, rgb_marquee_usb_idle_pwm_callback);
                nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
                rgb_marquee_usb_idle_step = 3;
            }
            if (rgb_marquee_usb_idle_step == 3) {  //Waiting for the output of the PWM module to complete
                if (callback_waiting6 != 0) {
                    rgb_marquee_usb_idle_step = 4;
                    bsp_set_timer(timer, 0);
                }
            }
            if (rgb_marquee_usb_idle_step == 4) {
                if (!NO_TIMEOUT_1MS(timer, delay_time)) {
                    callback_waiting6 = 0;
                    light_level++;
                    rgb_marquee_usb_idle_step = 2;
                }
            }
        } else {
            rgb_marquee_usb_idle_step = 5;
        }
    }

    if (rgb_marquee_usb_idle_step == 5) {
        light_level = 99;
        rgb_marquee_usb_idle_step = 6;
    }

    if (rgb_marquee_usb_idle_step == 6 || rgb_marquee_usb_idle_step == 7 || rgb_marquee_usb_idle_step == 8) {
        if (light_level >= 0) {
            if (rgb_marquee_usb_idle_step == 6) {
                //Treatment brightness
                pwm_sequ_val.channel_0 = get_pwmduty(light_level);
                pwm_sequ_val.channel_1 = pwm_sequ_val.channel_0;
                pwm_sequ_val.channel_2 = pwm_sequ_val.channel_0;
                pwm_sequ_val.channel_3 = pwm_sequ_val.channel_0;
                nrfx_pwm_uninit(&pwm0_ins); //Close PWM output
                set_slot_light_color(rgb_marquee_usb_idle_color);
                nrf_drv_pwm_init(&pwm0_ins, &pwm_config, rgb_marquee_usb_idle_pwm_callback);
                nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
                rgb_marquee_usb_idle_step = 7;
            }
            if (rgb_marquee_usb_idle_step == 7) {  //Waiting for the output of the PWM module to complete
                if (callback_waiting6 != 0) {
                    rgb_marquee_usb_idle_step = 8;
                    bsp_set_timer(timer, 0);
                }
            }
            if (rgb_marquee_usb_idle_step == 8) {
                if (!NO_TIMEOUT_1MS(timer, delay_time)) {
                    callback_waiting6 = 0;
                    light_level--;
                    rgb_marquee_usb_idle_step = 6;
                }
            }
        } else {
            rgb_marquee_usb_idle_step = 0;
            //if (++rgb_marquee_usb_idle_color == RGB_WHITE) rgb_marquee_usb_idle_color = RGB_RED;
            uint8_t new_color = rand() % 6;
            for (; new_color == rgb_marquee_usb_idle_color; new_color = rand() % 6);
            rgb_marquee_usb_idle_color = new_color;
        }
    }
}

void rgb_marquee_symmetric_out(uint8_t color, uint8_t slot) {
    uint32_t *led_pins = hw_get_led_array();

    //Adjust the color
    set_slot_light_color(color);
    pwm_sequ_val.channel_3 = 950;
    pwm_sequ_val.channel_2 = 770;
    pwm_sequ_val.channel_1 = 770;
    pwm_sequ_val.channel_0 = 950;

    const uint8_t half_leds = 4;
    const uint8_t slide_leds = 2;
    const uint8_t solid_leds = 6;
    for (uint8_t step = 0; step < slide_leds + solid_leds + half_leds + slide_leds; step++) {
        //Close all channels
        pwm_config.output_pins[0] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[1] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;
        for (uint8_t i = 0; i < RGB_LIST_NUM; i++) {
            nrf_gpio_pin_clear(led_pins[i]);
        }

        const uint8_t length = slide_leds + solid_leds + slide_leds;
        for (uint8_t offset = 0; offset < length; offset++) {
            if (step < offset || step >= (offset + half_leds)) continue;
            switch (offset) {
                case 0:
                case length - 1:
                    pwm_config.output_pins[0] = led_pins[3 - step + offset];
                    pwm_config.output_pins[3] = led_pins[4 + step - offset];
                    break;
                case 1:
                case length - 2:
                    pwm_config.output_pins[1] = led_pins[3 - step + offset];
                    pwm_config.output_pins[2] = led_pins[4 + step - offset];
                    break;
                default:
                    nrf_gpio_pin_set(led_pins[3 - step + offset]);
                    nrf_gpio_pin_set(led_pins[4 + step - offset]);
            }
        }

        if ((slot <= 3 && slot > (3 - step + slide_leds)) ||
                (slot >= 4 && slot < (4 + step - slide_leds))) {
            nrf_gpio_pin_set(led_pins[slot]);
            for (uint8_t j = 0; j < 4; j++) {
                if (pwm_config.output_pins[j] == led_pins[slot]) {
                    pwm_config.output_pins[j] = NRF_DRV_PWM_PIN_NOT_USED;
                }
            }
        }

        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
        if (!rgb_marquee_show_frame(60)) return;
    }
}

void rgb_marquee_symmetric_in(uint8_t color, uint8_t slot) {
    uint32_t *led_pins = hw_get_led_array();

    //Adjust the color
    set_slot_light_color(color);
    pwm_sequ_val.channel_3 = 950;
    pwm_sequ_val.channel_2 = 770;
    pwm_sequ_val.channel_1 = 770;
    pwm_sequ_val.channel_0 = 950;

    const uint8_t half_leds = 4;
    const uint8_t slide_leds = 2;
    const uint8_t solid_leds = 6;
    for (uint8_t step = 0; step < slide_leds + solid_leds + half_leds + slide_leds; step++) {
        //Close all channels
        pwm_config.output_pins[0] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[1] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[2] = NRF_DRV_PWM_PIN_NOT_USED;
        pwm_config.output_pins[3] = NRF_DRV_PWM_PIN_NOT_USED;
        for (uint8_t i = 0; i < RGB_LIST_NUM; i++) {
            nrf_gpio_pin_clear(led_pins[i]);
        }

        const uint8_t length = slide_leds + solid_leds + slide_leds;
        for (uint8_t offset = 0; offset < length; offset++) {
            if (step < offset || step >= (offset + half_leds)) continue;
            switch (offset) {
                case 0:
                case length - 1:
                    pwm_config.output_pins[0] = led_pins[0 + step - offset];
                    pwm_config.output_pins[3] = led_pins[7 - step + offset];
                    break;
                case 1:
                case length - 2:
                    pwm_config.output_pins[1] = led_pins[0 + step - offset];
                    pwm_config.output_pins[2] = led_pins[7 - step + offset];
                    break;
                default:
                    nrf_gpio_pin_set(led_pins[0 + step - offset]);
                    nrf_gpio_pin_set(led_pins[7 - step + offset]);
            }
        }

        if ((slot <= 3 && slot > (0 + step - slide_leds)) ||
                (slot >= 4 && slot < (7 - step + slide_leds))) {
            nrf_gpio_pin_set(led_pins[slot]);
            for (uint8_t j = 0; j < 4; j++) {
                if (pwm_config.output_pins[j] == led_pins[slot]) {
                    pwm_config.output_pins[j] = NRF_DRV_PWM_PIN_NOT_USED;
                }
            }
        }

        nrfx_pwm_uninit(&pwm0_ins);
        nrf_drv_pwm_init(&pwm0_ins, &pwm_config, NULL);
        nrf_drv_pwm_simple_playback(&pwm0_ins, &seq, 1, NRF_DRV_PWM_FLAG_LOOP);
        if (!rgb_marquee_show_frame(60)) return;
    }
}

/**
 * @brief Whether the current lighting effect enables
 *
 * @return true Make the state, flickering in the lighting effect
 * @return false The state is prohibited, in the state of ordinary card slot indicator
 */
bool rgb_marquee_is_enabled(void) {
    return g_usb_led_marquee_enable;
}
