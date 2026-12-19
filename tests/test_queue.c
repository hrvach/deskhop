#include "test.h"

static void fill_keys(unsigned count) {
    hid_keyboard_report_t down = {.modifier = KEYBOARD_MODIFIER_LEFTCTRL, .keycode = {HID_KEY_A}};
    for (unsigned i = 0; i < count; i++)
        queue_kbd_report(&down, &global_state);
}

static void fill_drag(unsigned count) {
    mouse_report_t down = {.mode = RELATIVE, .buttons = 3, .x = 1};
    for (unsigned i = 0; i < count; i++)
        queue_mouse_report(&down, &global_state);
}

static void drain_keys(void) {
    for (int i = 0; i < KBD_QUEUE_LENGTH + 4; ++i)
        keyboard_tick();
    CHECK(io.nkeys && queue_is_empty(&global_state.kbd_queue));
}

static void drain_mouse(void) {
    for (int i = 0; i < MOUSE_QUEUE_LENGTH + 4; ++i)
        mouse_tick();
    CHECK(io.nmice && queue_is_empty(&global_state.mouse_queue));
}

TEST(keyboard_release_full) {
    fill_keys(KBD_QUEUE_LENGTH);
    key_input(1, 0, 0, 0);
    drain_keys();
    CHECK(io.keys[0].modifier && !io.keys[io.nkeys - 1].modifier);
}

TEST(keyboard_partial_release_last_slot) {
    fill_keys(KBD_QUEUE_LENGTH - 1);
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, 0);
    drain_keys();
    CHECK(io.keys[io.nkeys - 1].modifier == KEYBOARD_MODIFIER_LEFTCTRL);
    CHECK(!io.keys[io.nkeys - 1].keycode[0]);
}

TEST(keyboard_partial_release_overflow) {
    fill_keys(KBD_QUEUE_LENGTH + 4);
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, 0);
    drain_keys();
    CHECK(io.keys[io.nkeys - 1].modifier && !io.keys[io.nkeys - 1].keycode[0]);
}

TEST(keyboard_repress_after_overflow) {
    fill_keys(KBD_QUEUE_LENGTH);
    key_input(1, 0, 0, 0);
    keyboard_tick();
    key_input(1, 0, 0, HID_KEY_B);
    drain_keys();
    CHECK(io.nkeys >= 3 && !io.keys[io.nkeys - 2].modifier && !io.keys[io.nkeys - 2].keycode[0]);
    CHECK(io.keys[io.nkeys - 1].keycode[0] == HID_KEY_B);
}

TEST(mouse_release_full) {
    fill_drag(MOUSE_QUEUE_LENGTH);
    mouse_report_t up = {.mode = RELATIVE};
    queue_mouse_report(&up, &global_state);
    drain_mouse();
    CHECK(io.mice[0].buttons && !io.mice[io.nmice - 1].buttons);
}

TEST(mouse_partial_release_last_slot) {
    fill_drag(MOUSE_QUEUE_LENGTH - 1);
    mouse_report_t up = {.mode = RELATIVE, .buttons = 2};
    queue_mouse_report(&up, &global_state);
    drain_mouse();
    CHECK(io.mice[io.nmice - 1].buttons == 2);
}

TEST(mouse_release_after_pong_overflow) {
    fill_drag(MOUSE_QUEUE_LENGTH - 1);
    global_state.config.output[0].screensaver = (screensaver_t){.mode = PONG};
    screensaver_task(&global_state);
    mouse_report_t up = {.mode = RELATIVE};
    queue_mouse_report(&up, &global_state);
    drain_mouse();
    CHECK(io.mice[io.nmice - 1].mode == RELATIVE && !io.mice[io.nmice - 1].buttons);
}

TEST(mouse_overflow_both_interfaces) {
    fill_drag(MOUSE_QUEUE_LENGTH);
    mouse_report_t next[] = {
        {.mode = RELATIVE, .buttons = 1, .x = 5},
        {.mode = ABSOLUTE, .buttons = 2, .x = 37},
        {.mode = RELATIVE},
        {.mode = ABSOLUTE | MOUSE_MODE_SCREENSAVER, .x = 4},
    };
    for (size_t i = 0; i < ARRAY_SIZE(next); ++i)
        queue_mouse_report(&next[i], &global_state);
    drain_mouse();
    CHECK(io.nmice >= 3);
    mouse_report_t a = io.mice[io.nmice - 2], b = io.mice[io.nmice - 1];
    CHECK(a.mode == ABSOLUTE && a.buttons == 2 && a.x == 37);
    CHECK(b.mode == RELATIVE && !b.buttons && !b.x && !b.wheel);
}

TEST(mouse_overflow_while_endpoint_busy) {
    io.busy[ITF_NUM_HID_REL_M] = true;
    fill_drag(MOUSE_QUEUE_LENGTH + 1);
    mouse_report_t release = {.mode = RELATIVE, .buttons = 1};
    queue_mouse_report(&release, &global_state);
    mouse_tick();
    CHECK(!io.nmice);
    io.busy[ITF_NUM_HID_REL_M] = false;
    drain_mouse();
    CHECK(io.mice[io.nmice - 1].buttons == 1 && !io.mice[io.nmice - 1].x);
}
