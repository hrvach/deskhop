#include "test.h"

static void transmit(uint8_t type) {
    unsigned before = io.sends;
    process_uart_tx_task(&global_state);
    CHECK(io.sends == before + 1);
    CHECK(io.wire[0] == START1 && io.wire[1] == START2 && io.wire[2] == type);
    CHECK(io.wire[RAW_PACKET_LENGTH - 1] == calc_checksum(io.wire + 3, PACKET_DATA_LENGTH));
}

TEST(unplug_on_other_output) {
    global_state.active_output = OUTPUT_B;
    key_input(1, 0, 1, HID_KEY_B);
    unplug(1, 0);
    mouse_input(1, 2);
    unplug(2, 1);
    transmit(KEYBOARD_REPORT_MSG);
    CHECK(io.wire[3] == 1 && io.wire[5] == HID_KEY_B);
    transmit(KEYBOARD_REPORT_MSG);
    CHECK(!io.wire[3] && !io.wire[5]);
    transmit(MOUSE_REPORT_MSG);
    CHECK(io.wire[3] == 1);
    transmit(MOUSE_REPORT_MSG);
    CHECK(!io.wire[3]);
}

TEST(uart_dma_busy_and_fifo_wrap) {
    for (int round = 0; round < 2; ++round) {
        io.dma_busy = true;
        unsigned before = io.sends;
        for (int i = 0; i < UART_QUEUE_LENGTH - 1; ++i) {
            send_value(i, KBD_SET_REPORT_MSG);
            process_uart_tx_task(&global_state);
        }
        hid_keyboard_report_t release = {0};
        queue_packet((uint8_t *)&release, KEYBOARD_REPORT_MSG, sizeof(release));
        CHECK(io.sends == before && queue_is_full(&global_state.uart_tx_queue));
        io.dma_busy = false;
        for (int i = 0; i < UART_QUEUE_LENGTH - 1; ++i) {
            transmit(KBD_SET_REPORT_MSG);
            CHECK(io.wire[3] == (uint8_t)i);
        }
        transmit(KEYBOARD_REPORT_MSG);
        CHECK(!io.wire[3] && queue_is_empty(&global_state.uart_tx_queue));
    }
}

TEST(uart_accepted_packets_intact_on_overflow) {
    for (int i = 0; i < UART_QUEUE_LENGTH; ++i)
        send_value(i, KBD_SET_REPORT_MSG);
    send_value(0, FLASH_LED_MSG);
    for (int i = 0; i < UART_QUEUE_LENGTH; ++i) {
        transmit(KBD_SET_REPORT_MSG);
        CHECK(io.wire[3] == (uint8_t)i);
    }
}
