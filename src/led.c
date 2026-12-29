/*
 * This file is part of DeskHop (https://github.com/hrvach/deskhop).
 * Copyright (c) 2025 Hrvoje Cavrak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * See the file LICENSE for the full license text.
 */

#include "main.h"

static const uint64_t short_idle_timeout_us = 1000000;
static const uint64_t long_idle_timeout_us = 120 * short_idle_timeout_us;

/* ==================================================== *
 * ========== Update pico and keyboard LEDs  ========== *
 * ==================================================== */

void set_keyboard_leds(uint8_t requested_led_state, device_t *state) {
    static uint8_t led_buf[2];

    if (!state->keyboard_connected)
        return;

    uint8_t report_id = 0;
    if (state->kbd_dev_addr >= 1 && state->kbd_dev_addr <= MAX_DEVICES &&
        state->kbd_instance < MAX_INTERFACES) {
        hid_interface_t *iface = &state->iface[state->kbd_dev_addr - 1][state->kbd_instance];
        if (iface->uses_report_id && iface->protocol != HID_PROTOCOL_BOOT)
            report_id = iface->keyboards[PRIMARY_KEYBOARD].report_id;
    }

    uint16_t len;
    if (report_id != 0) {
        led_buf[0] = report_id;
        led_buf[1] = requested_led_state;
        len = 2;
    } else {
        led_buf[0] = requested_led_state;
        len = 1;
    }

    if (tuh_hid_set_report(state->kbd_dev_addr,
                           state->kbd_instance,
                           report_id,
                           HID_REPORT_TYPE_OUTPUT,
                           led_buf,
                           len)) {
        state->keyboard_leds_actual[BOARD_ROLE] = requested_led_state;
    }
}

static bool onboard_led_should_be_on(device_t *state) {
    if (state->active_output != BOARD_ROLE)
        return false;

    uint64_t inactivity = time_us_64() - state->last_activity[BOARD_ROLE];

    switch (state->config.led_mode) {
        case LED_SHORT_IDLE:
            return inactivity < short_idle_timeout_us;

        case LED_LONG_IDLE:
            return inactivity < long_idle_timeout_us;

        case LED_STATUS_ONLY:
        case LED_DISABLED:
            return false;

        case LED_ACTIVE_OUTPUT:
        default:
            return true;
    }
}

static void update_onboard_led(device_t *state) {
    bool desired_led_state = onboard_led_should_be_on(state);

    if (state->onboard_led_state != desired_led_state) {
        state->onboard_led_state = desired_led_state;
        gpio_put(GPIO_LED_PIN, state->onboard_led_state);
    }
}

void restore_leds(device_t *state) {
    state->onboard_led_state = onboard_led_should_be_on(state);
    gpio_put(GPIO_LED_PIN, state->onboard_led_state);

    /* Light up appropriate keyboard leds safely from Core 1 (Core 0 defers to Core 1 led_sync_task) */
    if (state->keyboard_connected && get_core_num() == 1) {
        uint8_t leds = state->keyboard_leds_desired[state->active_output];
        set_keyboard_leds(leds, state);
    }
}

uint8_t toggle_led(void) {
    uint8_t new_led_state = gpio_get(GPIO_LED_PIN) ^ 1;

    if (global_state.config.led_mode != LED_DISABLED)
        gpio_put(GPIO_LED_PIN, new_led_state);

    return new_led_state;
}

void blink_led(device_t *state) {
    /* Since LEDs might be ON previously, we go OFF, ON, OFF, ON, OFF */
    state->blinks_left     = 5;
    state->last_led_change = time_us_32();
}

void led_sync_task(device_t *state) {
    update_onboard_led(state);

    /* Avoid competing with led_blinking_task() Control EP0 keyboard LED transfers */
    if (state->blinks_left > 0)
        return;

    /* Check if keyboard LEDs need to be updated */
    if (state->keyboard_connected) {
        uint8_t desired_leds = state->keyboard_leds_desired[state->active_output];

        if (state->keyboard_leds_actual[BOARD_ROLE] != desired_leds)
            set_keyboard_leds(desired_leds, state);
    }
}

void led_blinking_task(device_t *state) {
    const int blink_interval_us = 80000; /* 80 ms off, 80 ms on */
    static uint8_t leds;

    /* If there is no more blinking to be done, exit immediately */
    if (state->blinks_left == 0)
        return;

    /* We have some blinks left to do, check if they are due, exit if not */
    if ((time_us_32()) - state->last_led_change < blink_interval_us)
        return;

    /* Toggle the LED state */
    uint8_t new_led_state = toggle_led();

    /* Also keyboard leds (if it's connected locally) since on-board leds are not visible */
    leds = new_led_state * 0x07; /* Numlock, capslock, scrollock */

    if (state->keyboard_connected)
        set_keyboard_leds(leds, state);

    /* Decrement the counter and update the last-changed timestamp */
    state->blinks_left--;
    state->last_led_change = time_us_32();

    /* Restore LEDs in the last pass */
    if (state->blinks_left == 0)
        restore_leds(state);
}
