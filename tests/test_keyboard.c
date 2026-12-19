#include "test.h"

TEST(keyboard_idle) {
    for (int i = 0; i < 37; i++) {
        key_input(1, 0, 0, 0);
        keyboard_tick();
    }
    CHECK(io.nkeys == 37 && global_state.last_activity[0] == 0);
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, HID_KEY_A);
    keyboard_tick();
    CHECK(io.keys[37].keycode[0] == HID_KEY_A && global_state.last_activity[0] == io.now);
}

TEST(keyboard_uart_idle) {
    hid_keyboard_report_t r = {0};
    receive_packet(KEYBOARD_REPORT_MSG, &r, sizeof(r));
    keyboard_tick();
    CHECK(io.nkeys == 1 && global_state.last_activity[0] == 0);
    r.keycode[5] = HID_KEY_A;
    receive_packet(KEYBOARD_REPORT_MSG, &r, sizeof(r));
    keyboard_tick();
    CHECK(io.keys[1].keycode[0] == HID_KEY_A && global_state.last_activity[0] == io.now);
}

TEST(keyboard_suspend_idle) {
    io.sleeping = true;
    for (int i = 0; i < 37; i++) {
        hid_keyboard_report_t r = {.reserved = i};
        queue_kbd_report(&r, &global_state);
        keyboard_tick();
        CHECK(!io.wakes && !io.nkeys && queue_is_empty(&global_state.kbd_queue));
    }
    io.sleeping = false;
    keyboard_tick();
    keyboard_tick();
    CHECK(io.nkeys == 1 && !io.keys[0].modifier && !io.keys[0].reserved);
}

TEST(keyboard_slots_and_modifiers) {
    for (unsigned i = 0; i < KEYS_IN_USB_REPORT + 8; ++i) {
        hid_keyboard_report_t r = {0};
        if (i < KEYS_IN_USB_REPORT)
            r.keycode[i] = HID_KEY_A;
        else
            r.modifier = 1u << (i - KEYS_IN_USB_REPORT);
        io.sleeping = true;
        queue_kbd_report(&r, &global_state);
        keyboard_tick();
        CHECK(io.wakes == i + 1 && io.nkeys == i);
        io.sleeping = false;
        keyboard_tick();
        CHECK(io.nkeys == i + 1 && !memcmp(&r, &io.keys[i], sizeof(r)));
    }
}

TEST(keyboard_retry_order) {
    io.sleeping = true;
    for (int i = 0; i < 6; ++i)
        key_input(1, 0, 0, 0);
    key_input(1, 0, 0, HID_KEY_A);
    key_input(1, 0, 0, 0);
    for (int i = 0; i < 7; ++i)
        keyboard_tick();
    CHECK(io.wakes == 1 && queue_get_level(&global_state.kbd_queue) == 2);
    io.sleeping = false;
    for (unsigned i = 0; i < 3; ++i) {
        io.busy[ITF_NUM_HID] = true;
        keyboard_tick();
        io.busy[ITF_NUM_HID] = false;
        io.fail = true;
        keyboard_tick();
        CHECK(io.nkeys == i);
        io.fail = false;
        keyboard_tick();
        CHECK(io.nkeys == i + 1 && io.keys[i].keycode[0] == (i == 1 ? HID_KEY_A : 0));
    }
}

TEST(keyboard_boot) {
    io.boot = true;
    key_input(1, 0, 1, HID_KEY_B);
    keyboard_tick();
    CHECK(io.nkeys == 1 && io.keys[0].modifier == 1 && io.keys[0].keycode[0] == HID_KEY_B);
}

TEST(resume_during_keyboard_tick) {
    io.sleeping = true;
    key_input(1, 0, 0, 0);
    keyboard_tick();
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTSHIFT, 0);
    io.resume_on_check = true;
    keyboard_tick();
    keyboard_tick();
    keyboard_tick();
    CHECK(io.nkeys == 2 && !io.keys[0].modifier && io.keys[1].modifier == KEYBOARD_MODIFIER_LEFTSHIFT);
}

TEST(keyboard_partial_release_and_repress) {
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, HID_KEY_A);
    keyboard_tick();
    io.sleeping = true;
    for (int i = 0; i < 3; ++i) {
        key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, 0);
        keyboard_tick();
    }
    CHECK(!io.wakes && io.nkeys == 1 && queue_is_empty(&global_state.kbd_queue));

    /* A was released during suspend. Pressing it again while releasing Ctrl
       is new input, not just another partial release. */
    key_input(1, 0, 0, HID_KEY_A);
    keyboard_tick();
    CHECK(io.wakes == 1);
    io.sleeping = false;
    io.fail = true;
    keyboard_tick();
    CHECK(io.nkeys == 1);
    io.fail = false;
    keyboard_tick();
    keyboard_tick();
    CHECK(io.nkeys == 3 && io.keys[1].modifier == KEYBOARD_MODIFIER_LEFTCTRL && !io.keys[1].keycode[0]);
    CHECK(!io.keys[2].modifier && io.keys[2].keycode[0] == HID_KEY_A);
}

TEST(empty_peer_reports_while_local_ctrl_held) {
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, 0);
    keyboard_tick();
    io.sleeping = true;
    hid_keyboard_report_t remote = {0};
    for (int i = 0; i < 3; ++i) {
        receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
        keyboard_tick();
    }
    CHECK(!io.wakes && queue_is_empty(&global_state.kbd_queue));

    remote.keycode[0] = HID_KEY_A;
    receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
    keyboard_tick();
    CHECK(io.wakes == 1);
    io.sleeping = false;
    keyboard_tick();
    CHECK(io.nkeys == 2 && io.keys[1].modifier == KEYBOARD_MODIFIER_LEFTCTRL);
    CHECK(io.keys[1].keycode[0] == HID_KEY_A);
}

TEST(empty_local_report_while_peer_key_held) {
    hid_keyboard_report_t remote = {.keycode = {HID_KEY_B}};
    receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
    keyboard_tick();
    io.sleeping = true;
    key_input(1, 0, 0, 0);
    keyboard_tick();
    CHECK(!io.wakes && queue_is_empty(&global_state.kbd_queue));
    io.sleeping = false;
    keyboard_tick();
    CHECK(io.nkeys == 1);
}
