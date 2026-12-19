#include "test.h"

static void toggle(void) {
    key_input(1, 0, HOTKEY_MODIFIER, HOTKEY_TOGGLE);
}

static void select_output(uint8_t output) {
    receive_packet(OUTPUT_SELECT_MSG, &output, sizeof(output));
}

TEST(hotkey_release_old_output) {
    mouse_input(1, 5);
    mouse_tick();
    toggle();
    mouse_tick();
    CHECK(global_state.active_output == OUTPUT_B && io.nmice == 2);
    CHECK(!io.mice[1].buttons && io.mice[1].x == 105 && io.mice[1].y == 42);
}

TEST(remote_hotkey_relative) {
    mouse_report_t r = {.mode = RELATIVE, .buttons = 2, .x = 10};
    receive_packet(MOUSE_REPORT_MSG, &r, sizeof(r));
    mouse_tick();
    select_output(OUTPUT_B);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].mode == RELATIVE && !io.mice[1].buttons && !io.mice[1].x);
}

TEST(locked_or_unchanged_output) {
    global_state.switch_lock = true;
    mouse_input(1, 5);
    mouse_tick();
    toggle();
    select_output(OUTPUT_A);
    mouse_tick();
    CHECK(global_state.active_output == OUTPUT_A && io.nmice == 1 && global_state.mouse_buttons);
}

TEST(idle_switch) {
    toggle();
    mouse_tick();
    CHECK(global_state.active_output == OUTPUT_B && !io.nmice);
}

TEST(held_button_not_replayed_to_uart) {
    mouse_input(1, 0);
    mouse_tick();
    toggle();
    mouse_tick();
    uart_packet_t p;
    CHECK(queue_try_remove(&global_state.uart_tx_queue, &p) && p.type == OUTPUT_SELECT_MSG);
    mouse_input(1, 0);
    CHECK(queue_is_empty(&global_state.uart_tx_queue));
    mouse_input(1, 1);
    CHECK(queue_try_remove(&global_state.uart_tx_queue, &p) && p.type == MOUSE_REPORT_MSG && !p.data[0]);
    mouse_input(0, 0);
    mouse_input(1, 0);
    CHECK(queue_try_remove(&global_state.uart_tx_queue, &p) && p.data[0] == 1);
}

TEST(held_button_not_replayed_to_local) {
    global_state.active_output = OUTPUT_B;
    mouse_input(1, 2);
    select_output(OUTPUT_A);
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(!io.wakes && !io.nmice && queue_is_empty(&global_state.mouse_queue));
    mouse_input(1, 0);
    mouse_tick();
    CHECK(io.wakes == 1);
}

TEST(held_button_independent_second_button) {
    global_state.active_output = OUTPUT_B;
    mouse_input(1, 0);
    toggle();
    mouse_input(3, 0);
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 2);
    mouse_input(2, 0);
    mouse_input(3, 0);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].buttons == 3);
}

TEST(replug_after_switch) {
    global_state.active_output = OUTPUT_B;
    mouse_input(1, 0);
    select_output(OUTPUT_A);
    unplug(2, 1);
    mount_hid(2, 1, HID_ITF_PROTOCOL_MOUSE);
    mouse_input(1, 0);
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1);
}

TEST(movement_only_report_does_not_unmask_button) {
    global_state.active_output = OUTPUT_B;
    mouse_input(1, 0);
    select_output(OUTPUT_A);

    /* Separate report IDs for motion and buttons on one interface. */
    hid_interface_t *iface = &global_state.iface[1][1];
    iface->uses_report_id = true;
    iface->mouse.buttons.report_id = 2;
    iface->mouse.move_x.report_id = 1;
    iface->report_handler[1] = iface->report_handler[2] = REPORT_RECEIVER_MOUSE;
    uint8_t motion[] = {1, 0, 1, 0, 0, 0};
    uint8_t held[] = {2, 1, 0, 0, 0, 0};
    tuh_hid_report_received_cb(2, 1, motion, sizeof(motion));
    mouse_tick();
    tuh_hid_report_received_cb(2, 1, held, sizeof(held));
    mouse_tick();
    CHECK(io.nmice == 1 && !io.mice[0].buttons && io.mice[0].x == 101);
}

static void switch_and_forward(bool offline) {
    global_state.board_role = OUTPUT_B;
    global_state.active_output = OUTPUT_B;
    hid_keyboard_report_t ctrl = {.modifier = KEYBOARD_MODIFIER_LEFTCTRL};
    receive_packet(KEYBOARD_REPORT_MSG, &ctrl, sizeof(ctrl));
    keyboard_tick();
    CHECK(io.nkeys == 1 && io.keys[0].modifier);
    if (offline)
        tud_umount_cb();
    select_output(OUTPUT_A);
    if (offline)
        tud_mount_cb();
    key_input(1, 0, 0, HID_KEY_B);
    uart_packet_t packet;
    CHECK(queue_try_remove(&global_state.uart_tx_queue, &packet));
    CHECK(packet.type == KEYBOARD_REPORT_MSG && packet.data[2] == HID_KEY_B);
    CHECK(packet.data[0] == 0);
}

TEST(switch_offline) { switch_and_forward(true); }
TEST(switch_online) { switch_and_forward(false); }

TEST(held_button_blocks_return_at_border) {
    global_state.pointer_x = MAX_SCREEN_COORD;
    mouse_input(1, 0);
    mouse_tick();
    toggle();
    mouse_tick();
    mouse_input(1, 1);
    CHECK(global_state.active_output == OUTPUT_B);
    mouse_input(0, 0);
    mouse_input(0, 1);
    CHECK(global_state.active_output == OUTPUT_A);
}

TEST(late_uart_mouse_after_hotkey) {
    mouse_report_t r = {.mode = ABSOLUTE, .x = 110, .y = 42, .buttons = 1};
    receive_packet(MOUSE_REPORT_MSG, &r, sizeof(r));
    mouse_tick();
    toggle();
    mouse_tick();
    CHECK(global_state.active_output == OUTPUT_B && io.nmice == 2 && !io.mice[1].buttons);

    /* Already in flight when the hotkey was pressed. */
    ++r.x;
    ++io.now;
    receive_packet(MOUSE_REPORT_MSG, &r, sizeof(r));
    mouse_tick();
    CHECK(io.nmice == 2 && !global_state.mouse_buttons && global_state.pointer_x == 110);
    CHECK(global_state.last_activity[OUTPUT_A] < io.now);
    select_output(OUTPUT_A);
    receive_packet(MOUSE_REPORT_MSG, &r, sizeof(r));
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].buttons == 1);
}

TEST(two_mice_held_at_switch) {
    mount_hid(3, 2, HID_ITF_PROTOCOL_MOUSE);
    global_state.active_output = OUTPUT_B;
    mouse_input(1, 0);
    hid_mouse_report_t other = {0};
    tuh_hid_report_received_cb(3, 2, (uint8_t *)&other, sizeof(other));
    select_output(OUTPUT_A);
    mouse_input(1, 1);
    mouse_tick();
    CHECK(io.nmice == 1 && !io.mice[0].buttons);

    /* The same button on the second mouse is a new press. */
    other.buttons = 1;
    tuh_hid_report_received_cb(3, 2, (uint8_t *)&other, sizeof(other));
    mouse_tick();
    mouse_input(0, 0);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].buttons == 1);
    unplug(3, 2);
    mouse_tick();
    CHECK(io.nmice == 3 && !io.mice[2].buttons);
}

TEST(short_field_does_not_unmask_button) {
    global_state.active_output = OUTPUT_B;
    hid_interface_t *iface = &global_state.iface[1][1];
    iface->uses_report_id = true;
    iface->report_handler[1] = REPORT_RECEIVER_MOUSE;
    iface->mouse.buttons.report_id = iface->mouse.move_x.report_id = 1;
    iface->mouse.buttons.offset = 8;
    iface->mouse.buttons.size = 16;
    iface->mouse.move_x.offset = 0;
    uint8_t held[] = {1, 0, 1, 0};
    tuh_hid_report_received_cb(2, 1, held, sizeof(held));
    select_output(OUTPUT_A);
    /* Only the first byte of the button field is present. */
    uint8_t motion[] = {1, 1, 0};
    tuh_hid_report_received_cb(2, 1, motion, sizeof(motion));
    mouse_tick();
    tuh_hid_report_received_cb(2, 1, held, sizeof(held));
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].x == 101 && !io.mice[0].buttons);
    held[2] = 0;
    tuh_hid_report_received_cb(2, 1, held, sizeof(held));
    held[2] = 1;
    tuh_hid_report_received_cb(2, 1, held, sizeof(held));
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].buttons == 1);
}

TEST(switch_releases_both_mouse_modes) {
    mouse_input(1, 3);
    mouse_tick();
    mouse_report_t remote = {.mode = RELATIVE, .buttons = 2, .x = -7};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    toggle();
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 4 && !io.mice[2].buttons && !io.mice[3].buttons);
    CHECK(io.mice[2].mode == ABSOLUTE && io.mice[2].x == 103 && io.mice[2].y == 42);
    CHECK(io.mice[3].mode == RELATIVE && !io.mice[3].x && !io.mice[3].y);
}

TEST(peer_restart_same_output) {
    mouse_report_t remote = {.mode = ABSOLUTE, .buttons = 1, .x = 110, .y = 42};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1);

    /* B restarts without sending a release. Startup selects A again. */
    select_output(OUTPUT_A);
    mouse_tick();
    CHECK(io.nmice == 2 && !io.mice[1].buttons && io.mice[1].x == 110);
    mouse_input(0, 1);
    mouse_tick();
    CHECK(io.nmice == 3 && !io.mice[2].buttons);
}

TEST(peer_restart_preserves_local_drag) {
    mouse_input(1, 0);
    mouse_tick();
    mouse_report_t remote = {.mode = ABSOLUTE, .buttons = 2, .x = 102, .y = 42};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    remote = (mouse_report_t){.mode = RELATIVE, .buttons = 4, .x = -5};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[1].buttons == 3 && io.mice[2].buttons == 4);
    select_output(OUTPUT_A);
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 5 && io.mice[3].mode == ABSOLUTE && io.mice[3].buttons == 1);
    CHECK(io.mice[4].mode == RELATIVE && !io.mice[4].buttons && !io.mice[4].x);
    CHECK(global_state.mouse_buttons == 1 && queue_is_empty(&global_state.uart_tx_queue));
}

TEST(peer_restart_partial_release_asleep) {
    mouse_input(1, 0);
    mouse_tick();
    mouse_report_t remote = {.mode = ABSOLUTE, .buttons = 2, .x = 100, .y = 42};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].buttons == 3);
    io.sleeping = true;
    select_output(OUTPUT_A);
    mouse_tick();
    mouse_tick();
    CHECK(!io.wakes && io.nmice == 2 && queue_is_empty(&global_state.mouse_queue));
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].buttons == 1);
}

TEST(peer_restart_after_relative_motion) {
    global_state.gaming_mode = true;
    mouse_report_t remote = {.mode = ABSOLUTE, .buttons = 1, .x = 110, .y = 60};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    mouse_input(0, 5);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].mode == RELATIVE && global_state.pointer_x == 115);
    io.sleeping = true;
    select_output(OUTPUT_A);
    mouse_tick();
    CHECK(!io.wakes && io.nmice == 2);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].mode == ABSOLUTE && !io.mice[2].buttons);
    CHECK(io.mice[2].x == 110 && io.mice[2].y == 60 && global_state.pointer_x == 115);
}

TEST(peer_restart_does_not_press_after_mode_change) {
    mouse_input(1, 0);
    mouse_tick();
    mouse_report_t remote = {.mode = RELATIVE, .buttons = 2};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    uint8_t on = 1;
    receive_packet(GAMING_MODE_MSG, &on, sizeof(on));
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].mode == ABSOLUTE && !io.mice[2].buttons);
    select_output(OUTPUT_A);
    mouse_tick();
    CHECK(io.nmice == 4 && io.mice[3].mode == RELATIVE && !io.mice[3].buttons);
    mouse_input(1, 1);
    mouse_tick();
    CHECK(io.nmice == 5 && io.mice[4].buttons == 1);
}

TEST(peer_restart_preserves_local_ctrl_drag) {
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, 0);
    keyboard_tick();
    mouse_input(1, 0);
    mouse_tick();
    select_output(OUTPUT_A);
    keyboard_tick();
    mouse_tick();
    CHECK(io.nkeys == 1 && io.keys[0].modifier == KEYBOARD_MODIFIER_LEFTCTRL);
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1);
    CHECK(global_state.local_kbd_states[0].modifier == KEYBOARD_MODIFIER_LEFTCTRL);
}

TEST(peer_restart_releases_only_remote_keys_asleep) {
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, HID_KEY_A);
    keyboard_tick();
    hid_keyboard_report_t remote = {.modifier = KEYBOARD_MODIFIER_LEFTSHIFT, .keycode = {HID_KEY_B}};
    receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
    keyboard_tick();
    CHECK(io.nkeys == 2 && io.keys[1].keycode[1] == HID_KEY_B);
    io.sleeping = true;
    select_output(OUTPUT_A);
    keyboard_tick();
    CHECK(!io.wakes && io.nkeys == 2 && queue_is_empty(&global_state.kbd_queue));
    io.sleeping = false;
    keyboard_tick();
    CHECK(io.nkeys == 3 && io.keys[2].modifier == KEYBOARD_MODIFIER_LEFTCTRL);
    CHECK(io.keys[2].keycode[0] == HID_KEY_A && !io.keys[2].keycode[1]);
    key_input(1, 0, 0, 0);
    keyboard_tick();
    CHECK(io.nkeys == 4 && !io.keys[3].modifier && !io.keys[3].keycode[0]);
}

TEST(peer_restart_shared_keys) {
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL, HID_KEY_A);
    keyboard_tick();
    hid_keyboard_report_t remote = io.keys[0];
    receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
    keyboard_tick();
    io.sleeping = true;
    select_output(OUTPUT_A);
    keyboard_tick();
    CHECK(!io.wakes && io.nkeys == 2 && queue_is_empty(&global_state.kbd_queue));
    io.sleeping = false;
    keyboard_tick(); // No deferred release while the local keyboard still holds both keys.
    CHECK(io.nkeys == 2);
    key_input(1, 0, 0, 0);
    keyboard_tick();
    CHECK(io.nkeys == 3 && !io.keys[2].modifier && !io.keys[2].keycode[0]);
}

TEST(peer_restart_during_private_hotkey) {
    hid_keyboard_report_t remote = {.keycode = {HID_KEY_B}};
    receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
    keyboard_tick();
    key_input(1, 0, KEYBOARD_MODIFIER_RIGHTCTRL, 0);
    keyboard_tick();
    key_input(1, 0, KEYBOARD_MODIFIER_RIGHTCTRL, HID_KEY_K);
    keyboard_tick();
    CHECK(global_state.switch_lock && io.nkeys == 2);

    io.sleeping = true;
    select_output(OUTPUT_A);
    keyboard_tick();
    CHECK(!io.wakes && queue_is_empty(&global_state.kbd_queue));
    io.sleeping = false;
    keyboard_tick();
    CHECK(io.nkeys == 3 && io.keys[2].modifier == KEYBOARD_MODIFIER_RIGHTCTRL);
    CHECK(!io.keys[2].keycode[0]); // Release B without exposing the switch-lock hotkey.
}

TEST(private_hotkey_not_merged_with_peer_input) {
    key_input(1, 0, KEYBOARD_MODIFIER_RIGHTCTRL, HID_KEY_K);
    keyboard_tick();
    CHECK(global_state.switch_lock && !io.nkeys);
    hid_keyboard_report_t remote = {.keycode = {HID_KEY_B}};
    receive_packet(KEYBOARD_REPORT_MSG, &remote, sizeof(remote));
    keyboard_tick();
    CHECK(io.nkeys == 1 && !memcmp(&remote, &io.keys[0], sizeof(remote)));
}

TEST(mouse_zoom_hotkey_still_passes_through) {
    uint8_t modifiers = KEYBOARD_MODIFIER_RIGHTALT | KEYBOARD_MODIFIER_RIGHTCTRL;
    key_input(1, 0, modifiers, 0);
    keyboard_tick();
    CHECK(global_state.mouse_zoom && io.nkeys == 1 && io.keys[0].modifier == modifiers);
}
