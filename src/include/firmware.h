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
 #pragma once

 #include "structs.h"

 /*==============================================================================
  *  Firmware Update Constants & Functions
  *  Functions for managing firmware updates, CRC calculation, and related tasks.
  *==============================================================================*/

 #define FW_UART_RETRY_TIMEOUT_US 100000ULL   /* 100 ms before retrying a dropped UART response */
 #define FW_UART_MAX_RETRIES      5u          /* Bounded retries per word before aborting */
 #define FW_UART_BACKOFF_US       30000000ULL /* 30 s backoff before re-triggering same peer version */
 #define FW_MSC_TIMEOUT_US        10000000ULL /* 10 s timeout for an aborted MSC UF2 copy */

 uint32_t calculate_firmware_crc32(void);
 bool     fw_any_upgrade_in_progress(const device_t *);
 void     fw_abort_to_bootsel(void);
 void     msc_upgrade_timeout_check(device_t *);
 void     reboot(void);
 void     write_flash_page(uint32_t, uint8_t *);

 static inline bool is_reboot_requested(const device_t *state) {
     return __atomic_load_n(&state->reboot_requested, __ATOMIC_ACQUIRE);
 }

 static inline void set_reboot_requested(device_t *state) {
     __atomic_store_n(&state->reboot_requested, true, __ATOMIC_RELEASE);
 }

 /*==============================================================================
  *  UART Packet Fetching
  *  Functions to handle incoming UART packets, especially for firmware updates.
  *==============================================================================*/
 void     fetch_packet(device_t *);
 uint32_t get_ptr_delta(uint32_t, device_t *);
 bool     is_start_of_packet(device_t *);
 bool     request_byte(device_t *, uint32_t);

 /*==============================================================================
  *  Button Interaction
  *  Functions interacting with the button, e.g. checking if pressed.
  *==============================================================================*/

 bool is_bootsel_pressed(void);
