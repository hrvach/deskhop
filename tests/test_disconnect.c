#include "test.h"

TEST(keyboard_unplug) {
    key_input(1, 0, 1, HID_KEY_A);
    keyboard_tick();
    unplug(1, 0);
    keyboard_tick();
    CHECK(io.nkeys == 2 && !io.keys[1].modifier && !io.keys[1].keycode[0]);
}

static void two_keyboards(bool remove_first) {
    key_input(1, 0, 1, HID_KEY_A);
    keyboard_tick();
    mount_hid(3, MAX_INTERFACES - 1, HID_ITF_PROTOCOL_KEYBOARD);
    key_input(3, MAX_INTERFACES - 1, 2, HID_KEY_B);
    keyboard_tick();
    CHECK(io.keys[1].modifier == 3);
    if (remove_first)
        unplug(1, 0);
    else
        unplug(3, MAX_INTERFACES - 1);
    keyboard_tick();
    CHECK(io.nkeys == 3 && io.keys[2].modifier == (remove_first ? 2 : 1));
    CHECK(io.keys[2].keycode[0] == (remove_first ? HID_KEY_B : HID_KEY_A));
    CHECK(global_state.keyboard_connected && global_state.kbd_dev_addr == (remove_first ? 3 : 1));
    unplug(global_state.kbd_dev_addr, global_state.kbd_instance);
    keyboard_tick();
    CHECK(io.nkeys == 4 && !io.keys[3].modifier && !global_state.keyboard_connected);
}

TEST(unplug_first_keyboard) { two_keyboards(true); }
TEST(unplug_second_keyboard) { two_keyboards(false); }

TEST(keyboard_unplug_asleep) {
    key_input(1, 0, 1, HID_KEY_A);
    keyboard_tick();
    mount_hid(3, 3, HID_ITF_PROTOCOL_KEYBOARD);
    unplug(3, 3);
    keyboard_tick();
    CHECK(io.nkeys == 1);
    io.sleeping = true;
    unplug(1, 0);
    keyboard_tick();
    CHECK(!io.wakes && io.nkeys == 1);
    io.sleeping = false;
    keyboard_tick();
    CHECK(io.nkeys == 2 && !io.keys[1].modifier);
}

static void mouse_unplug(bool relative) {
    global_state.gaming_mode = relative;
    mouse_input(1, 3);
    mouse_tick();
    unplug(2, 1);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[0].buttons == 1 && !io.mice[1].buttons);
    CHECK(io.mice[1].mode == (relative ? RELATIVE : ABSOLUTE));
    CHECK(io.mice[1].x == (relative ? 0 : 103) && io.mice[1].y == (relative ? 0 : 42));
}

TEST(mouse_unplug_absolute) { mouse_unplug(false); }
TEST(mouse_unplug_relative) { mouse_unplug(true); }

TEST(unplug_unrelated_mouse) {
    mouse_input(1, 1);
    mouse_tick();
    mount_hid(3, 3, HID_ITF_PROTOCOL_MOUSE);
    unplug(3, 3);
    mouse_tick();
    CHECK(io.nmice == 1 && global_state.mouse_buttons == 1);
}

TEST(unplug_local_mouse_during_uart_drag) {
    mouse_report_t r = {.mode = RELATIVE, .buttons = 1};
    receive_packet(MOUSE_REPORT_MSG, &r, sizeof(r));
    mouse_tick();
    unplug(2, 1);
    mouse_tick();
    CHECK(io.nmice == 1 && global_state.mouse_buttons == 1);
}

TEST(reconnect_without_task_tick) {
    io.sleeping = true;
    key_input(1, 0, 0, 0);
    keyboard_tick();
    key_input(1, 0, 1, 0);
    mouse_input(1, 1);
    tud_umount_cb();
    tud_mount_cb();
    io.sleeping = false;
    keyboard_tick();
    mouse_tick();
    CHECK(!io.nkeys && !io.nmice);
    key_input(1, 0, 0, HID_KEY_A);
    mouse_input(0, 1);
    keyboard_tick();
    mouse_tick();
    CHECK(io.nkeys == 1 && io.keys[0].keycode[0] == HID_KEY_A && io.nmice == 1);
}

TEST(remount_full_queues) {
    hid_keyboard_report_t k = {.modifier = 1};
    mouse_report_t m = {.x = 2};
    hid_generic_pkt_t p = {.report_id = REPORT_ID_CONSUMER};
    while (queue_try_add(&global_state.kbd_queue, &k)) {}
    while (queue_try_add(&global_state.mouse_queue, &m)) {}
    while (queue_try_add(&global_state.hid_queue_out, &p)) {}
    key_input(1, 0, 0, 0);
    mouse_input(1, 1);
    tud_mount_cb();
    keyboard_tick();
    mouse_tick();
    CHECK(!io.nkeys && !io.nmice && queue_is_empty(&global_state.hid_queue_out));
}

TEST(unplug_one_of_two_dragging_mice) {
    mount_hid(3, 2, HID_ITF_PROTOCOL_MOUSE);
    mouse_input(1, 0);
    mouse_tick();
    hid_mouse_report_t other = {.buttons = 2};
    tuh_hid_report_received_cb(3, 2, (uint8_t *)&other, sizeof(other));
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].buttons == 3);
    unplug(3, 2);
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].buttons == 1);
    unplug(2, 1);
    mouse_tick();
    CHECK(io.nmice == 4 && !io.mice[3].buttons);
}

TEST(mouse_connected_until_last_unplug) {
    mount_hid(3, 2, HID_ITF_PROTOCOL_MOUSE);
    unplug(3, 2);
    mouse_input(1, 1);
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1);
    CHECK(global_state.mouse_connected);
    unplug(2, 1);
    CHECK(!global_state.mouse_connected);
}

TEST(composite_mouse_remains_connected) {
    mount_hid(3, 2, HID_ITF_PROTOCOL_NONE);
    CHECK(global_state.iface[2][2].mouse.is_found);
    unplug(2, 1);
    CHECK(global_state.mouse_connected);
    unplug(3, 2);
    CHECK(!global_state.mouse_connected);
}

TEST(same_button_on_two_mice) {
    mount_hid(3, 2, HID_ITF_PROTOCOL_MOUSE);
    mouse_input(1, 0);
    mouse_tick();
    hid_mouse_report_t other = {.buttons = 1};
    tuh_hid_report_received_cb(3, 2, (const uint8_t *)&other, sizeof(other));
    mouse_tick();
    unplug(3, 2);
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1);
    mouse_input(0, 0);
    mouse_tick();
    CHECK(io.nmice == 2 && !io.mice[1].buttons);
}

TEST(ignored_port_does_not_count_as_mouse) {
    global_state.config.enforce_ports = true;
    mount_hid(3, 2, HID_ITF_PROTOCOL_MOUSE);
    unplug(2, 1);
    CHECK(!global_state.mouse_connected);
}

TEST(unplug_shared_modifier_asleep) {
    mount_hid(3, 2, HID_ITF_PROTOCOL_KEYBOARD);
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, 0);
    keyboard_tick();
    key_input(3, 2, KEYBOARD_MODIFIER_LEFTCTRL, 0);
    keyboard_tick();
    io.sleeping = true;
    unplug(3, 2);
    keyboard_tick();
    CHECK(!io.wakes && queue_is_empty(&global_state.kbd_queue));
    unplug(1, 0);
    keyboard_tick();
    CHECK(!io.wakes);
    io.sleeping = false;
    keyboard_tick();
    CHECK(io.nkeys == 3 && !io.keys[2].modifier);
}
