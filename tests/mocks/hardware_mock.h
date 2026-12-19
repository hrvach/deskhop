#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/* Single-threaded SDK queue backend. Unexpected blocking calls are errors. */
typedef unsigned int uint;
typedef struct { bool held; } spin_lock_t;
typedef struct { spin_lock_t *spin_lock; spin_lock_t local; } lock_core_t;
static inline uint next_striped_spin_lock_num(void) { return 0; }
static inline void lock_init(lock_core_t *l, uint n) {
    l->local.held = false;
    l->spin_lock = &l->local;
}
static inline uint32_t spin_lock_blocking(spin_lock_t *l) {
    if (l->held) abort();
    l->held = true;
    return 0;
}
static inline void spin_unlock(spin_lock_t *l, uint32_t save) { l->held = false; }
#define lock_internal_spin_unlock_with_notify(l,s) spin_unlock((l)->spin_lock, s)
#define lock_internal_spin_unlock_with_wait(l,s) abort()

/* The zero-initialized host device starts with an unlocked test guard. */
typedef spin_lock_t critical_section_t;
static inline void critical_section_enter_blocking(critical_section_t *l) { spin_lock_blocking(l); }
static inline void critical_section_exit(critical_section_t *l) { spin_unlock(l, 0); }

uint64_t time_us_64(void);
static inline uint32_t time_us_32(void) { return time_us_64(); }
bool dma_channel_is_busy(uint channel);
void dma_channel_transfer_from_buffer_now(uint channel, const void *data, uint count);
typedef struct { uint32_t transfer_count; } dma_channel_hw_t;
dma_channel_hw_t *dma_channel_hw_addr(uint channel);

/* Link-only dependencies of the production handlers. No real I/O. */
#define FLASH_PAGE_SIZE 256
#define FLASH_SECTOR_SIZE 4096
#define XIP_BASE 0x10000000
#define PPB_BASE 0xe0000000
#define PICO_DEFAULT_LED_PIN 25
#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
#define reset_usb_boot(...) abort()
#define flash_range_erase(...) abort()
#define flash_range_program(...) abort()
#define pico_get_unique_board_id_string(...) abort()
#define watchdog_update() abort()
#define sleep_us(...) abort()
#define hw_write_masked(...) abort()
#define save_and_disable_interrupts() 0u
#define restore_interrupts(x) ((void)(x))
enum gpio_override { GPIO_OVERRIDE_LOW, GPIO_OVERRIDE_NORMAL };
typedef struct { uint32_t scratch[8]; } watchdog_hw_t;
extern watchdog_hw_t *watchdog_hw;
#define sio_hw (&(struct { uint32_t gpio_hi_in; }){0})
static inline unsigned get_core_num(void) { return 0; }
