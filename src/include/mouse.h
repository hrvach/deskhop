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
#include "hid_parser.h"

/*==============================================================================
 *  Data Extraction
 *==============================================================================*/
void      extract_data(hid_interface_t *, report_val_t *);
bool      get_report_value(const uint8_t *, int, const report_val_t *, int32_t *);
void      parse_report_descriptor(hid_interface_t *, uint8_t const *, int);

/*==============================================================================
 *  Mouse Report Handling
 *==============================================================================*/
void process_mouse_report(uint8_t *, int, uint8_t, hid_interface_t *);
uint8_t combined_mouse_buttons(const device_t *, uint8_t mode);
void release_inactive_mouse_mode(device_t *);
void disconnect_mouse(device_t *, uint8_t instance);
void release_remote_mouse_buttons(device_t *);
void release_mouse_buttons(device_t *);
void reset_mouse_queue(device_t *);
void queue_mouse_report(mouse_report_t *, device_t *);
bool tud_mouse_report(uint8_t mode, uint8_t buttons, int16_t x, int16_t y, int8_t wheel, int8_t pan);
void output_mouse_report(mouse_report_t *, device_t *);
