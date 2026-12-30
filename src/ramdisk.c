/*
 * This file is part of DeskHop (https://github.com/hrvach/deskhop).
 * Copyright (c) 2025 Hrvoje Cavrak
 * Based on the TinyUSB example by Ha Thach.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * See the file LICENSE for the full license text.
 */

#include "main.h"

#define NUMBER_OF_BLOCKS 4096
#define ACTUAL_NUMBER_OF_BLOCKS 128
#define BLOCK_SIZE       512

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4]) {
    strcpy((char *)vendor_id, "DeskHop");
    strcpy((char *)product_id, "Config Mode");
    strcpy((char *)product_rev, "1.0");
}

bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size) {
    *block_count = NUMBER_OF_BLOCKS;
    *block_size  = BLOCK_SIZE;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject) {
    return true;
}

/* Return the requested data, or -1 if out-of-bounds */
int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
    const uint8_t *addr = &ADDR_DISK_IMAGE[lba * BLOCK_SIZE + offset];

    if (lba >= NUMBER_OF_BLOCKS)
        return -1;

    /* We lie about the image size - actually it's 64 kB, not 512 kB, so if we're out of bounds, return zeros */
    else if (lba >= ACTUAL_NUMBER_OF_BLOCKS)
        memset(buffer, 0x00, bufsize);

    else
        memcpy(buffer, addr, bufsize);

    return (int32_t)bufsize;
}

/* We're writable, so return true */
bool tud_msc_is_writable_cb(uint8_t lun) {
    return true;
}

/* Simple firmware write routine, we get 512-byte uf2 blocks with 256 byte payload */
int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
    uf2_t *uf2 = (uf2_t *)&buffer[0];
    bool is_final_block = (uf2->blockNo == STAGING_PAGES_CNT - 1);
    uint32_t flash_addr = (uint32_t)ADDR_FW_RUNNING + uf2->blockNo * FLASH_PAGE_SIZE - XIP_BASE;

    if (lba >= NUMBER_OF_BLOCKS)
        return -1;

    /* Do not parse a partial MSC write as a UF2 block. */
    if (bufsize < sizeof(uf2_t))
        return -1;

    /* If we're not detecting UF2 magic constants, we have nothing to do... */
    if (uf2->magicStart0 != UF2_MAGIC_START0 || uf2->magicStart1 != UF2_MAGIC_START1 || uf2->magicEnd != UF2_MAGIC_END)
        return (int32_t)bufsize;

    /* Refuse UF2 firmware writes once a watchdog reboot has been requested. */
    if (global_state.reboot_requested)
        return -1;

    /* Reject malformed blocks before they can write outside the staging slot. */
    if (uf2->payloadSize != FLASH_PAGE_SIZE || uf2->blockNo >= STAGING_PAGES_CNT)
        return -1;

    if (uf2->blockNo == 0) {
        if (global_state.fw.upgrade_in_progress)
            return -1;

        global_state.fw.msc_checksum      = 0xffffffffu;
        global_state.fw.msc_last_write_us = time_us_64();

        /* Mark MSC upgrade active (separate from Core 1's UART upgrade_in_progress flag) */
        global_state.fw.msc_in_progress = true;
    }

    /* Update checksum continuously as blocks are being received */
    const uint32_t last_block_with_checksum = (STAGING_IMAGE_SIZE - FLASH_SECTOR_SIZE) / FLASH_PAGE_SIZE;
    for (int i = 0; i < FLASH_PAGE_SIZE && uf2->blockNo < last_block_with_checksum; i++)
        global_state.fw.msc_checksum = crc32_iter(global_state.fw.msc_checksum, buffer[32 + i]);

    write_flash_page(flash_addr, &buffer[32]);
    global_state.fw.msc_flash_written = true;
    global_state.fw.msc_last_write_us = time_us_64();

    if (is_final_block) {
        global_state.fw.msc_checksum = ~global_state.fw.msc_checksum;

        /* If checksums don't match, overwrite first sector and rely on ROM bootloader for recovery */
        if (global_state.fw.msc_checksum != calculate_firmware_crc32()) {
            flash_range_erase((uint32_t)ADDR_FW_RUNNING - XIP_BASE, FLASH_SECTOR_SIZE);
            reset_usb_boot(1 << PICO_DEFAULT_LED_PIN, 0);
        }
        else {
            /* Set reboot_requested BEFORE clearing msc_in_progress so Core 1 cannot
               start a UART pull or flash write during the 500 ms watchdog countdown. */
            global_state.reboot_requested     = true;
            global_state.fw.msc_in_progress   = false;
            global_state.fw.msc_flash_written = false;
        }
    }

    /* Provide some visual indication that fw is being uploaded */
    toggle_led();
    watchdog_update();

    return (int32_t)bufsize;
}

void msc_upgrade_timeout_check(device_t *state) {
    if (!state->fw.msc_in_progress)
        return;

    uint64_t now = time_us_64();
    if (now < state->fw.msc_last_write_us || (now - state->fw.msc_last_write_us) < FW_MSC_TIMEOUT_US)
        return;

    if (!state->fw.msc_flash_written) {
        state->fw.msc_in_progress = false;
        return;
    }

    /* Aborted MSC copy after flash writes started: wipe sector 0 so ROM BOOTSEL recovers safely. */
    flash_range_erase((uint32_t)ADDR_FW_RUNNING - XIP_BASE, FLASH_SECTOR_SIZE);
    reset_usb_boot(1 << PICO_DEFAULT_LED_PIN, 0);
}

/* This is a super-dumb, rudimentary disk, any other scsi command is simply rejected */
int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
    return -1;
}
