#pragma once
#include "main.h"
#include <stdio.h>

#define TEST(name) void test_##name(void)
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s: expected %s\n", __FILE__, __LINE__, __func__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

extern struct host_io {
    bool sleeping, resume_on_check, busy[CFG_TUD_HID], fail, boot, dma_busy;
    unsigned wakes, nkeys, nmice, sends;
    uint64_t now;
    hid_keyboard_report_t keys[KBD_QUEUE_LENGTH + 16];
    mouse_report_t mice[MOUSE_QUEUE_LENGTH + 16];
    uint8_t wire[RAW_PACKET_LENGTH];
} io;
void start_device(void);
void mount_hid(uint8_t addr, uint8_t instance, uint8_t protocol);
void unplug(uint8_t addr, uint8_t instance);
void key_input(uint8_t addr, uint8_t instance, uint8_t modifier, uint8_t key);
void mouse_input(uint8_t buttons, int8_t dx);
void receive_packet(uint8_t type, const void *data, size_t len);
#define keyboard_tick() process_kbd_queue_task(&global_state)
#define mouse_tick() process_mouse_queue_task(&global_state)
