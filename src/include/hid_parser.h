/*
 * This file is part of DeskHop (https://github.com/hrvach/deskhop).
 * Copyright (c) 2024 Hrvoje Cavrak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * See the file LICENSE for the full license text.
 */
#pragma once

#include "main.h"
#include "tusb.h"

/*==============================================================================
 *  Constants
 *==============================================================================*/

#define HID_DEFAULT_NUM_COLLECTIONS 16
#define HID_MAX_USAGES              128
#define MAX_CC_BUTTONS              24
#define MAX_DEVICES                 4
#define MAX_INTERFACES              12  /* Per device; allows for complex devices like QMK */
#define MAX_KEYS                    32
#define MAX_NKRO_BLOCKS             4
#define NKRO_MIN_BITS               32 /* Minimum cumulative bitmap width to treat as NKRO */
#define MAX_USAGE_RANGES            8
#define MAX_REPORTS_PER_IFACE       24
#define REPORT_ID_MAP_SIZE          256
#define MAX_KEYBOARDS               5
#define MAX_SYS_BUTTONS             8
#define PRIMARY_KEYBOARD            0
/*==============================================================================
 *  Data Structures
 *==============================================================================*/

/* Counts how many collection starts and ends we've seen, when they equalize
   (and not zero), we are at the end of a block */
typedef struct {
    uint8_t start;
    uint8_t end;
} collection_t;

/* Maps a report ID to its current bit offset */
typedef struct {
    uint8_t report_id;
    uint32_t offset_in_bits;
} report_offset_map_t;

/* Usage minimum and maximum, declared as a pair */
typedef struct {
    uint16_t min;
    uint16_t max;
} usage_range_t;

/* Header byte is unpacked to size/type/tag using this struct */
typedef struct TU_ATTR_PACKED {
    uint8_t size : 2;
    uint8_t type : 2;
    uint8_t tag : 4;
} header_t;

/* We store a header block and corresponding data in an array of these
   to avoid having to use numerous switch-case checks */
typedef struct {
    header_t hdr;
    uint32_t val;
} item_t;

typedef enum {
    DATA = 0,
    CONSTANT,
    ARRAY,
    VARIABLE,
    ABSOLUTE_DATA,
    RELATIVE_DATA,
    NO_WRAP,
    WRAP,
    LINEAR,
    NONLINEAR,
} data_type_e;

/* Extended precision mouse movement information */
typedef struct {
    int32_t move_x;
    int32_t move_y;
    int32_t wheel;
    int32_t pan;
    int32_t buttons;
} mouse_values_t;

/* Describes where can we find a value in a HID report */
typedef struct TU_ATTR_PACKED {
    uint16_t offset;     /* In bits */
    uint16_t offset_idx; /* In bytes */
    uint16_t size;       /* In bits */

    int32_t usage_min;
    int32_t usage_max;

    uint8_t item_type;
    uint8_t data_type;

    uint8_t report_id;
    uint16_t global_usage;
    uint16_t usage_page;
    uint16_t usage;
} report_val_t;

/* Defines information about HID report format for the mouse. */
typedef struct {
    report_val_t buttons;
    report_val_t move_x;
    report_val_t move_y;
    report_val_t wheel;
    report_val_t pan;

    uint8_t report_id;

    bool is_found;
    bool uses_report_id;
} mouse_t;

typedef struct hid_interface_t hid_interface_t;
typedef void (*process_report_f)(uint8_t *, int, uint8_t, hid_interface_t *);

typedef enum {
    REPORT_RECEIVER_NONE,
    REPORT_RECEIVER_MOUSE,
    REPORT_RECEIVER_KEYBOARD,
    REPORT_RECEIVER_CONSUMER,
    REPORT_RECEIVER_SYSTEM,
} receiver_id_t;

/* One contiguous run of NKRO bitmap bits. Offsets are relative to the report payload,
   after any report ID, and usage ranges may be separated by padding. */
typedef struct TU_ATTR_PACKED {
    uint16_t offset_bits;
    uint16_t size_bits;
    uint16_t usage_min;
    uint16_t usage_max;
} nkro_block_t;

/* Defines information about HID report format for the keyboard. */
typedef struct {
    report_val_t modifier;
    nkro_block_t nkro[MAX_NKRO_BLOCKS];
    uint16_t cc_array[MAX_CC_BUTTONS];
    uint16_t sys_array[MAX_SYS_BUTTONS];
    bool key_array[MAX_KEYS];

    uint8_t report_id;
    uint8_t key_array_idx;
    uint8_t nkro_count;      /* Number of separate NKRO bitmap blocks */
    uint16_t nkro_bit_count; /* Total bits across all bitmap blocks */

    bool uses_report_id;
    bool is_nkro;
    bool cc_is_variable; /* Each media key has its own bit in this report */
} keyboard_t;

typedef struct {
    report_val_t val;
    uint8_t report_id;
    bool is_variable;
    bool is_array;
} report_t;

struct hid_interface_t {
    keyboard_t keyboards[MAX_KEYBOARDS];
    uint8_t num_keyboards;
    mouse_t mouse;
    report_t consumer;
    report_t system;
    uint8_t report_handler[REPORT_ID_MAP_SIZE];
    uint8_t protocol;
    bool uses_report_id;

    /* Which mouse buttons this interface is currently holding down. The one member here
       that keeps changing after the device is set up: everything above is either read out
       of the descriptor or, in protocol's case, settled during enumeration. It lives here
       because the interface is what identifies the device it came from, and because
       tuh_hid_umount_cb clears the whole struct, so unplugging drops these too. */
    uint8_t mouse_buttons;
};

typedef struct {
    report_val_t *map;
    int map_index; /* Index of the current element we've found */
    int report_id; /* Report ID of the current section we're parsing */

    uint32_t usage_count;
    uint16_t usages[HID_MAX_USAGES];
    uint16_t *p_usage;
    uint16_t global_usage;

    usage_range_t usage_ranges[MAX_USAGE_RANGES];
    uint8_t usage_range_count;

    collection_t collection;

    report_offset_map_t report_offsets[MAX_REPORTS_PER_IFACE];
    uint8_t num_report_offsets;

    /* Global and local item tags are 4 bits wide, so each table has 16 slots. */
    item_t globals[16];
    item_t locals[16];
} parser_state_t;

/*=============================================================================*/
