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
#include <math.h>

#define MACOS_SWITCH_MOVE_X 10
#define MACOS_SWITCH_MOVE_COUNT 5
#define ACCEL_POINTS 7

uint16_t get_jump_threshold(output_t *output, enum screen_pos_e direction) {
    const uint16_t NO_JUMP_THRESHOLD = 0;

    /* If on non-main local screen, every possible switch is local */
    if (output->screen_index > 1)
        return NO_JUMP_THRESHOLD;

    /* If on main screen but going away from the border, switch is local */
    if (output->pos == direction && output->screen_index == 1)
        return NO_JUMP_THRESHOLD;

    /* ... in all other cases, switch is non-local (jump to another pc) */
    return global_state.config.jump_threshold;
}

/* Check if our upcoming mouse movement would result in having to switch outputs */
enum screen_pos_e is_screen_switch_needed(output_t *output, int position, int offset) {
    enum screen_pos_e direction = (offset < 0) ? LEFT : RIGHT;

    /* No position offset implies no switch needed. */
    if (offset == 0)
        return NONE;

    /* Local switches (virtual desktop changes) have no gap, only cross-output jumps use threshold */
    uint16_t threshold = get_jump_threshold(output, direction);

    if (position + offset < MIN_SCREEN_COORD - threshold)
        return LEFT;

    if (position + offset > MAX_SCREEN_COORD + threshold)
        return RIGHT;

    return NONE;
}

/* Move mouse coordinate 'position' by 'offset', but don't fall off the screen */
int32_t move_and_keep_on_screen(int position, int offset) {
    /* Lowest we can go is 0 */
    if (position + offset < MIN_SCREEN_COORD)
        return MIN_SCREEN_COORD;

    /* Highest we can go is MAX_SCREEN_COORD */
    else if (position + offset > MAX_SCREEN_COORD)
        return MAX_SCREEN_COORD;

    /* We're still on screen, all good */
    return position + offset;
}

/* Implement basic mouse acceleration based on actual 2D movement magnitude.
   Returns the acceleration factor to apply to both x and y components. */
float calculate_mouse_acceleration_factor(int32_t offset_x, int32_t offset_y) {
    const struct curve {
        int value;
        float factor;
    } acceleration[ACCEL_POINTS] = {
                   // 4 |                                        *
        {2, 1},    //   |                                  *
        {5, 1.1},  // 3 |
        {15, 1.4}, //   |                       *
        {30, 1.9}, // 2 |                *
        {45, 2.6}, //   |        *
        {60, 3.4}, // 1 |  *
        {70, 4.0}, //    -------------------------------------------
    };             //        10    20    30    40    50    60    70

    if (offset_x == 0 && offset_y == 0)
        return 1.0;

    if (!global_state.config.enable_acceleration)
        return 1.0;

    /* Convert before squaring: HID axes can be signed 32-bit values. */
    const float x = offset_x, y = offset_y;
    const float movement_magnitude = sqrtf(x * x + y * y);

    if (movement_magnitude <= acceleration[0].value)
        return acceleration[0].factor;

    if (movement_magnitude >= acceleration[ACCEL_POINTS-1].value)
        return acceleration[ACCEL_POINTS-1].factor;

    const struct curve *lower = NULL;
    const struct curve *upper = NULL;

    for (int i = 0; i < ACCEL_POINTS-1; i++) {
        if (movement_magnitude < acceleration[i + 1].value) {
            lower = &acceleration[i];
            upper = &acceleration[i + 1];
            break;
        }
    }

    // Should never happen, but just in case
    if (lower == NULL || upper == NULL)
        return 1.0;

    const float interpolation_pos = (movement_magnitude - lower->value) /
                                  (upper->value - lower->value);

    return lower->factor + interpolation_pos * (upper->factor - lower->factor);
}

static int scaled_offset(int32_t delta, float acceleration, int32_t speed) {
    /* Enough to cross the screen and the largest jump threshold. Clamp before
       converting to int so adding the current position also stays in range. */
    const int limit = MAX_SCREEN_COORD - MIN_SCREEN_COORD + UINT16_MAX + 1;
    float offset = delta * acceleration * speed;
    if (offset > limit)
        return limit;
    if (offset < -limit)
        return -limit;
    return (int)roundf(offset);
}

/* Returns LEFT if need to jump left, RIGHT if right, NONE otherwise */
enum screen_pos_e update_mouse_position(device_t *state, mouse_values_t *values) {
    output_t *current    = &state->config.output[state->active_output];
    uint8_t reduce_speed = 0;

    /* Check if we are configured to move slowly */
    if (state->mouse_zoom)
        reduce_speed = MOUSE_ZOOM_SCALING_FACTOR;

    /* Calculate movement */
    float acceleration_factor = calculate_mouse_acceleration_factor(values->move_x, values->move_y);
    int offset_x = scaled_offset(values->move_x, acceleration_factor, current->speed_x >> reduce_speed);
    int offset_y = scaled_offset(values->move_y, acceleration_factor, current->speed_y >> reduce_speed);

    /* Determine if our upcoming movement would stay within the screen */
    enum screen_pos_e switch_direction = is_screen_switch_needed(current, state->pointer_x, offset_x);

    /* Update movement */
    state->pointer_x = move_and_keep_on_screen(state->pointer_x, offset_x);
    state->pointer_y = move_and_keep_on_screen(state->pointer_y, offset_y);

    return switch_direction;
}

static uint8_t local_mouse_mode(const device_t *state) {
    return (state->relative_mouse || state->gaming_mode) ? RELATIVE : ABSOLUTE;
}

uint8_t combined_mouse_buttons(const device_t *state, uint8_t mode) {
    uint8_t buttons = state->remote_buttons[mode];
    if (mode == local_mouse_mode(state)) {
        for (uint8_t i = 0; i < MAX_INTERFACES; ++i)
            buttons |= state->physical_buttons[i] & ~state->held_at_switch[i];
    }
    return buttons;
}

/* If we are active output, queue packet to mouse queue, else send them through UART */
void output_mouse_report(mouse_report_t *report, device_t *state) {
    if (report->mode != ABSOLUTE && report->mode != RELATIVE)
        return;

    /* Relative movement also updates pointer_x/y, but must not move a later
       absolute release. Keep this snapshot in output order, including UART. */
    if (report->mode == ABSOLUTE) {
        state->last_absolute_x = report->x;
        state->last_absolute_y = report->y;
    }
    state->output_buttons[report->mode] = report->buttons;
    state->mouse_buttons = state->output_buttons[ABSOLUTE] | state->output_buttons[RELATIVE];
    if (CURRENT_BOARD_IS_ACTIVE_OUTPUT) {
        queue_mouse_report(report, state);
        state->last_activity[BOARD_ROLE] = time_us_64();
    } else {
        queue_packet((uint8_t *)report, MOUSE_REPORT_MSG, MOUSE_REPORT_LENGTH);
    }
}

/* Calculate and return Y coordinate when moving from screen out_from to screen out_to */
int16_t scale_y_coordinate(int screen_from, int screen_to, device_t *state) {
    output_t *from = &state->config.output[screen_from];
    output_t *to   = &state->config.output[screen_to];

    int size_to   = to->border.bottom - to->border.top;
    int size_from = from->border.bottom - from->border.top;

    /* If sizes match, there is nothing to do */
    if (size_from == size_to)
        return state->pointer_y;

    /* Moving from smaller ==> bigger screen
       y_a = top + (((bottom - top) * y_b) / HEIGHT) */

    if (size_from > size_to) {
        return to->border.top + ((size_to * state->pointer_y) / MAX_SCREEN_COORD);
    }

    /* Moving from bigger ==> smaller screen
       y_b = ((y_a - top) * HEIGHT) / (bottom - top) */

    if (state->pointer_y < from->border.top)
        return MIN_SCREEN_COORD;

    if (state->pointer_y > from->border.bottom)
        return MAX_SCREEN_COORD;

    return ((state->pointer_y - from->border.top) * MAX_SCREEN_COORD) / size_from;
}

void switch_to_another_pc(
    device_t *state, output_t *output, int output_to, int direction) {
    uint8_t *mouse_park_pos = &state->config.output[state->active_output].mouse_park_pos;

    int16_t mouse_y = (*mouse_park_pos == 0) ? MIN_SCREEN_COORD : /* Top */
                      (*mouse_park_pos == 1) ? MAX_SCREEN_COORD : /* Bottom */
                                               state->pointer_y;  /* Previous */

    mouse_report_t hidden_pointer = {.y = mouse_y, .x = MAX_SCREEN_COORD};

    output_mouse_report(&hidden_pointer, state);
    set_active_output(state, output_to);
    state->pointer_x = (direction == LEFT) ? MAX_SCREEN_COORD : MIN_SCREEN_COORD;
    state->pointer_y = scale_y_coordinate(output->number, 1 - output->number, state);
}

void switch_virtual_desktop_macos(device_t *state, int direction) {
    /*
     * Fix for MACOS: Before sending new absolute report setting X to 0:
     * 1. Move the cursor to the edge of the screen directly in the middle to handle screens
     *    of different heights
     * 2. Send relative mouse movement one or two pixels in the direction of movement to get
     *    the cursor onto the next screen
     */
    mouse_report_t edge_position = {
        .x = (direction == LEFT) ? MIN_SCREEN_COORD : MAX_SCREEN_COORD,
        .y = MAX_SCREEN_COORD / 2,
        .mode = ABSOLUTE,
        .buttons = state->output_buttons[ABSOLUTE],
    };

    uint16_t move = (direction == LEFT) ? -MACOS_SWITCH_MOVE_X : MACOS_SWITCH_MOVE_X;
    mouse_report_t move_relative_one = {
        .x = move,
        .mode = RELATIVE,
        /* Force buttons to 0 for relative movement to avoid duplicating the button 
           press state, which would leave the relative HID mouse permanently stuck 
           down if the user is dragging an item while switching desktops. */
        .buttons = 0,
    };

    output_mouse_report(&edge_position, state);

    /* Once doesn't seem reliable enough, do it a few times */
    for (int i = 0; i < MACOS_SWITCH_MOVE_COUNT; i++)
        output_mouse_report(&move_relative_one, state);
}

void switch_virtual_desktop(device_t *state, output_t *output, int new_index, int direction) {
    switch (output->os) {
        case MACOS:
            switch_virtual_desktop_macos(state, direction);
            break;

        case WINDOWS:
            /* TODO: Switch to relative-only if index > 1, but keep tabs to switch back */
            state->relative_mouse = (new_index > 1);
            release_inactive_mouse_mode(state);
            break;

        case LINUX:
        case ANDROID:
        case OTHER:
            /* Linux should treat all desktops as a single virtual screen, so you should leave
            screen_count at 1 and it should just work */
            break;
    }

    state->pointer_x       = (direction == RIGHT) ? MIN_SCREEN_COORD : MAX_SCREEN_COORD;
    output->screen_index = new_index;
}

/*                               BORDER
                                   |
       .---------.    .---------.  |  .---------.    .---------.    .---------.
      ||    B2   ||  ||    B1   || | ||    A1   ||  ||    A2   ||  ||    A3   ||   (output, index)
      ||  extra  ||  ||   main  || | ||   main  ||  ||  extra  ||  ||  extra  ||   (main or extra)
       '---------'    '---------'  |  '---------'    '---------'    '---------'
          )___(          )___(     |     )___(          )___(          )___(
*/
void do_screen_switch(device_t *state, int direction) {
    output_t *output = &state->config.output[state->active_output];

    /* No switching allowed if explicitly disabled or in gaming mode */
    if (state->switch_lock || state->gaming_mode)
        return;

    /* We want to jump in the direction of the other computer */
    if (output->pos != direction) {
        if (output->screen_index == 1) { /* We are at the border -> switch outputs */
            /* A hotkey hides held buttons from the host, not from the border lock. */
            if (state->mouse_buttons)
                return;
            for (uint8_t i = 0; i < MAX_INTERFACES; ++i) {
                if (state->physical_buttons[i])
                    return;
            }

            switch_to_another_pc(state, output, 1 - state->active_output, direction);
        }
        /* If here, this output has multiple desktops and we are not on the main one */
        else
            switch_virtual_desktop(state, output, output->screen_index - 1, direction);
    }

    /* We want to jump away from the other computer, only possible if there is another screen to jump to */
    else if (output->screen_index < output->screen_count)
        switch_virtual_desktop(state, output, output->screen_index + 1, direction);
}

static inline bool extract_value(bool uses_id, int32_t *dst, report_val_t *src, uint8_t *raw_report, int len) {
    if (len <= uses_id || (uses_id && *raw_report != src->report_id))
        return false;

    return get_report_value(raw_report + uses_id, len - uses_id, src, dst);
}

/* Return whether this report actually contains button data. */
static bool extract_report_values(uint8_t *raw_report, int len, mouse_values_t *values, hid_interface_t *iface) {
    /* Interpret values depending on the current protocol used. */
    if (iface->protocol == HID_PROTOCOL_BOOT) {
        /* Boot mice must send buttons, X and Y. Wheel and pan are optional. */
        if (len < (int)offsetof(hid_mouse_report_t, wheel))
            return false;
        hid_mouse_report_t mouse_report = {0};
        memcpy(&mouse_report, raw_report, TU_MIN((size_t)len, sizeof(mouse_report)));
        values->move_x  = mouse_report.x;
        values->move_y  = mouse_report.y;
        values->wheel   = mouse_report.wheel;
        values->pan     = mouse_report.pan;
        values->buttons = mouse_report.buttons;
        return true;
    }
    mouse_t *mouse = &iface->mouse;
    bool uses_id = iface->uses_report_id;

    extract_value(uses_id, &values->move_x, &mouse->move_x, raw_report, len);
    extract_value(uses_id, &values->move_y, &mouse->move_y, raw_report, len);
    extract_value(uses_id, &values->wheel, &mouse->wheel, raw_report, len);
    extract_value(uses_id, &values->pan, &mouse->pan, raw_report, len);

    return extract_value(uses_id, &values->buttons, &mouse->buttons, raw_report, len);
}

mouse_report_t create_mouse_report(device_t *state, mouse_values_t *values) {
    mouse_report_t mouse_report = {
        .buttons = values->buttons,
        .x       = state->pointer_x,
        .y       = state->pointer_y,
        .wheel   = values->wheel,
        .pan     = values->pan,
        .mode    = local_mouse_mode(state),
    };

    /* Workaround for Windows multiple desktops */
    if (mouse_report.mode == RELATIVE) {
        /* Match the logical range of the relative mouse descriptor. */
        mouse_report.x = TU_MAX(-INT16_MAX, TU_MIN(values->move_x, INT16_MAX));
        mouse_report.y = TU_MAX(-INT16_MAX, TU_MIN(values->move_y, INT16_MAX));
    }

    return mouse_report;
}

/* A release cannot introduce a cached physical press on a different mode. */
static void send_button_change(device_t *state, uint8_t mode, uint8_t buttons) {
    buttons &= state->output_buttons[mode];
    if (state->output_buttons[mode] == buttons)
        return;

    mouse_report_t report = {.mode = mode, .buttons = buttons};
    if (mode == ABSOLUTE) {
        report.x = state->last_absolute_x;
        report.y = state->last_absolute_y;
    }
    output_mouse_report(&report, state);
}

/* Release local buttons on the old HID interface before the next movement. */
void release_inactive_mouse_mode(device_t *state) {
    uint8_t old_mode = local_mouse_mode(state) == RELATIVE ? ABSOLUTE : RELATIVE;
    send_button_change(state, old_mode, state->remote_buttons[old_mode]);
}

void disconnect_mouse(device_t *state, uint8_t instance) {
    if (instance >= MAX_INTERFACES)
        return;

    state->held_at_switch[instance] = 0;
    if (!state->physical_buttons[instance])
        return;

    state->physical_buttons[instance] = 0;
    uint8_t mode = local_mouse_mode(state);
    send_button_change(state, mode, combined_mouse_buttons(state, mode));
}

void release_remote_mouse_buttons(device_t *state) {
    for (uint8_t mode = ABSOLUTE; mode <= RELATIVE; ++mode) {
        if (!state->remote_buttons[mode])
            continue;

        state->remote_buttons[mode] = 0;
        send_button_change(state, mode, combined_mouse_buttons(state, mode));
    }
}

/* On an output switch only the old host needs a release, never the peer. */
void release_mouse_buttons(device_t *state) {
    memset(state->remote_buttons, 0, sizeof(state->remote_buttons));
    if (CURRENT_BOARD_IS_ACTIVE_OUTPUT) {
        send_button_change(state, ABSOLUTE, 0);
        send_button_change(state, RELATIVE, 0);
    } else {
        memset(state->output_buttons, 0, sizeof(state->output_buttons));
        state->mouse_buttons = 0;
    }
}

void process_mouse_report(uint8_t *raw_report, int len, uint8_t itf, hid_interface_t *iface) {
    mouse_values_t values = {0};
    device_t *state = &global_state;

    if (itf >= MAX_INTERFACES)
        return;

    bool has_buttons = extract_report_values(raw_report, len, &values, iface);
    bool moved = values.move_x || values.move_y || values.wheel || values.pan;
    if (!has_buttons && !moved)
        return; // No usable input: don't replay cached buttons after a mode change.

    if (has_buttons) {
        state->physical_buttons[itf] = values.buttons;
        state->held_at_switch[itf] &= values.buttons;
    }
    uint8_t mode = local_mouse_mode(state);
    values.buttons = combined_mouse_buttons(state, mode);

    /* If nothing changed, don't send a report. This prevents composite keyboards
       (e.g. QMK) that expose a mouse HID interface from generating spurious
       absolute position reports when they send zero-movement mouse reports during
       keyboard events. */
    if (!moved && values.buttons == state->output_buttons[mode]) {
        return;
    }

    /* Calculate and update mouse pointer movement. */
    enum screen_pos_e switch_direction = update_mouse_position(state, &values);

    /* Create the report for the output PC based on the updated values */
    mouse_report_t report = create_mouse_report(state, &values);

    /* Move the mouse, depending where the output is supposed to go */
    output_mouse_report(&report, state);

    /* We use the mouse to switch outputs, if switch_direction is LEFT or RIGHT */
    if (switch_direction != NONE)
        do_screen_switch(state, switch_direction);
}

/* ==================================================== *
 * Mouse Queue Section
 * ==================================================== */

/* The two mouse interfaces have independent button states. Only the USB
   device core accesses these reports and the deferred release order. */
static mouse_report_t last_mouse_report[2];
static uint8_t release_order[2];
static uint8_t release_count;

void reset_mouse_queue(device_t *state) {
    mouse_report_t report;
    memset(last_mouse_report, 0, sizeof(last_mouse_report));
    /* No absolute position has been sent yet, not even (0, 0). */
    last_mouse_report[ABSOLUTE].mode = RELATIVE;
    release_count = 0;
    while (queue_try_remove(&state->mouse_queue, &report)) {}
}

static bool mouse_report_is_idle(const mouse_report_t *report, const mouse_report_t *last) {
    /* Held buttons are not new input, even when another button is released. */
    if ((report->buttons & ~last->buttons) || report->wheel || report->pan)
        return false;

    if (report->mode == RELATIVE)
        return !report->x && !report->y;

    return last->mode == ABSOLUTE && report->x == last->x && report->y == last->y;
}

/* Keep one final snapshot per interface if the USB queue fills. Flush in
   arrival order; a newer snapshot of the same interface replaces the old one. */
static void enqueue_mouse(device_t *state, const mouse_report_t *report) {
    mouse_report_t *pending = state->pending_mouse;

    critical_section_enter_blocking(&state->input_lock);
    uint8_t count = state->mouse_overflow;
    while (count && queue_try_add(&state->mouse_queue, pending)) {
        if (--count)
            pending[0] = pending[1];
    }

    if (report && state->tud_connected && (count || !queue_try_add(&state->mouse_queue, report))) {
        /* Synthetic movement is expendable. Never displace the other
           interface's button state, or replay an old relative delta. */
        if (!(report->mode & MOUSE_MODE_SCREENSAVER)) {
            uint8_t keep = 0;
            for (uint8_t i = 0; i < count; ++i) {
                if (pending[i].mode != report->mode)
                    pending[keep++] = pending[i];
            }
            pending[keep] = *report;
            count = keep + 1;
        }
    }
    state->mouse_overflow = count;
    critical_section_exit(&state->input_lock);
}

void process_mouse_queue_task(device_t *state) {
    mouse_report_t report;

    if (!state->tud_connected)
        return;

    enqueue_mouse(state, NULL);
    bool suspended = tud_suspended();
    if (release_count && !suspended) {
        report = last_mouse_report[release_order[0]];
    } else if (!queue_try_peek(&state->mouse_queue, &report)) {
        return;
    }

    bool synthetic = report.mode & MOUSE_MODE_SCREENSAVER;
    report.mode &= ~MOUSE_MODE_SCREENSAVER;
    if ((synthetic && suspended) || (report.mode != ABSOLUTE && report.mode != RELATIVE)) {
        queue_try_remove(&state->mouse_queue, &report);
        return;
    }

    mouse_report_t *last = &last_mouse_report[report.mode];
    if (suspended) {
        if (!mouse_report_is_idle(&report, last)) {
            tud_remote_wakeup();
        } else if (queue_try_remove(&state->mouse_queue, &report) && last->buttons != report.buttons) {
            /* Coalesce partial releases, retaining the first slot for each mode.
               The next press is compared with this updated button state. */
            *last = report;
            if (release_count < ARRAY_SIZE(release_order) && !memchr(release_order, report.mode, release_count))
                release_order[release_count++] = report.mode;
        }
        return;
    }

    /* The keyboard interface cannot carry absolute mouse reports in boot mode. */
    if (report.mode != ABSOLUTE || tud_hid_n_get_protocol(ITF_NUM_HID) != HID_PROTOCOL_BOOT) {
        if (!tud_mouse_report(report.mode, report.buttons, report.x, report.y, report.wheel, report.pan))
            return;
        *last = report;
    }

    if (release_count) {
        if (--release_count)
            release_order[0] = release_order[1];
    } else {
        queue_try_remove(&state->mouse_queue, &report);
    }
}

void queue_mouse_report(mouse_report_t *report, device_t *state) {
    /* The overflow buffer tracks exactly the two supported HID modes. */
    if ((report->mode & ~MOUSE_MODE_SCREENSAVER) > RELATIVE)
        return;

    enqueue_mouse(state, report);
}
