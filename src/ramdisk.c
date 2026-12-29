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

_Static_assert(sizeof(uf2_t) == BLOCK_SIZE, "uf2_t must match 512-byte MSC block size");

static uint32_t msc_next_block = 0;

static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Return the requested data, or -1 if out-of-bounds */
int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
    (void)lun;

    if (lba >= NUMBER_OF_BLOCKS || offset >= BLOCK_SIZE || buffer == NULL)
        return -1;

    if (bufsize == 0)
        return 0;

    if (bufsize > BLOCK_SIZE - offset)
        bufsize = BLOCK_SIZE - offset;

    /* We lie about the image size - actually it's 64 kB, not 512 kB, so if we're out of bounds, return zeros */
    if (lba >= ACTUAL_NUMBER_OF_BLOCKS) {
        memset(buffer, 0x00, bufsize);
    } else {
        const uint8_t *addr = &ADDR_DISK_IMAGE[lba * BLOCK_SIZE + offset];
        memcpy(buffer, addr, bufsize);
    }

    return (int32_t)bufsize;
}

/* We're writable, so return true */
bool tud_msc_is_writable_cb(uint8_t lun) {
    (void)lun;
    return true;
}

/* Simple firmware write routine, we get 512-byte uf2 blocks with 256 byte payload */
int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
    (void)lun;

    if (lba >= NUMBER_OF_BLOCKS || offset != 0 || buffer == NULL)
        return -1;

    /* Do not parse a partial MSC write as a UF2 block. */
    if (bufsize < sizeof(uf2_t))
        return -1;

    /* Read UF2 magic safely before any other UF2 field dereference. */
    uint32_t magic_start0 = read_le32(&buffer[0]);
    uint32_t magic_start1 = read_le32(&buffer[4]);
    uint32_t magic_end    = read_le32(&buffer[508]);

    /* If we're not detecting UF2 magic constants, we have nothing to do... */
    if (magic_start0 != UF2_MAGIC_START0 || magic_start1 != UF2_MAGIC_START1 || magic_end != UF2_MAGIC_END)
        return (int32_t)bufsize;

    uint32_t payload_size = read_le32(&buffer[16]);
    uint32_t block_no     = read_le32(&buffer[20]);
    uint32_t num_blocks   = read_le32(&buffer[24]);

    /* Reject malformed blocks before they can write outside the staging slot. */
    if (payload_size != FLASH_PAGE_SIZE || num_blocks != STAGING_PAGES_CNT || block_no >= STAGING_PAGES_CNT)
        return -1;

    if (block_no == 0) {
        global_state.fw.checksum = 0xffffffffu;
        msc_next_block = 0;

        /* Make sure nobody else touches the flash during this operation, otherwise we get empty pages */
        global_state.fw.upgrade_in_progress = true;
    } else if (!global_state.fw.upgrade_in_progress || block_no != msc_next_block) {
        /* Require sequential UF2 blocks; out-of-order writes would hit unerased pages and fail CRC. */
        return -1;
    }

    uint32_t flash_addr = ((uint32_t)(uintptr_t)ADDR_FW_RUNNING - XIP_BASE) + block_no * FLASH_PAGE_SIZE;
    bool is_final_block = (block_no == STAGING_PAGES_CNT - 1u);

    /* Update checksum continuously as blocks are being received */
    const uint32_t last_block_with_checksum = (STAGING_IMAGE_SIZE - FLASH_SECTOR_SIZE) / FLASH_PAGE_SIZE;
    if (block_no < last_block_with_checksum) {
        for (uint32_t i = 0; i < FLASH_PAGE_SIZE; i++)
            global_state.fw.checksum = crc32_iter(global_state.fw.checksum, buffer[32 + i]);
    }

    write_flash_page(flash_addr, &buffer[32]);
    msc_next_block = block_no + 1u;

    if (is_final_block) {
        global_state.fw.checksum = ~global_state.fw.checksum;
        msc_next_block = 0;

        /* If checksums don't match, overwrite first sector and rely on ROM bootloader for recovery */
        if (global_state.fw.checksum != calculate_firmware_crc32()) {
            flash_range_erase((uint32_t)(uintptr_t)ADDR_FW_RUNNING - XIP_BASE, FLASH_SECTOR_SIZE);
            reset_usb_boot(1 << PICO_DEFAULT_LED_PIN, 0);
        }
        else {
            global_state.reboot_requested = true;
        }
    }

    /* Provide some visual indication that fw is being uploaded */
    toggle_led();
    watchdog_update();

    return (int32_t)sizeof(uf2_t);
}

/* This is a super-dumb, rudimentary disk, any other scsi command is simply rejected */
int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
    return -1;
}
