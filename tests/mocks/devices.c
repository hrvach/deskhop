#include "test.h"

device_t global_state;
struct host_io io;
static uint8_t protocols[MAX_DEVICES + 1][MAX_INTERFACES];
uint8_t uart_txbuf[DMA_TX_BUFFER_SIZE], uart_rxbuf[DMA_RX_BUFFER_SIZE];
watchdog_hw_t *watchdog_hw;
const config_t ADDR_CONFIG[1] = {0};
const uint8_t ADDR_FW_RUNNING[STAGING_IMAGE_SIZE] = {0};
void restore_leds(device_t *state) {}
void blink_led(device_t *state) {}
uint8_t toggle_led(void) { return 0; }
uint64_t time_us_64(void) { return io.now; }
bool dma_channel_is_busy(uint channel) { return io.dma_busy; }
void dma_channel_transfer_from_buffer_now(uint channel, const void *data, uint count) {
    CHECK(count == sizeof(io.wire));
    memcpy(io.wire, data, count);
    io.sends++;
}

bool tud_mounted(void) { return global_state.tud_connected; }
bool tud_suspended(void) {
    bool suspended = io.sleeping;
    if (io.resume_on_check) {
        io.sleeping = false;
        io.resume_on_check = false;
    }
    return suspended;
}
bool tud_remote_wakeup(void) { io.wakes++; return true; }
bool tud_hid_n_ready(uint8_t instance) { return tud_ready() && !io.busy[instance]; }
uint8_t tud_hid_n_get_protocol(uint8_t instance) {
    return io.boot ? HID_PROTOCOL_BOOT : HID_PROTOCOL_REPORT;
}

bool tud_hid_n_report(uint8_t instance, uint8_t id, const void *data, uint16_t len) {
    CHECK(tud_hid_n_ready(instance));
    if (io.fail)
        return false;
    if (id == REPORT_ID_KEYBOARD || id == REPORT_ID_NONE) {
        CHECK(instance == ITF_NUM_HID && len == sizeof(hid_keyboard_report_t));
        CHECK(id == (io.boot ? REPORT_ID_NONE : REPORT_ID_KEYBOARD));
        CHECK(io.nkeys < ARRAY_SIZE(io.keys));
        memcpy(&io.keys[io.nkeys++], data, len);
    } else {
        CHECK(len == sizeof(mouse_report_t));
        const mouse_report_t *r = data;
        CHECK(r->mode == ABSOLUTE || r->mode == RELATIVE);
        CHECK(instance == (r->mode == RELATIVE ? ITF_NUM_HID_REL_M : ITF_NUM_HID));
        CHECK(id == (r->mode == RELATIVE ? REPORT_ID_RELMOUSE : REPORT_ID_MOUSE));
        CHECK(io.nmice < ARRAY_SIZE(io.mice));
        io.mice[io.nmice++] = *r;
    }
    return true;
}

bool tud_hid_n_keyboard_report(uint8_t instance, uint8_t id, uint8_t modifier, uint8_t keys[6]) {
    hid_keyboard_report_t report = {.modifier = modifier};
    memcpy(report.keycode, keys, sizeof(report.keycode));
    return tud_hid_n_report(instance, id, &report, sizeof(report));
}

uint8_t tuh_hid_interface_protocol(uint8_t addr, uint8_t instance) { return protocols[addr][instance]; }
uint8_t tuh_hid_get_protocol(uint8_t addr, uint8_t instance) { return HID_PROTOCOL_REPORT; }
bool tuh_hid_set_protocol(uint8_t addr, uint8_t instance, uint8_t protocol) { return true; }
bool tuh_hid_receive_report(uint8_t addr, uint8_t instance) { return true; }

void mount_hid(uint8_t addr, uint8_t instance, uint8_t protocol) {
    static const uint8_t keyboard[] = {TUD_HID_REPORT_DESC_KEYBOARD()};
    static const uint8_t mouse[] = {TUD_HID_REPORT_DESC_MOUSE()};
    protocols[addr][instance] = protocol;
    if (protocol == HID_ITF_PROTOCOL_KEYBOARD)
        tuh_hid_mount_cb(addr, instance, keyboard, sizeof(keyboard));
    else
        tuh_hid_mount_cb(addr, instance, mouse, sizeof(mouse));
}

void unplug(uint8_t addr, uint8_t instance) {
    tuh_hid_umount_cb(addr, instance);
    protocols[addr][instance] = HID_ITF_PROTOCOL_NONE;
}

void key_input(uint8_t addr, uint8_t instance, uint8_t modifier, uint8_t key) {
    hid_keyboard_report_t r = {.modifier = modifier, .keycode = {key}};
    tuh_hid_report_received_cb(addr, instance, (uint8_t *)&r, sizeof(r));
}

void mouse_input(uint8_t buttons, int8_t dx) {
    hid_mouse_report_t r = {.buttons = buttons, .x = dx};
    tuh_hid_report_received_cb(2, 1, (uint8_t *)&r, sizeof(r));
}

void receive_packet(uint8_t type, const void *data, size_t len) {
    uart_packet_t packet = {.type = type};
    CHECK(len <= sizeof(packet.data));
    memcpy(packet.data, data, len);
    packet.checksum = calc_checksum(packet.data, sizeof(packet.data));
    process_packet(&packet, &global_state);
}

void start_device(void) {
    device_t *d = &global_state;
    d->config = default_config;
    d->config.enable_acceleration = false;
    d->config.output[0].speed_x = d->config.output[1].speed_x = 1;
    d->pointer_x = 100;
    d->pointer_y = 42;
    io.now = 30000000;
    queue_init(&d->kbd_queue, sizeof(hid_keyboard_report_t), KBD_QUEUE_LENGTH);
    queue_init(&d->mouse_queue, sizeof(mouse_report_t), MOUSE_QUEUE_LENGTH);
    queue_init(&d->hid_queue_out, sizeof(hid_generic_pkt_t), HID_QUEUE_LENGTH);
    queue_init(&d->uart_tx_queue, sizeof(uart_packet_t), UART_QUEUE_LENGTH);
    tud_mount_cb();
    mount_hid(1, 0, HID_ITF_PROTOCOL_KEYBOARD);
    mount_hid(2, 1, HID_ITF_PROTOCOL_MOUSE);
    uart_packet_t notification;
    while (queue_try_remove(&d->uart_tx_queue, &notification))
        CHECK(notification.type == FLASH_LED_MSG);
}
