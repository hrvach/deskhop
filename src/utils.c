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

/* ================================================== *
 * ==============  Checksum Functions  ============== *
 * ================================================== */

uint8_t calc_checksum(const uint8_t *data, int length) {
    uint8_t checksum = 0;

    for (int i = 0; i < length; i++) {
        checksum ^= data[i];
    }

    return checksum;
}

bool verify_checksum(const uart_packet_t *packet) {
    uint8_t checksum = calc_checksum(packet->data, PACKET_DATA_LENGTH);
    return checksum == packet->checksum;
}

uint32_t crc32_iter(uint32_t crc, const uint8_t byte) {
    return crc32_lookup_table[(byte ^ crc) & 0xff] ^ (crc >> 8);
}

/* TODO - use DMA sniffer's built-in CRC32 */
uint32_t calc_crc32(const uint8_t *s, size_t n) {
    uint32_t crc = 0xffffffff;

    for(size_t i=0; i < n; i++) {
        crc = crc32_iter(crc, s[i]);
    }

    return ~crc;
}

uint32_t calculate_firmware_crc32(void) {
    return calc_crc32(ADDR_FW_RUNNING, STAGING_IMAGE_SIZE - FLASH_SECTOR_SIZE);
}

/* ================================================== *
 * Flash and config functions
 * ================================================== */

void wipe_config(void) {
    uint32_t ints = save_and_disable_interrupts();
    flash_range_erase((uint32_t)ADDR_CONFIG - XIP_BASE, FLASH_SECTOR_SIZE);
    restore_interrupts(ints);
}

void write_flash_page(uint32_t target_addr, uint8_t *buffer) {
    /* Start of sector == first 256-byte page in a 4096 byte block */
    bool is_sector_start = (target_addr & 0xf00) == 0;

    uint32_t ints = save_and_disable_interrupts();
    if (is_sector_start)
        flash_range_erase(target_addr, FLASH_SECTOR_SIZE);

    flash_range_program(target_addr, buffer, FLASH_PAGE_SIZE);
    restore_interrupts(ints);
}

void sanitize_config(config_t *cfg, int updated_key) {
    cfg->version          = CURRENT_CONFIG_VERSION;
    cfg->output[0].number = OUTPUT_A;
    cfg->output[1].number = OUTPUT_B;

    if (cfg->jump_threshold > MAX_SCREEN_COORD)
        cfg->jump_threshold = MAX_SCREEN_COORD;

    if (cfg->led_mode > LED_DISABLED)
        cfg->led_mode = LED_ACTIVE_OUTPUT;

    for (int i = 0; i < NUM_SCREENS; i++) {
        if (cfg->output[i].border.top < MIN_SCREEN_COORD)
            cfg->output[i].border.top = MIN_SCREEN_COORD;
        else if (cfg->output[i].border.top > MAX_SCREEN_COORD)
            cfg->output[i].border.top = MAX_SCREEN_COORD;

        if (cfg->output[i].border.bottom < MIN_SCREEN_COORD)
            cfg->output[i].border.bottom = MIN_SCREEN_COORD;
        else if (cfg->output[i].border.bottom > MAX_SCREEN_COORD)
            cfg->output[i].border.bottom = MAX_SCREEN_COORD;

        if (cfg->output[i].border.top > cfg->output[i].border.bottom) {
            bool updated_bottom = (i == 0 && updated_key == 15) || (i == 1 && updated_key == 45);
            if (updated_bottom)
                cfg->output[i].border.top = cfg->output[i].border.bottom;
            else
                cfg->output[i].border.bottom = cfg->output[i].border.top;
        }

        if (cfg->output[i].speed_x < MIN_MOUSE_SPEED)
            cfg->output[i].speed_x = MIN_MOUSE_SPEED;
        else if (cfg->output[i].speed_x > MAX_MOUSE_SPEED)
            cfg->output[i].speed_x = MAX_MOUSE_SPEED;

        if (cfg->output[i].speed_y < MIN_MOUSE_SPEED)
            cfg->output[i].speed_y = MIN_MOUSE_SPEED;
        else if (cfg->output[i].speed_y > MAX_MOUSE_SPEED)
            cfg->output[i].speed_y = MAX_MOUSE_SPEED;

        if (cfg->output[i].screen_count < MIN_SCREEN_COUNT)
            cfg->output[i].screen_count = MIN_SCREEN_COUNT;
        else if (cfg->output[i].screen_count > MAX_SCREEN_COUNT)
            cfg->output[i].screen_count = MAX_SCREEN_COUNT;

        if (cfg->output[i].screen_index < 1)
            cfg->output[i].screen_index = 1;
        else if (cfg->output[i].screen_index > cfg->output[i].screen_count)
            cfg->output[i].screen_index = cfg->output[i].screen_count;

        if (cfg->output[i].screensaver.mode > MAX_SS_VAL)
            cfg->output[i].screensaver.mode = DISABLED;

        cfg->output[i].screensaver.only_if_inactive =
            cfg->output[i].screensaver.only_if_inactive ? 1 : 0;

        if (cfg->output[i].screensaver.mode != DISABLED &&
            cfg->output[i].screensaver.idle_time_us < MIN_SCREENSAVER_IDLE_US) {
            cfg->output[i].screensaver.idle_time_us = MIN_SCREENSAVER_IDLE_US;
        }
    }

    /* Enforce output[0].pos != output[1].pos, preserving the newly updated key when colliding */
    bool pos0_valid = (cfg->output[0].pos == LEFT || cfg->output[0].pos == RIGHT);
    bool pos1_valid = (cfg->output[1].pos == LEFT || cfg->output[1].pos == RIGHT);
    if (!pos0_valid && !pos1_valid) {
        cfg->output[0].pos = default_config.output[0].pos;
        cfg->output[1].pos = default_config.output[1].pos;
    } else if (!pos0_valid) {
        cfg->output[0].pos = (cfg->output[1].pos == LEFT) ? RIGHT : LEFT;
    } else if (!pos1_valid) {
        cfg->output[1].pos = (cfg->output[0].pos == LEFT) ? RIGHT : LEFT;
    } else if (cfg->output[0].pos == cfg->output[1].pos) {
        if (updated_key == 47)
            cfg->output[0].pos = (cfg->output[1].pos == LEFT) ? RIGHT : LEFT;
        else
            cfg->output[1].pos = (cfg->output[0].pos == LEFT) ? RIGHT : LEFT;
    }
}

void load_config(device_t *state) {
    const config_t *config   = ADDR_CONFIG;
    config_t *running_config = &state->config;

    /* Load the flash config first, including the checksum */
    memcpy(running_config, config, sizeof(config_t));

    /* Calculate and update checksum, size without checksum */
    uint32_t checksum = calc_crc32((uint8_t *)running_config, offsetof(config_t, checksum));

    /* We expect a certain byte to start the config header */
    bool magic_header_fail = (running_config->magic_header != 0xB00B1E5);

    /* We expect the checksum to match */
    bool checksum_fail = (running_config->checksum != checksum);

    /* We expect the config version to match exactly, to avoid erroneous values */
    bool version_fail = (running_config->version != CURRENT_CONFIG_VERSION);

    /* On any condition failing, we fall back to default config */
    if (magic_header_fail || checksum_fail || version_fail)
        memcpy(running_config, &default_config, sizeof(config_t));

    /* Always start on the main screen (screen_index = 1) with relative_mouse cleared */
    for (int i = 0; i < NUM_SCREENS; i++)
        running_config->output[i].screen_index = 1;
    state->relative_mouse = false;

    sanitize_config(running_config, -1);
}

void save_config(device_t *state) {
    sanitize_config(&state->config, -1);

    uint8_t *raw_config = (uint8_t *)&state->config;

    /* Calculate and update checksum, size without checksum */
    uint32_t checksum      = calc_crc32(raw_config, offsetof(config_t, checksum));;
    state->config.checksum = checksum;

    /* Copy the config to buffer and pad the rest with zeros */
    memcpy(state->page_buffer, raw_config, sizeof(config_t));
    memset(state->page_buffer + sizeof(config_t), 0, FLASH_PAGE_SIZE - sizeof(config_t));

    /* Write the new config to flash */
    write_flash_page((uint32_t)ADDR_CONFIG - XIP_BASE, state->page_buffer);
}

void reset_config_timer(device_t *state) {
    /* Once this is reached, we leave the config mode */
    state->config_mode_timer = time_us_64() + CONFIG_MODE_TIMEOUT;
}

void _configure_flash_cs(enum gpio_override gpo, uint pin_index) {
  hw_write_masked(&ioqspi_hw->io[pin_index].ctrl,
                  gpo << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
}

bool is_bootsel_pressed(void) {
  const uint CS_PIN_INDEX = 1;
  uint32_t flags = save_and_disable_interrupts();

  /* Set chip select to high impedance */
  _configure_flash_cs(GPIO_OVERRIDE_LOW, CS_PIN_INDEX);
  sleep_us(20);

  /* Button pressed pulls pin DOWN, so invert */
  bool button_pressed = !(sio_hw->gpio_hi_in & (1u << CS_PIN_INDEX));

  /* Restore chip select state */
  _configure_flash_cs(GPIO_OVERRIDE_NORMAL, CS_PIN_INDEX);
  restore_interrupts(flags);

  return button_pressed;
}

void request_byte(device_t *state, uint32_t address) {
    uart_packet_t packet = {
        .data32[0] = address,
        .type = REQUEST_BYTE_MSG,
    };
    state->fw.byte_done = false;

    queue_try_add(&global_state.uart_tx_queue, &packet);
}

void reboot(void) {
    *((volatile uint32_t*)(PPB_BASE + 0x0ED0C)) = 0x5FA0004;
}

bool is_start_of_packet(device_t *state) {
    return (uart_rxbuf[state->dma_ptr] == START1 && uart_rxbuf[NEXT_RING_IDX(state->dma_ptr)] == START2);
}

uint32_t get_ptr_delta(uint32_t current_pointer, device_t *state) {
    uint32_t delta;

    if (current_pointer >= state->dma_ptr)
        delta = current_pointer - state->dma_ptr;
    else
        delta = DMA_RX_BUFFER_SIZE - state->dma_ptr + current_pointer;

    /* Clamp to 12 bits since it can never be bigger */
    delta = delta & 0x3FF;

    return delta;
}

void fetch_packet(device_t *state) {
    uint8_t *dst = (uint8_t *)&state->in_packet;

    for (int i = 0; i < RAW_PACKET_LENGTH; i++) {
        /* Skip the header preamble */
        if (i >= START_LENGTH)
            dst[i - START_LENGTH] = uart_rxbuf[state->dma_ptr];

        state->dma_ptr = NEXT_RING_IDX(state->dma_ptr);
    }
}

/* Validating any input is mandatory. Only packets of these types are allowed
   to be sent to the device over configuration endpoint. */
bool validate_packet(uart_packet_t *packet) {
    if (packet->type == PROXY_PACKET_MSG) {
        uint8_t inner_type = packet->data[0];
        switch (inner_type) {
            case FLASH_LED_MSG:
            case WIPE_CONFIG_MSG:
            case SAVE_CONFIG_MSG:
            case SET_VAL_MSG:
            case REBOOT_MSG:
                return true;
            default:
                return false;
        }
    }

    switch (packet->type) {
        case FLASH_LED_MSG:
        case GET_VAL_MSG:
        case GET_ALL_VALS_MSG:
        case SET_VAL_MSG:
        case WIPE_CONFIG_MSG:
        case SAVE_CONFIG_MSG:
        case REBOOT_MSG:
            return true;
        default:
            return false;
    }
}


/* ================================================== *
 * Debug functions
 * ================================================== */
#ifdef DH_DEBUG

// Based on: https://github.com/raspberrypi/pico-sdk/blob/a1438dff1d38bd9c65dbd693f0e5db4b9ae91779/src/rp2_common/pico_stdio_usb/stdio_usb.c#L100-L130
static void cdc_write_str(const char *str) {
    int str_len = strlen(str);

    if (!tud_cdc_connected())
        return;

    uint64_t last_write_time = time_us_64();

    for (int bytes_written = 0; bytes_written < str_len;) {
        int bytes_remaining = str_len - bytes_written;
        int available_space = (int)tud_cdc_write_available();
        int chunk_size      = (bytes_remaining < available_space) ? bytes_remaining : available_space;

        if (chunk_size > 0) {
            int written = (int)tud_cdc_write(str + bytes_written, (uint32_t)chunk_size);
            tud_task();
            tud_cdc_write_flush();

            bytes_written += written;
            last_write_time = time_us_64();
        } else {
            tud_task();
            tud_cdc_write_flush();

            /* Timeout after 1ms if buffer stays full or connection lost */
            if (!tud_cdc_connected() || (time_us_64() > last_write_time + 1000))
                break;
        }
    }
}


int dh_debug_printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    char buffer[512];

    int string_len = vsnprintf(buffer, 512, format, args);

    cdc_write_str(buffer);
    tud_cdc_write_flush();

    va_end(args);
    return string_len;
}
#else

int dh_debug_printf(const char *format, ...) {
    return 0;
}

#endif
