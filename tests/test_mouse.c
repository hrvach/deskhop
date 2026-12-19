#include "test.h"

static void submit(mouse_report_t r) {
    queue_mouse_report(&r, &global_state);
    mouse_tick();
}

static void screensaver(uint8_t mode) {
    global_state.config.output[0].screensaver = (screensaver_t){.mode = mode};
    screensaver_task(&global_state);
}

TEST(mouse_endpoint_busy) {
    io.busy[ITF_NUM_HID] = true;
    submit((mouse_report_t){.x = 10, .mode = RELATIVE});
    submit((mouse_report_t){.x = 45});
    CHECK(io.nmice == 1 && io.mice[0].mode == RELATIVE);
    io.busy[ITF_NUM_HID] = false;
    mouse_tick();
    io.busy[ITF_NUM_HID_REL_M] = true;
    submit((mouse_report_t){.x = 10, .mode = RELATIVE});
    CHECK(io.nmice == 2);
    io.busy[ITF_NUM_HID_REL_M] = false;
    io.fail = true;
    mouse_tick();
    CHECK(io.nmice == 2);
    io.fail = false;
    mouse_tick();
    CHECK(io.nmice == 3);
}

TEST(mouse_boot) {
    io.boot = true;
    submit((mouse_report_t){.x = 3});
    submit((mouse_report_t){.x = 2, .mode = RELATIVE});
    CHECK(io.nmice == 1 && io.mice[0].mode == RELATIVE);
}

TEST(mouse_stationary_release) {
    mouse_input(1, 0);
    mouse_tick();
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(io.nmice == 1 && !io.wakes);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 2 && !io.mice[1].buttons);
}

TEST(mouse_origin_then_repeat) {
    io.sleeping = true;
    submit((mouse_report_t){0});
    CHECK(io.wakes == 1);
    io.sleeping = false;
    mouse_tick();
    io.sleeping = true;
    submit((mouse_report_t){0});
    CHECK(io.wakes == 1 && io.nmice == 1 && queue_is_empty(&global_state.mouse_queue));
}

TEST(mouse_wheel_and_pan) {
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(!io.wakes);
    mouse_input(0, 3);
    mouse_tick();
    CHECK(io.wakes == 1);
    io.sleeping = false;
    mouse_tick();
    io.sleeping = true;
    submit((mouse_report_t){.mode = RELATIVE, .wheel = -1});
    CHECK(io.wakes == 2);
    io.sleeping = false;
    mouse_tick();
    io.sleeping = true;
    submit((mouse_report_t){.x = 103, .y = 42, .pan = 1});
    CHECK(io.wakes == 3);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.mice[1].wheel == -1 && io.mice[2].pan == 1);
}

TEST(mouse_moving_release) {
    mouse_input(1, 1);
    mouse_tick();
    io.sleeping = true;
    mouse_input(0, 1);
    mouse_tick();
    CHECK(io.wakes == 1);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].x == 102);
}

static void release_then_press(bool relative) {
    global_state.gaming_mode = relative;
    mouse_input(1, 0);
    mouse_tick();
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(!io.wakes);
    mouse_input(2, 0);
    mouse_tick();
    CHECK(io.wakes == 1);
    io.sleeping = false;
    io.busy[relative ? ITF_NUM_HID_REL_M : ITF_NUM_HID] = true;
    mouse_tick();
    io.busy[relative ? ITF_NUM_HID_REL_M : ITF_NUM_HID] = false;
    io.fail = true;
    mouse_tick();
    CHECK(io.nmice == 1);
    io.fail = false;
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 3 && !io.mice[1].buttons && io.mice[2].buttons == 2);
}

TEST(mouse_retry_absolute) { release_then_press(false); }
TEST(mouse_retry_relative) { release_then_press(true); }

TEST(mouse_unplug_then_reconnect) {
    mouse_input(1, 2);
    mouse_tick();
    io.sleeping = true;
    unplug(2, 1);
    mouse_tick();
    CHECK(!io.wakes);
    tud_umount_cb();
    tud_mount_cb();
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 1);
}

TEST(mouse_release_into_boot) {
    mouse_input(1, 3);
    mouse_tick();
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(!io.wakes);
    io.sleeping = false;
    io.boot = true;
    mouse_tick();
    submit((mouse_report_t){.mode = RELATIVE, .x = 4});
    CHECK(io.nmice == 2 && io.mice[1].mode == RELATIVE);
}

TEST(mouse_repeated_idle_mixed_modes) {
    submit((mouse_report_t){.buttons = 1, .x = 45});
    io.sleeping = true;
    for (int i = 0; i < 37; ++i)
        submit((mouse_report_t){.x = 45});
    submit((mouse_report_t){.mode = RELATIVE});
    CHECK(!io.wakes && queue_is_empty(&global_state.mouse_queue));
    io.sleeping = false;
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 2 && !io.mice[1].buttons && io.mice[1].x == 45);
}

static void saved_move(uint8_t mode, bool suspend) {
    screensaver(mode);
    CHECK(queue_get_level(&global_state.mouse_queue) == 1);
    io.sleeping = suspend;
    mouse_tick();
    CHECK(queue_is_empty(&global_state.mouse_queue) && !io.wakes);
    CHECK(io.nmice == (suspend ? 0 : 1));
    if (!suspend)
        CHECK(io.mice[0].mode == (mode == PONG ? ABSOLUTE : RELATIVE) && io.mice[0].y);
}

TEST(pong_suspend) { saved_move(PONG, true); }
TEST(jitter_suspend) { saved_move(JITTER, true); }
TEST(pong_awake) { saved_move(PONG, false); }
TEST(jitter_awake) { saved_move(JITTER, false); }

TEST(no_screensaver_asleep) {
    io.sleeping = true;
    screensaver(PONG);
    CHECK(queue_is_empty(&global_state.mouse_queue));
}

TEST(real_move_after_pong) {
    saved_move(PONG, true);
    submit((mouse_report_t){.mode = RELATIVE, .x = 4});
    CHECK(io.wakes == 1);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].x == 4);
}

TEST(relative_release_after_absolute_pong) {
    global_state.gaming_mode = true;
    mouse_input(1, 0);
    mouse_tick();
    screensaver(PONG);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].mode == ABSOLUTE);
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(!io.wakes);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].mode == RELATIVE && !io.mice[2].buttons);
}

TEST(absolute_release_after_relative_jitter) {
    mouse_input(1, 3);
    mouse_tick();
    screensaver(JITTER);
    mouse_tick();
    io.sleeping = true;
    mouse_input(0, 0);
    mouse_tick();
    CHECK(!io.wakes);
    io.sleeping = false;
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].mode == ABSOLUTE && !io.mice[2].buttons);
}

TEST(both_releases_in_order) {
    submit((mouse_report_t){.x = 40, .buttons = 1});
    submit((mouse_report_t){.mode = RELATIVE, .buttons = 2});
    io.sleeping = true;
    submit((mouse_report_t){.mode = RELATIVE});
    submit((mouse_report_t){.x = 40});
    CHECK(!io.wakes);
    io.sleeping = false;
    io.fail = true;
    mouse_tick();
    CHECK(io.nmice == 2);
    io.fail = false;
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 4 && !io.mice[2].buttons && !io.mice[3].buttons);
    CHECK(io.mice[2].mode == RELATIVE && io.mice[3].mode == ABSOLUTE);
}

TEST(gaming_toggle_during_drag) {
    mouse_input(1, 0);
    mouse_tick();
    key_input(1, 0, KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTSHIFT, HID_KEY_G);
    mouse_input(1, 1);
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[1].mode == ABSOLUTE && !io.mice[1].buttons);
    CHECK(io.mice[1].x == 100 && io.mice[1].y == 42);
    CHECK(io.mice[2].mode == RELATIVE && io.mice[2].buttons == 1);
    key_input(1, 0, HOTKEY_MODIFIER, HOTKEY_TOGGLE);
    mouse_tick();
    CHECK(io.nmice == 4 && io.mice[3].mode == RELATIVE && !io.mice[3].buttons);
    CHECK(!io.mice[3].x && !io.mice[3].y);
}

TEST(remote_gaming_toggle_during_drag) {
    global_state.gaming_mode = true;
    mouse_input(1, 3);
    mouse_tick();
    uint8_t off = 0;
    receive_packet(GAMING_MODE_MSG, &off, sizeof(off));
    mouse_input(0, 0);
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].mode == RELATIVE && !io.mice[1].buttons);
    CHECK(!io.mice[1].x && !io.mice[1].y);
}

TEST(short_boot_mouse_report) {
    tuh_hid_set_protocol_complete_cb(2, 1, HID_PROTOCOL_BOOT);
    uint8_t boot[] = {1, 2, 0, 3, 4};
    tuh_hid_report_received_cb(2, 1, boot, 3);
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1 && io.mice[0].x == 102);
    CHECK(!io.mice[0].wheel && !io.mice[0].pan);
    boot[0] = 0;
    tuh_hid_report_received_cb(2, 1, boot, 2);
    mouse_tick();
    CHECK(io.nmice == 1 && global_state.mouse_buttons == 1);
    tuh_hid_report_received_cb(2, 1, boot, 4);
    mouse_tick();
    CHECK(io.nmice == 2 && !io.mice[1].buttons && io.mice[1].wheel == 3 && !io.mice[1].pan);
}

TEST(windows_desktop_change_during_drag) {
    output_t *output = &global_state.config.output[OUTPUT_A];
    output->os = WINDOWS;
    output->screen_count = 2;
    global_state.pointer_x = MAX_SCREEN_COORD;
    mouse_input(1, 1);
    mouse_tick();
    mouse_tick();
    CHECK(output->screen_index == 2 && global_state.relative_mouse);
    CHECK(io.nmice == 2 && io.mice[0].buttons == 1 && !io.mice[1].buttons);
    CHECK(io.mice[1].mode == ABSOLUTE && io.mice[1].x == MAX_SCREEN_COORD);
    mouse_input(1, -1);
    mouse_tick();
    mouse_tick();
    CHECK(output->screen_index == 1 && !global_state.relative_mouse);
    CHECK(io.nmice == 4 && io.mice[2].buttons == 1 && !io.mice[3].buttons);
    CHECK(io.mice[3].mode == RELATIVE && !io.mice[3].x && !io.mice[3].y);
}

TEST(local_and_uart_mouse_buttons) {
    mouse_report_t remote = {.mode = ABSOLUTE, .buttons = 2, .x = 105, .y = 42};
    mouse_input(1, 0);
    mouse_tick();
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    CHECK(io.nmice == 2 && io.mice[1].buttons == 3);
    unplug(2, 1);
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].buttons == 2);
    remote.buttons = 0;
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    CHECK(io.nmice == 4 && !io.mice[3].buttons);
}

TEST(mouse_field_widths) {
    uint8_t data[] = {0x80, 0x01, 0, 0, 0x40};
    report_val_t field = {.offset = 7, .size = 2, .usage_page = HID_USAGE_PAGE_BUTTON};
    int32_t value;
    CHECK(get_report_value(data, sizeof(data), &field, &value) && value == 3);
    field.usage_page = HID_USAGE_PAGE_DESKTOP;
    CHECK(get_report_value(data, sizeof(data), &field, &value) && value == -1);
    field.size = 32;
    CHECK(!get_report_value(data, 4, &field, &value) && value == -1);
    CHECK(get_report_value(data, sizeof(data), &field, &value) && value == INT32_MIN + 3);
    field.size = 33;
    CHECK(!get_report_value(data, sizeof(data), &field, &value));
    field.size = 0;
    CHECK(!get_report_value(data, sizeof(data), &field, &value));
}

TEST(same_button_local_and_uart) {
    mouse_input(1, 0);
    mouse_tick();
    mouse_report_t remote = {.buttons = 1, .mode = ABSOLUTE, .x = 100, .y = 42};
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    mouse_input(0, 0);
    mouse_tick();
    CHECK(io.nmice && io.mice[io.nmice - 1].buttons == 1);
    remote.buttons = 0;
    receive_packet(MOUSE_REPORT_MSG, &remote, sizeof(remote));
    mouse_tick();
    CHECK(!io.mice[io.nmice - 1].buttons);
}

TEST(empty_boot_transfer) {
    tuh_hid_set_protocol_complete_cb(2, 1, HID_PROTOCOL_BOOT);
    mouse_input(1, 0);
    mouse_tick();
    tuh_hid_report_received_cb(2, 1, NULL, 0);
    mouse_tick();
    CHECK(io.nmice == 1 && io.mice[0].buttons == 1);
}

TEST(short_boot_after_mode_change) {
    tuh_hid_set_protocol_complete_cb(2, 1, HID_PROTOCOL_BOOT);
    mouse_input(1, 0);
    mouse_tick();
    uint8_t on = 1;
    receive_packet(GAMING_MODE_MSG, &on, sizeof(on));
    mouse_tick();
    CHECK(io.nmice == 2 && !io.mice[1].buttons);
    uint8_t incomplete[] = {0, 0};
    tuh_hid_report_received_cb(2, 1, incomplete, sizeof(incomplete));
    mouse_tick();
    CHECK(io.nmice == 2 && !global_state.mouse_buttons);
    mouse_input(1, 1);
    mouse_tick();
    CHECK(io.nmice == 3 && io.mice[2].buttons == 1 && io.mice[2].x == 1);
}

/* Real descriptor with two signed 32-bit relative axes and no buttons. */
static void mount_axis_mouse(void) {
    static const uint8_t descriptor[] = {
        HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP), HID_USAGE(HID_USAGE_DESKTOP_MOUSE),
        HID_COLLECTION(HID_COLLECTION_APPLICATION), HID_USAGE(HID_USAGE_DESKTOP_POINTER),
        HID_COLLECTION(HID_COLLECTION_PHYSICAL),
        HID_USAGE(HID_USAGE_DESKTOP_X), HID_USAGE(HID_USAGE_DESKTOP_Y),
        0x17, 0, 0, 0, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f, /* INT32_MIN .. INT32_MAX */
        HID_REPORT_SIZE(32), HID_REPORT_COUNT(2), HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE),
        HID_COLLECTION_END, HID_COLLECTION_END
    };
    /* No boot protocol: the descriptor alone identifies this mouse. */
    tuh_hid_mount_cb(3, 2, descriptor, sizeof(descriptor));
    const mouse_t *mouse = &global_state.iface[2][2].mouse;
    CHECK(mouse->move_x.size == 32 && mouse->move_y.size == 32);
}

static void wide_motion(int32_t x, int32_t y) {
    uint8_t data[8];
    for (unsigned i = 0; i < 4; i++) {
        data[i] = (uint32_t)x >> (8 * i);
        data[4 + i] = (uint32_t)y >> (8 * i);
    }
    tuh_hid_report_received_cb(3, 2, data, sizeof(data));
    mouse_tick();
}

TEST(axis_only_mouse_stays_connected) {
    mount_axis_mouse();
    unplug(2, 1);
    CHECK(global_state.mouse_connected);
    wide_motion(1, 0);
    CHECK(io.nmice == 1 && io.mice[0].x == 101);
    unplug(3, 2);
    CHECK(!global_state.mouse_connected);
}

TEST(wide_motion_acceleration) {
    mount_axis_mouse();
    global_state.config.enable_acceleration = true;
    global_state.config.output[0].speed_y = 1;
    global_state.switch_lock = true;
    /* X saturates, but Y must still show the full 4x acceleration. */
    wide_motion(50000, 1);
    CHECK(io.nmice == 1 && io.mice[0].x == MAX_SCREEN_COORD && io.mice[0].y == 46);
}

TEST(wide_motion_scaling) {
    mount_axis_mouse();
    global_state.switch_lock = true;
    global_state.config.output[0].speed_x = global_state.config.output[0].speed_y = 128;
    wide_motion(INT32_MAX, INT32_MIN);
    wide_motion(INT32_MIN, INT32_MAX);
    CHECK(io.nmice == 2 && io.mice[0].x == MAX_SCREEN_COORD && io.mice[0].y == MIN_SCREEN_COORD);
    CHECK(io.mice[1].x == MIN_SCREEN_COORD && io.mice[1].y == MAX_SCREEN_COORD);
}

TEST(wide_motion_relative_limits) {
    mount_axis_mouse();
    global_state.gaming_mode = true;
    wide_motion(50000, -50000);
    CHECK(io.nmice == 1 && io.mice[0].mode == RELATIVE);
    CHECK(io.mice[0].x == INT16_MAX && io.mice[0].y == -INT16_MAX);
}

TEST(partial_mouse_releases_coalesce_by_mode) {
    submit((mouse_report_t){.x = 80, .buttons = 7});
    submit((mouse_report_t){.mode = RELATIVE, .buttons = 3});
    io.sleeping = true;
    submit((mouse_report_t){.x = 80, .buttons = 3});
    submit((mouse_report_t){.mode = RELATIVE, .buttons = 1});
    submit((mouse_report_t){.x = 80, .buttons = 1});
    submit((mouse_report_t){.mode = RELATIVE});
    CHECK(!io.wakes && io.nmice == 2 && queue_is_empty(&global_state.mouse_queue));

    /* A bit cleared in the deferred state can wake the host again. */
    submit((mouse_report_t){.x = 80, .buttons = 3});
    CHECK(io.wakes == 1);
    io.sleeping = false;
    io.fail = true;
    mouse_tick();
    CHECK(io.nmice == 2);
    io.fail = false;
    mouse_tick();
    mouse_tick();
    mouse_tick();
    CHECK(io.nmice == 5 && io.mice[2].mode == ABSOLUTE && io.mice[2].buttons == 1);
    CHECK(io.mice[3].mode == RELATIVE && !io.mice[3].buttons && io.mice[4].buttons == 3);
}
