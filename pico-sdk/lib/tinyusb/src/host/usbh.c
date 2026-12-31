/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED

#include "hcd.h"
#include "tusb.h"
#include "usbh_pvt.h"
#include "hub.h"

//--------------------------------------------------------------------+
// Configuration
//--------------------------------------------------------------------+
#ifndef CFG_TUH_TASK_QUEUE_SZ
  #define CFG_TUH_TASK_QUEUE_SZ   16
#endif

#ifndef CFG_TUH_CONTROL_PENDING_QUEUE_SZ
  #if CFG_TUH_HUB
    #define CFG_TUH_CONTROL_PENDING_QUEUE_SZ 4
  #else
    #define CFG_TUH_CONTROL_PENDING_QUEUE_SZ 2
  #endif
#endif

// the queue's extra entry is the usbh task's alone, see _usbh_pending_ctrl_q:
// with none, other tasks could queue nothing
TU_VERIFY_STATIC(CFG_TUH_CONTROL_PENDING_QUEUE_SZ >= 1, "CFG_TUH_CONTROL_PENDING_QUEUE_SZ must be at least 1");

#ifndef CFG_TUH_INTERFACE_MAX
  #define CFG_TUH_INTERFACE_MAX   8
#endif

enum {
  USBH_CONTROL_RETRY_MAX = 3,
  USBH_ENUM_ROOT_RETRY_MAX = 3, // re-reset and re-enumerate the root port after a failed attach
};

//--------------------------------------------------------------------+
// Weak stubs: invoked if no strong implementation is available
//--------------------------------------------------------------------+
TU_ATTR_WEAK bool hcd_deinit(uint8_t rhport) {
  (void) rhport; return false;
}

TU_ATTR_WEAK bool hcd_configure(uint8_t rhport, uint32_t cfg_id, const void* cfg_param) {
  (void) rhport; (void) cfg_id; (void) cfg_param;
  return false;
}

// HCD without endpoint close (samd, WCH USBFS): tuh_edpt_close() fails, the endpoint stays open
TU_ATTR_WEAK bool hcd_edpt_close(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport; (void) daddr; (void) ep_addr;
  return false;
}

TU_ATTR_WEAK void tuh_enum_descriptor_device_cb(uint8_t daddr, const tusb_desc_device_t *desc_device) {
  (void) daddr; (void) desc_device;
}

TU_ATTR_WEAK bool tuh_enum_descriptor_configuration_cb(uint8_t daddr, uint8_t cfg_index, const tusb_desc_configuration_t *desc_config) {
  (void) daddr; (void) cfg_index; (void) desc_config;
  return true;
}

TU_ATTR_WEAK void tuh_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr) {
  (void) rhport; (void) eventid; (void) in_isr;
}

TU_ATTR_WEAK bool hcd_dcache_clean(const void* addr, uint32_t data_size) {
  (void) addr; (void) data_size;
  return false;
}

TU_ATTR_WEAK bool hcd_dcache_invalidate(const void* addr, uint32_t data_size) {
  (void) addr; (void) data_size;
  return false;
}

TU_ATTR_WEAK bool hcd_dcache_clean_invalidate(const void* addr, uint32_t data_size) {
  (void) addr; (void) data_size;
  return false;
}

TU_ATTR_WEAK usbh_class_driver_t const* usbh_app_driver_get_cb(uint8_t* driver_count) {
  *driver_count = 0;
  return NULL;
}

TU_ATTR_WEAK void tuh_mount_cb(uint8_t daddr) {
  (void) daddr;
}

TU_ATTR_WEAK void tuh_umount_cb(uint8_t daddr) {
  (void) daddr;
}

//--------------------------------------------------------------------+
// Data Structure
//--------------------------------------------------------------------+

// Device Descriptor (without bLength and bDescriptorType header)
typedef struct TU_ATTR_PACKED {
  uint16_t bcdUSB;
  uint8_t  bDeviceClass;
  uint8_t  bDeviceSubClass;
  uint8_t  bDeviceProtocol;
  uint8_t  bMaxPacketSize0;
  uint16_t idVendor;
  uint16_t idProduct;
  uint16_t bcdDevice;
  uint8_t  iManufacturer;
  uint8_t  iProduct;
  uint8_t  iSerialNumber;
  uint8_t  bNumConfigurations;
} desc_device_noheader_t;

TU_VERIFY_STATIC( sizeof(desc_device_noheader_t) == 16u, "size is not correct");

typedef struct {
  tuh_bus_info_t bus_info;
  desc_device_noheader_t desc_device;

  // Device State
  struct TU_ATTR_PACKED {
    volatile uint8_t connected  : 1; // After 1st transfer
    volatile uint8_t addressed  : 1; // After SET_ADDR
    volatile uint8_t configured : 1; // After SET_CONFIG, while class drivers are still being configured
    volatile uint8_t mounted    : 1; // All drivers configured and tuh_mount_cb() invoked
    volatile uint8_t suspended  : 1; // Bus suspended
    volatile uint8_t removing   : 1; // Unplugged, being torn down: tuh_connected() is false from tuh_umount_cb() on
  };

  // Endpoint & Interface
  uint8_t itf2drv[CFG_TUH_INTERFACE_MAX];  // map interface number to driver (0xff is invalid)
  uint8_t ep2drv[CFG_TUH_ENDPOINT_MAX][2]; // map endpoint to driver ( 0xff is invalid ), can use only 4-bit each

  volatile uint8_t ep_status[CFG_TUH_ENDPOINT_MAX][2];

#if CFG_TUH_API_EDPT_XFER
  // TODO array can be CFG_TUH_ENDPOINT_MAX-1
  struct {
    tuh_xfer_cb_t complete_cb;
    uintptr_t user_data;
  }ep_callback[CFG_TUH_ENDPOINT_MAX][2];
#endif

} usbh_device_t;

// sum of end device + hub
#define TOTAL_DEVICES   (CFG_TUH_DEVICE_MAX + CFG_TUH_HUB)

// all devices excluding zero-address
// hub address start from CFG_TUH_DEVICE_MAX+1
// TODO: hub can has its own simpler struct to save memory
static usbh_device_t _usbh_devices[TOTAL_DEVICES];

// Created by the first init and never deleted: a task that passed its check before tuh_deinit() still takes it
// afterwards
#if OSAL_MUTEX_REQUIRED
static osal_mutex_def_t _usbh_mutexdef;
static osal_mutex_t _usbh_mutex;
#else
#define _usbh_mutex   NULL
#endif

// Spinlock for interrupt handler
static OSAL_SPINLOCK_DEF(_usbh_spin, usbh_int_set);

// Event queue: usbh_int_set() is used as mutex in OS NONE config
OSAL_QUEUE_DEF(usbh_int_set, _usbh_qdef, CFG_TUH_TASK_QUEUE_SZ, hcd_event_t);
static osal_queue_t _usbh_q;

#if CFG_TUH_HUB
// Deferred attachment queue, only needed when using hub
OSAL_QUEUE_DEF(usbh_int_set, _usbh_daqdef, CFG_TUH_HUB, hcd_event_t);
static osal_queue_t _usbh_daq;
#endif

// Control transfers: since most controllers do not support multiple control transfers
// on multiple devices concurrently and control transfers are not used much except for
// enumeration, we will only execute control transfers one at a time.
// What a control request carries from its submission to its callback, queued or in the slot
typedef struct {
  uint8_t*      buffer;
  tuh_xfer_cb_t complete_cb;
  uintptr_t     user_data;
} usbh_ctrl_xfer_data_t;

typedef struct {
  usbh_ctrl_xfer_data_t data;

  volatile uint32_t timeout_at_ms; // deadline for the in-flight transfer (CFG_TUH_CONTROL_TIMEOUT_MS)
  volatile uint16_t actual_len;
  volatile uint8_t stage;
  uint8_t daddr;
  uint8_t failed_count;
  uint16_t expired_events; // events processed since the deadline passed (CFG_TUH_CONTROL_TIMEOUT_MS)
} usbh_ctrl_xfer_info_t;

// deadline checks compare (int32_t)(timeout_at_ms - now)
TU_VERIFY_STATIC(CFG_TUH_CONTROL_TIMEOUT_MS > 0 && CFG_TUH_CONTROL_TIMEOUT_MS <= INT32_MAX,
                 "CFG_TUH_CONTROL_TIMEOUT_MS must be in 1..INT32_MAX");

// usbh_defer_func_ms_async() adds 1 ms before the same int32_t deadline check
TU_VERIFY_STATIC(CFG_TUH_ENUM_RESET_ROOT_POST_DELAY_MS >= 0 && CFG_TUH_ENUM_RESET_ROOT_POST_DELAY_MS < INT32_MAX,
                 "CFG_TUH_ENUM_RESET_ROOT_POST_DELAY_MS must be in 0..INT32_MAX-1");

// enum_attempt is uint8_t: a larger limit would wrap it and retry forever
TU_VERIFY_STATIC(CFG_TUH_ENUM_ATTEMPT_MAX >= 1 && CFG_TUH_ENUM_ATTEMPT_MAX <= 256,
                 "CFG_TUH_ENUM_ATTEMPT_MAX must be in 1..256");

typedef struct {
  tusb_defer_func_t func;
  uintptr_t         arg;
  uint32_t          at_ms;
} usbh_call_after_t;

typedef struct {
  tusb_control_request_t setup;
  usbh_ctrl_xfer_data_t  data;
  uint8_t                daddr;
} usbh_pending_ctrl_t;

// FIFO of every control transfer not yet sent, since we only execute 1 control transfer at a time. One entry more than
// CFG_TUH_CONTROL_PENDING_QUEUE_SZ, which only the usbh task may use while the slot is idle: a completion callback's
// first chained request fits even after other tasks refilled the queue, see tuh_control_xfer()
TU_FIFO_DEF(_usbh_pending_ctrl_q, (CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1) * sizeof(usbh_pending_ctrl_t), false);

typedef struct {
  uint8_t enumerating_daddr;  // device address of the device being enumerated
  uint8_t enum_failed_child_daddr; // a failed hub child's address, kept taken until its port is disabled or it is
                                   // unplugged: the child still answers at it while the port is enabled
  uint8_t enum_attempt;       // enumeration attempts used for the current attach
  uint8_t enum_xfer_retry;    // resends used for the current enumeration request, see enum_xfer_retry()
  uint8_t enum_gen;           // bumped when an enumeration attempt starts, carried by its requests: enum_user_data()
  uint8_t attach_debouncing_bm;  // bitmask for roothub port attach debouncing
  uint8_t attach_teardown;    // an attach event is tearing down what was on its port
  uint8_t root_retry_count;   // root port re-enumerations used for the current attachment
  uint8_t root_retry_rhport;  // the port root_retry_count belongs to
  uint8_t task_depth;         // usbh task callbacks may run: usbh_task_run() or an inline EP0 abort, see tuh_deinit()
  uint8_t ctrl_abort_daddr;   // device of the EP0 abort recorded for the usbh task, TUSB_INDEX_INVALID_8 if none
  tuh_bus_info_t dev0_bus;    // bus info for dev0 in enumeration
  usbh_ctrl_xfer_info_t ctrl_xfer_info; // control transfer
  usbh_call_after_t call_after;
  usbh_pending_ctrl_t enum_xfer; // the failed enumeration request enum_xfer_retry() sends again
#if CFG_TUSB_OS_HAS_SCHEDULER
  osal_task_handle_t task_hdl;  // host task handle, lazy-captured on first tuh_task_ext()
#endif
  bool task_stop;               // set in the usbh task by the call tuh_task_stop() queues, consumed by tuh_task_ext()
  bool ctrl_cancelling;         // a removing device's control transfers are being failed: cancel or stale dispatch
  bool deinit_teardown;         // tuh_deinit() or usbh_stack_deinit() runs: tuh_task() returns at once, init and deinit
                                // are refused
} usbh_data_t;

static uint8_t _usbh_controller_id = TUSB_INDEX_INVALID_8;
static usbh_data_t _usbh_data;

typedef struct {
  TUH_EPBUF_TYPE_DEF(tusb_control_request_t, request);
  TUH_EPBUF_DEF(ctrl, CFG_TUH_ENUMERATION_BUFSIZE);
} usbh_epbuf_t;
CFG_TUH_MEM_SECTION static usbh_epbuf_t _usbh_epbuf;

// Enumeration and class drivers read control IN data of up to CFG_TUH_ENUMERATION_BUFSIZE bytes into it: the
// controller may write the last packet in full (TUH_CTRL_BUFSIZE)
TU_VERIFY_STATIC(TUH_CTRL_BUFSIZE(CFG_TUH_ENUMERATION_BUFSIZE) == CFG_TUH_ENUMERATION_BUFSIZE,
                 "CFG_TUH_ENUMERATION_BUFSIZE must be a multiple of 64 with this host controller");

//--------------------------------------------------------------------+
// Class Driver
//--------------------------------------------------------------------+
#if CFG_TUSB_DEBUG >= CFG_TUH_LOG_LEVEL
  #define DRIVER_NAME(_name)  _name
#else
  #define DRIVER_NAME(_name)  NULL
#endif

static usbh_class_driver_t const usbh_class_drivers[] = {
  #if CFG_TUH_CDC
  {
      .name       = DRIVER_NAME("CDC"),
      .init       = cdch_init,
      .deinit     = cdch_deinit,
      .open       = cdch_open,
      .set_config = cdch_set_config,
      .xfer_cb    = cdch_xfer_cb,
      .close      = cdch_close
  },
  #endif

  #if CFG_TUH_MSC
  {
      .name       = DRIVER_NAME("MSC"),
      .init       = msch_init,
      .deinit     = msch_deinit,
      .open       = msch_open,
      .set_config = msch_set_config,
      .xfer_cb    = msch_xfer_cb,
      .close      = msch_close
  },
  #endif

  #if CFG_TUH_AUDIO
  {
      .name       = DRIVER_NAME("AUDIO"),
      .init       = audioh_init,
      .deinit     = audioh_deinit,
      .open       = audioh_open,
      .set_config = audioh_set_config,
      .xfer_cb    = audioh_xfer_cb,
      .close      = audioh_close
  },
  #endif

  #if CFG_TUH_HID
  {
      .name       = DRIVER_NAME("HID"),
      .init       = hidh_init,
      .deinit     = hidh_deinit,
      .open       = hidh_open,
      .set_config = hidh_set_config,
      .xfer_cb    = hidh_xfer_cb,
      .close      = hidh_close
  },
  #endif

  #if CFG_TUH_MIDI
  {
      .name       = DRIVER_NAME("MIDI"),
      .init       = midih_init,
      .deinit     = midih_deinit,
      .open       = midih_open,
      .set_config = midih_set_config,
      .xfer_cb    = midih_xfer_cb,
      .close      = midih_close
  },
  #endif

  #if CFG_TUH_MIDI2
  {
      .name       = DRIVER_NAME("MIDI2"),
      .init       = midih2_init,
      .deinit     = midih2_deinit,
      .open       = midih2_open,
      .set_config = midih2_set_config,
      .xfer_cb    = midih2_xfer_cb,
      .close      = midih2_close
  },
  #endif

  #if CFG_TUH_HUB
  {
      .name       = DRIVER_NAME("HUB"),
      .init       = hub_init,
      .deinit     = hub_deinit,
      .open       = hub_open,
      .set_config = hub_set_config,
      .xfer_cb    = hub_xfer_cb,
      .close      = hub_close
  },
  #endif

};

// Additional class drivers implemented by application
static usbh_class_driver_t const * _app_driver = NULL;
static const uint8_t _builtin_driver_count     = TU_ARRAY_SIZE(usbh_class_drivers);
static uint8_t _app_driver_count               = 0;

#define TOTAL_DRIVER_COUNT    ((uint8_t) (_app_driver_count + _builtin_driver_count))

// virtually joins built-in and application drivers together.
// Application is positioned first to allow overwriting built-in ones.
TU_ATTR_ALWAYS_INLINE static inline usbh_class_driver_t const *get_driver(uint8_t drv_id) {
  usbh_class_driver_t const *driver = NULL;
  if (drv_id < _app_driver_count) {
    driver = &_app_driver[drv_id];
  } else {
    drv_id -= _app_driver_count;
    if (_builtin_driver_count > 0 && drv_id < _builtin_driver_count) {
      driver = &usbh_class_drivers[drv_id];
    }
  }

  return driver;
}

//--------------------------------------------------------------------+
// Function Inline and Prototypes
//--------------------------------------------------------------------+
static void enum_new_device(hcd_event_t* event);
static void enum_delay_async(uintptr_t state);
static void process_remove_event(hcd_event_t *event);
static void mark_device_tree_removing(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port);
static void remove_device_tree(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port);

static bool usbh_edpt_control_open(uint8_t dev_addr, uint8_t max_packet_size);
static inline bool control_xfer_startable(void);
static void control_xfer_start_next(void);
static bool usbh_control_xfer_cb (uint8_t daddr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes);
static void control_xfer_complete(xfer_result_t result);
static void control_xfer_cancel_pending(const usbh_pending_ctrl_t* pending, xfer_result_t result);
static void control_xfer_cancel_device(uint8_t daddr);
static void control_xfer_process_abort(void);
static void control_xfer_abort(xfer_result_t result);

TU_ATTR_ALWAYS_INLINE static inline usbh_device_t* get_device(uint8_t dev_addr) {
  TU_VERIFY(dev_addr > 0 && dev_addr <= TOTAL_DEVICES, NULL);
  return &_usbh_devices[dev_addr-1];
}

TU_ATTR_ALWAYS_INLINE static inline bool is_hub_addr(uint8_t daddr) {
  return (CFG_TUH_HUB > 0) && (daddr > CFG_TUH_DEVICE_MAX); //-V560
}

// One out-of-line copy of each queue operation: osal_none inlines them, and usbh queues from several places.
// The send is reached from hcd_event_handler(), so it is TU_ATTR_FAST_FUNC like its caller.
TU_ATTR_FAST_FUNC static bool usbh_queue_send(osal_queue_t q, hcd_event_t const* event, bool in_isr) {
  return osal_queue_send(q, event, in_isr);
}

static bool usbh_queue_receive(osal_queue_t q, hcd_event_t* event, uint32_t timeout_ms) {
  return osal_queue_receive(q, event, timeout_ms);
}

TU_ATTR_ALWAYS_INLINE static inline bool queue_event(hcd_event_t const * event, bool in_isr) {
  TU_ASSERT(usbh_queue_send(_usbh_q, event, in_isr));
  tuh_event_hook_cb(event->rhport, event->event_id, in_isr);
  return true;
}

// without a scheduler there is one execution context
TU_ATTR_ALWAYS_INLINE static inline bool usbh_in_task(void) {
#if CFG_TUSB_OS_HAS_SCHEDULER
  return osal_task_get_current_handle() == _usbh_data.task_hdl;
#else
  return true;
#endif
}

// Wake the usbh task, from another task, for work it finds in _usbh_data, not in the event. A queue holding events needs
// no wake, the task checks that work on every pass; sending only to an empty one also keeps a blocking RTOS send from
// waiting on a full queue, unless interrupts fill it in between
static void usbh_wake_task(void) {
  if (usbh_in_task() || !osal_queue_empty(_usbh_q)) {
    return;
  }
  const hcd_event_t event = {.rhport = _usbh_controller_id, .event_id = USBH_EVENT_FUNC_CALL};
  if (usbh_queue_send(_usbh_q, &event, false)) {
    tuh_event_hook_cb(event.rhport, event.event_id, false);
  }
}

// true if at_ms has passed (wrap-safe)
TU_ATTR_ALWAYS_INLINE static inline bool deadline_passed(uint32_t at_ms) {
  return (int32_t) (at_ms - tusb_time_millis_api()) <= 0;
}

// Clamp *timeout_ms to the time left until at_ms (wrap-safe); true if at_ms has passed
TU_ATTR_ALWAYS_INLINE static inline bool deadline_clamp(uint32_t at_ms, uint32_t* timeout_ms) {
  const int32_t remain_ms = (int32_t) (at_ms - tusb_time_millis_api());
  if (remain_ms <= 0) {
    *timeout_ms = 0;
    return true;
  }
  if (*timeout_ms > (uint32_t) remain_ms) {
    *timeout_ms = (uint32_t) remain_ms;
  }
  return false;
}

TU_ATTR_ALWAYS_INLINE static inline bool hcd_edpt_xfer_traced(uint8_t rhport, uint8_t daddr, uint8_t ep_addr,
                                                              uint8_t *buffer, uint16_t buflen) {
  TU_SYSVIEW_CALL(CFG_TUSB_SYSVIEW_LEVEL_PORT, TU_SV_ID_HCD_XFER);
  const bool ok = hcd_edpt_xfer(rhport, daddr, ep_addr, buffer, buflen);
  TU_SYSVIEW_RET(CFG_TUSB_SYSVIEW_LEVEL_PORT, TU_SV_ID_HCD_XFER);
  return ok;
}

bool usbh_defer_func_ms_async(uint32_t ms, tusb_defer_func_t func, uintptr_t param) {
  TU_ASSERT(_usbh_data.call_after.func == NULL);
  TU_LOG_USBH("USBH schedule function after %u ms\r\n", (unsigned int)ms);
  _usbh_data.call_after.func  = func;
  _usbh_data.call_after.arg   = param;
  // add one to ensure we wait at least 'ms' milliseconds
  _usbh_data.call_after.at_ms = tusb_time_millis_api() + ms + 1;
  return true;
}

// Close a device in the HCD, then fail all its control transfers, in flight and queued, before the caller closes its
// class drivers: every control callback of the device runs while their state is still valid.
static void usbh_device_close(uint8_t rhport, uint8_t daddr) {
  hcd_device_close(rhport, daddr);

  // tuh_control_xfer() admits under this mutex
  (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
  usbh_device_t* dev = get_device(daddr);
  if (dev != NULL) {
    dev->removing = 1; // every caller clears an addressed device after closing it
  }
  // a failed hub child's port-disable stage runs at enumerating_daddr 0 while the child keeps its own address: closing
  // that address ends the stage too
  const bool is_enumerating = ((daddr == _usbh_data.enumerating_daddr) ||
                               (daddr != 0 && daddr == _usbh_data.enum_failed_child_daddr));
  if (is_enumerating) {
    _usbh_data.enumerating_daddr       = TUSB_INDEX_INVALID_8;
    _usbh_data.enum_failed_child_daddr = 0;
  }
  (void) osal_mutex_unlock(_usbh_mutex);

  if (is_enumerating) {
    // Torn down from outside the enumeration (an unplug, or an attach on its port), which ends its attachment. Waiting
    // in a delay or between transfers, it never reaches enum_full_complete(), so give the root retry budget back here:
    // the next device must not inherit a spent one. enum_teardown() clears enumerating_daddr first, so its own closes
    // keep the budget.
    _usbh_data.root_retry_count = 0;
    // clear enum delay function of the device being removed
    if (_usbh_data.call_after.func == enum_delay_async) {
      _usbh_data.call_after.func = NULL;
    }
  }

  control_xfer_cancel_device(daddr);
}

//--------------------------------------------------------------------+
// Device API
//--------------------------------------------------------------------+
bool tuh_mounted(uint8_t dev_addr) {
  usbh_device_t *dev = get_device(dev_addr);
  TU_VERIFY(dev);
  return dev->configured;
}

bool tuh_connected(uint8_t daddr) {
  if (daddr == 0) {
    return tuh_inited() && _usbh_data.enumerating_daddr == 0; // zero before the first init and during its setup
  } else {
    const usbh_device_t* dev = get_device(daddr);
    TU_VERIFY(dev != NULL);
    return dev->connected && !dev->removing;
  }
}

bool tuh_vid_pid_get(uint8_t dev_addr, uint16_t *vid, uint16_t *pid) {
  *vid = *pid = 0;

  usbh_device_t const *dev = get_device(dev_addr);
  TU_VERIFY(dev && dev->addressed && dev->desc_device.idVendor != 0);

  *vid = dev->desc_device.idVendor;
  *pid = dev->desc_device.idProduct;

  return true;
}

bool tuh_descriptor_get_device_local(uint8_t daddr, tusb_desc_device_t* desc_device) {
  usbh_device_t *dev = get_device(daddr);
  TU_VERIFY(dev && desc_device);

  desc_device->bLength = sizeof(tusb_desc_device_t);
  desc_device->bDescriptorType = TUSB_DESC_DEVICE;
  memcpy((uint8_t*) desc_device + offsetof(tusb_desc_device_t, bcdUSB), &dev->desc_device, sizeof(desc_device_noheader_t));

  return true;
}

tusb_speed_t tuh_speed_get(uint8_t daddr) {
  tuh_bus_info_t bus_info;
  tuh_bus_info_get(daddr, &bus_info);
  return (tusb_speed_t)bus_info.speed;
}

bool tuh_rhport_is_active(uint8_t rhport) {
  return _usbh_controller_id == rhport;
}

bool tuh_rhport_reset_bus(uint8_t rhport, bool active) {
  TU_VERIFY(tuh_rhport_is_active(rhport));
  if (active) {
    hcd_port_reset(rhport);
  } else {
    hcd_port_reset_end(rhport);
  }
  return true;
}

//--------------------------------------------------------------------+
// PUBLIC API (Parameter Verification is required)
//--------------------------------------------------------------------+
bool tuh_configure(uint8_t rhport, uint32_t cfg_id, const void *cfg_param) {
  return hcd_configure(rhport, cfg_id, cfg_param);
}

static void clear_device(usbh_device_t* dev) {
  tu_memclr(dev, sizeof(usbh_device_t));
  (void) memset(dev->itf2drv, TUSB_INDEX_INVALID_8, sizeof(dev->itf2drv)); // invalid mapping
  (void) memset(dev->ep2drv , TUSB_INDEX_INVALID_8, sizeof(dev->ep2drv )); // invalid mapping
}

bool tuh_inited(void) {
  return _usbh_controller_id != TUSB_INDEX_INVALID_8;
}

// Release what tuh_rhport_init()'s stack setup created (not _usbh_mutex); a callback's re-init is refused, this would
// delete its queues
static void usbh_stack_deinit(void) {
  _usbh_data.deinit_teardown = true;

  // Fire FAILED cb for any control xfer still queued so callers aren't stranded, while the class drivers and
  // queues a callback may reach still exist
  usbh_pending_ctrl_t pending;
  while (tu_fifo_read_n(&_usbh_pending_ctrl_q, &pending, sizeof(pending)) == sizeof(pending)) {
    control_xfer_cancel_pending(&pending, XFER_RESULT_FAILED);
  }
  tu_fifo_clear(&_usbh_pending_ctrl_q);

  // Class drivers
  for (uint8_t drv_id = 0; drv_id < TOTAL_DRIVER_COUNT; drv_id++) {
    usbh_class_driver_t const* driver = get_driver(drv_id);
    if (driver && driver->deinit) {
      TU_LOG_USBH("%s deinit\r\n", driver->name);
      driver->deinit();
    }
  }

  (void) osal_queue_delete(_usbh_q);
  _usbh_q = NULL;

  #if CFG_TUH_HUB
  (void) osal_queue_delete(_usbh_daq);
  _usbh_daq = NULL;
  #endif

  osal_spin_deinit(&_usbh_spin);
  _usbh_data.deinit_teardown = false;
}

bool tuh_rhport_init(uint8_t rhport, const tusb_rhport_init_t* rh_init) {
  TU_VERIFY(!_usbh_data.deinit_teardown); // from a teardown's callback, see usbh_stack_deinit()
  if (tuh_rhport_is_active(rhport)) {
    return true; // skip if already initialized
  }
  tu_sysview_init(); // no-op unless a SYSVIEW level is set; here so tuh_init() alone starts recording
#if CFG_TUSB_DEBUG >= CFG_TUH_LOG_LEVEL
  char const* speed_str = 0;
  switch (rh_init->speed) {
    case TUSB_SPEED_HIGH:
      speed_str = "High";
    break;
    case TUSB_SPEED_FULL:
      speed_str = "Full";
    break;
    case TUSB_SPEED_LOW:
      speed_str = "Low";
    break;
    case TUSB_SPEED_AUTO:
      speed_str = "Auto";
    break;
  default:
    break;
  }
  TU_LOG_USBH("USBH init on controller %u, speed = %s\r\n", rhport, speed_str);
#endif

  // Init host stack if not already
  if (!tuh_inited()) {
    TU_LOG_INT_USBH(sizeof(usbh_data_t));
    TU_LOG_INT_USBH(sizeof(usbh_device_t));
    TU_LOG_INT_USBH(sizeof(hcd_event_t));
    TU_LOG_INT_USBH(sizeof(tuh_xfer_t));
    TU_LOG_INT_USBH(sizeof(tu_fifo_t));
    TU_LOG_INT_USBH(sizeof(tu_edpt_stream_t));

    osal_spin_init(&_usbh_spin);

    // Event queue
    _usbh_q = osal_queue_create(&_usbh_qdef);
    TU_ASSERT(_usbh_q != NULL);

  #if CFG_TUH_HUB
    // Deferred attachment queue
    _usbh_daq = osal_queue_create(&_usbh_daqdef);
    TU_ASSERT(_usbh_daq != NULL);
  #endif

  #if OSAL_MUTEX_REQUIRED
    if (_usbh_mutex == NULL) {
      _usbh_mutex = osal_mutex_create(&_usbh_mutexdef);
    }
    TU_ASSERT(_usbh_mutex);
    tu_sysview_name_resource(_usbh_mutex, "usbh_mutex");
  #endif

    // Get application driver if available
    _app_driver = usbh_app_driver_get_cb(&_app_driver_count);
    TU_ASSERT(_app_driver_count + _builtin_driver_count <= UINT8_MAX);

    // Device
    tu_memclr(_usbh_devices, sizeof(_usbh_devices));
    tu_memclr(&_usbh_data, sizeof(_usbh_data));

    _usbh_controller_id = TUSB_INDEX_INVALID_8;
    _usbh_data.enumerating_daddr = TUSB_INDEX_INVALID_8;
    _usbh_data.ctrl_abort_daddr  = TUSB_INDEX_INVALID_8;

    for (uint8_t i = 0; i < TOTAL_DEVICES; i++) {
      clear_device(&_usbh_devices[i]);
    }

    // Class drivers
    for (uint8_t drv_id = 0; drv_id < TOTAL_DRIVER_COUNT; drv_id++) {
      usbh_class_driver_t const* driver = get_driver(drv_id);
      if (driver != NULL) {
        TU_LOG_USBH("%s init\r\n", driver->name);
        driver->init();
      }
    }
  }

  // Init host controller; restore the id on failure so a retry is not skipped as already active
  const uint8_t prev_controller_id = _usbh_controller_id;
  _usbh_controller_id = rhport;
  if (!hcd_init(rhport, rh_init)) {
    _usbh_controller_id = prev_controller_id;
    if (!tuh_inited()) {
      usbh_stack_deinit(); // a retry re-runs stack setup, which would leak dynamically allocated queues
    }
    TU_ASSERT(false);
  }
  hcd_int_enable(rhport);

  return true;
}

bool tuh_deinit(uint8_t rhport) {
  // not from a callback of the usbh task or of a teardown: the caller goes on using the queues
  TU_VERIFY(_usbh_data.task_depth == 0 && !_usbh_data.deinit_teardown);
  if (!tuh_rhport_is_active(rhport)) {
    return true;
  }

  // remove all devices on this rhport, dev0 included, as an unplug of the whole port does, while the controller is up
  hcd_event_t remove_event = { .rhport = rhport, .event_id = HCD_EVENT_DEVICE_REMOVE }; // hub_addr = hub_port = 0
  _usbh_data.deinit_teardown = true;
  process_remove_event(&remove_event);
  _usbh_data.deinit_teardown = false;

  // deinit host controller
  hcd_int_disable(rhport);
  TU_ASSERT(hcd_deinit(rhport));
  _usbh_controller_id = TUSB_INDEX_INVALID_8;

  // deinit host stack if no controller is active
  if (!tuh_inited()) {
    usbh_stack_deinit();
  }

  return true;
}

bool tuh_task_event_ready(void) {
  if (!tuh_inited() || _usbh_data.deinit_teardown || _usbh_data.ctrl_cancelling) {
    return false; // not initialized, tuh_deinit() is removing devices, or a cancel callback runs: tuh_task() skips
  }
  if (!osal_queue_empty(_usbh_q)) {
    return true;
  }

  #if CFG_TUH_HUB
  if (_usbh_data.enumerating_daddr == TUSB_INDEX_INVALID_8 && !osal_queue_empty(_usbh_daq)) {
    return true;
  }
  #endif

  // Pending control xfer waiting for an idle slot, or another task's EP0 abort, whose wake a pass may consume at its
  // event limit before carrying it out
  if (control_xfer_startable() || _usbh_data.ctrl_abort_daddr != TUSB_INDEX_INVALID_8) {
    return true;
  }

  if (_usbh_data.call_after.func && deadline_passed(_usbh_data.call_after.at_ms)) {
    return true;
  }

  // in-flight control transfer watchdog expired
  if (_usbh_data.ctrl_xfer_info.stage != CONTROL_STAGE_IDLE &&
      deadline_passed(_usbh_data.ctrl_xfer_info.timeout_at_ms)) {
    return true;
  }

  return false;
}

// One dequeued event; false stops tuh_task_ext() (a failed assertion or a gone device)
static bool usbh_process_event(hcd_event_t* event, bool in_isr) {
  (void) in_isr; // only a hub defers attaches
  switch (event->event_id) {
    case HCD_EVENT_DEVICE_ATTACH:
      // Should we miss the hub detach event due to high traffic, Or due to physical debouncing, some devices can
      // cause multiple attaches (actually reset) without a detached event.
      // Force remove currently mounted with the same bus info (rhport, hub addr, hub port) if exists
      // Flagged because this teardown fails any in-flight enumeration, and its completion would
      // otherwise ask for a roothub retry of the very attach being handled here.
      _usbh_data.attach_teardown = 1;
      process_remove_event(event);
      _usbh_data.attach_teardown = 0;

      // due to the shared control buffer, we must fully complete enumerating one device first.
      if (_usbh_data.enumerating_daddr == TUSB_INDEX_INVALID_8) {
        // New device attached and we are ready
        TU_LOG_USBH("[%u:] USBH Device Attach\r\n", event->rhport);
        _usbh_data.enumerating_daddr = 0; // enumerate new device with address 0
        enum_new_device(event);
      }
#if CFG_TUH_HUB
      else {
        TU_LOG_USBH("[%u:] USBH Defer Attach until current enumeration complete\r\n", event->rhport);
        TU_ASSERT(usbh_queue_send(_usbh_daq, event, in_isr), false);
      }
#endif
      break;

    case HCD_EVENT_DEVICE_REMOVE:
      TU_LOG_USBH("[%u:%u:%u] USBH Device Removed\r\n", event->rhport, event->connection.hub_addr, event->connection.hub_port);
      process_remove_event(event);
      break;

    case HCD_EVENT_XFER_COMPLETE: {
      uint8_t const ep_addr = event->xfer_complete.ep_addr;
      uint8_t const epnum = tu_edpt_number(ep_addr);
      uint8_t const ep_dir = (uint8_t) tu_edpt_dir(ep_addr);

      TU_LOG_USBH("[:%u] on EP %02X with %u bytes: %s\r\n",
                  event->dev_addr, ep_addr, (unsigned int) event->xfer_complete.len, tu_str_xfer_result[event->xfer_complete.result]);

      if (event->dev_addr == 0) {
        // device 0 only has control endpoint
        TU_ASSERT(epnum == 0, false);
        usbh_control_xfer_cb(event->dev_addr, ep_addr, (xfer_result_t) event->xfer_complete.result, event->xfer_complete.len);
      } else {
        usbh_device_t* dev = get_device(event->dev_addr);
        if (!(dev && dev->connected)) {
          return false;
        }

        // clear busy and claimed
        dev->ep_status[epnum][ep_dir] &= (uint8_t) ~(TU_EDPT_STATE_BUSY | TU_EDPT_STATE_CLAIMED);

        if (0 == epnum) {
          usbh_control_xfer_cb(event->dev_addr, ep_addr, (xfer_result_t) event->xfer_complete.result, event->xfer_complete.len);
        } else {
          // Prefer application callback over built-in one if available. This occurs when tuh_edpt_xfer() is used
          // with enabled driver e.g HID endpoint
          #if CFG_TUH_API_EDPT_XFER
          tuh_xfer_cb_t const complete_cb = dev->ep_callback[epnum][ep_dir].complete_cb;
          if (complete_cb != NULL) {
            // re-construct xfer info
            tuh_xfer_t xfer = {
                .daddr       = event->dev_addr,
                .ep_addr     = ep_addr,
                .result      = (xfer_result_t)event->xfer_complete.result,
                .actual_len  = event->xfer_complete.len,
                .buflen      = 0,    // not available
                .buffer      = NULL, // not available
                .complete_cb = complete_cb,
                .user_data   = dev->ep_callback[epnum][ep_dir].user_data
            };
            complete_cb(&xfer);
          }else
          #endif
          {
            uint8_t drv_id = dev->ep2drv[epnum][ep_dir];
            usbh_class_driver_t const* driver = get_driver(drv_id);
            if (driver != NULL) {
              TU_LOG_USBH("  %s xfer callback\r\n", driver->name);
              driver->xfer_cb(event->dev_addr, ep_addr, (xfer_result_t) event->xfer_complete.result,
                              event->xfer_complete.len);
            } else {
              // no driver/callback responsible for this transfer
              TU_ASSERT(false, false);
            }
          }
        }
      }
      break;
    }

    case USBH_EVENT_FUNC_CALL:
      if (event->func_call.func != NULL) {
        event->func_call.func(event->func_call.param);
      }
      break;

    default:
      // unknown event
      break;
  }
  return true;
}

/* USB Host Driver task
 * This top level thread manages all host controller event and delegates events to class-specific drivers.
 * This should be called periodically within the mainloop or rtos thread.
 *
   @code
    int main(void) {
      application_init();
      tusb_init(0, TUSB_ROLE_HOST);

      while(1) { // the mainloop
        application_code();
        if (tuh_task()) { // tinyusb host task, true once tuh_task_stop() is seen
          break;
        }
      }
      tusb_deinit(0); // same task as tuh_task()
    }
    @endcode
 */
static bool usbh_task_loop(uint32_t timeout_ms, bool in_isr, bool stoppable) {
  // Skip if stack is not initialized, or from tuh_umount_cb() in tuh_deinit(): a queued event for the port would tear
  // down again, or enumerate on, a controller being stopped
  if (!tuh_inited() || _usbh_data.deinit_teardown) {
    return true;
  }

  // A cancel callback driving tuh_task() must not dispatch the device's next queued request, nor process an event
  // that closes or reuses state while the cancel still owns its callbacks.
  if (_usbh_data.ctrl_cancelling) {
    return false;
  }

#if CFG_TUSB_OS == OPT_OS_NONE
  // Include deferred work; avoid masking USB interrupts when the task is idle. A stop consumed from the queue by a
  // non-stoppable poll (a sync control transfer) is left set and must still end the next tuh_task().
  if (!(stoppable && _usbh_data.task_stop) && !tuh_task_event_ready()) {
    return false;
  }
#endif

  (void) in_isr; // not implemented yet

#if CFG_TUSB_OS_HAS_SCHEDULER
  // Save task handle on 1st run
  if (_usbh_data.task_hdl == NULL) {
    _usbh_data.task_hdl = osal_task_get_current_handle();
  }
#endif

  // Loop until there are no more events in the queue or CFG_TUH_TASK_EVENTS_PER_RUN is reached
  for (unsigned epr = 0;; epr++) {
    if (stoppable && _usbh_data.task_stop) {
      _usbh_data.task_stop = false;
      TU_LOG_USBH("USBH task stop\r\n");
      return true; // events queued after the stop wait for the next run, or are dropped by tuh_deinit()
    }

  #if CFG_TUH_TASK_EVENTS_PER_RUN > 0
    if (epr >= CFG_TUH_TASK_EVENTS_PER_RUN) {
      TU_LOG_USBH("USBH event limit (" TU_XSTRING(CFG_TUH_TASK_EVENTS_PER_RUN) ") reached\r\n");
      break;
    }
  #endif

    control_xfer_process_abort();

    // Process call_after_ms function if ms is reached
    tusb_defer_func_t after_cb = _usbh_data.call_after.func;
    if (after_cb && deadline_passed(_usbh_data.call_after.at_ms)) {
      TU_LOG_USBH("USBH invoke scheduled function\r\n");
      _usbh_data.call_after.func = NULL;
      after_cb(_usbh_data.call_after.arg);
    }

    control_xfer_start_next();
    if (control_xfer_startable()) {
      // requests a callback queued during this pass get no wake event: allow tuh_task() to exit without blocking, its
      // next run carries them out
      timeout_ms = 0;
    }

    // a request control_xfer_start_next() failed may schedule a function from its callback too
    if (_usbh_data.call_after.func != NULL) {
      (void) deadline_clamp(_usbh_data.call_after.at_ms, &timeout_ms);
    }

    // Control transfer watchdog, e.g. the device NAKs a stage forever or a completion was lost. A completion already
    // queued must win over a synthesized timeout, so an expired transfer fires once the queue is found empty, or once a
    // queue depth of events has been processed since it expired (sustained traffic). After control_xfer_start_next(),
    // which can set a fresh deadline.
    usbh_ctrl_xfer_info_t* ctrl_info = &_usbh_data.ctrl_xfer_info;
    const bool ctrl_xfer_expired = (ctrl_info->stage != CONTROL_STAGE_IDLE &&
                                    deadline_clamp(ctrl_info->timeout_at_ms, &timeout_ms));
    if (ctrl_xfer_expired && ctrl_info->expired_events >= CFG_TUH_TASK_QUEUE_SZ) {
      control_xfer_abort(XFER_RESULT_TIMEOUT);
      continue;
    }

    // initialized: the queue copies a run-time item length, which gcc's LTO cannot prove fills the event
    hcd_event_t event = { 0 };

  #if CFG_TUH_HUB
    // Get deferred device attachments if none is enumerating
    bool has_deferred_attach = false;
    if (_usbh_data.enumerating_daddr == TUSB_INDEX_INVALID_8) {
      // zero wait to avoid blocking the main event queue
      has_deferred_attach = usbh_queue_receive(_usbh_daq, &event, 0);
    }

    if (!has_deferred_attach) // skip event queue to process deferred attach
  #endif
    {
      if (!usbh_queue_receive(_usbh_q, &event, timeout_ms)) {
        if (ctrl_xfer_expired) {
          control_xfer_abort(XFER_RESULT_TIMEOUT);
        }
        return false;
      }
      if (ctrl_xfer_expired) {
        ctrl_info->expired_events++;
      }
    }

    TU_SYSVIEW_CALL(CFG_TUSB_SYSVIEW_LEVEL_USB, TU_SV_ID_TUH_TASK);
    bool const cont = usbh_process_event(&event, in_isr);
    TU_SYSVIEW_RET(CFG_TUSB_SYSVIEW_LEVEL_USB, TU_SV_ID_TUH_TASK);
    if (!cont) {
      return false;
    }

    // reports too in a dual-role build: the device task may be idle (dynamic_switch in host mode)
    tu_sysview_stack_report(TUSB_ROLE_HOST);

    // allow to exit tuh_task() if there is no event in the next run
    timeout_ms = 0;
  }

  return false;
}

// stoppable is false for the stack's own polling (sync control transfers without a scheduler), which must not
// consume a stop meant for the application's tuh_task() loop
static bool usbh_task_run(uint32_t timeout_ms, bool in_isr, bool stoppable) {
  _usbh_data.task_depth++;
  const bool stopped = usbh_task_loop(timeout_ms, in_isr, stoppable);
  _usbh_data.task_depth--;
  return stopped;
}

bool tuh_task_ext(uint32_t timeout_ms, bool in_isr) {
  return usbh_task_run(timeout_ms, in_isr, true);
}

static void task_stop_call(void* param) {
  (void) param;
  _usbh_data.task_stop = true;
}

bool tuh_task_stop(void) {
  TU_VERIFY(tuh_inited());

  // The flag is set by the usbh task itself, after the events queued before it: the send below is done
  // before tuh_task() can return and tuh_deinit() delete the queue, and a send waiting on a full queue is
  // released by the task draining it.
  hcd_event_t event = { 0 };
  event.rhport          = _usbh_controller_id;
  event.event_id        = USBH_EVENT_FUNC_CALL;
  event.func_call.func  = task_stop_call;
  event.func_call.param = NULL;
  TU_VERIFY(usbh_queue_send(_usbh_q, &event, false));
  tuh_event_hook_cb(event.rhport, event.event_id, false);
  return true;
}

//--------------------------------------------------------------------+
// Control transfer
//--------------------------------------------------------------------+

TU_ATTR_ALWAYS_INLINE static inline uint16_t control_xfer_pending_count(void) {
  return (uint16_t) (tu_fifo_count(&_usbh_pending_ctrl_q) / sizeof(usbh_pending_ctrl_t));
}

TU_ATTR_ALWAYS_INLINE static inline bool control_xfer_in_slot(uint8_t daddr) {
  return _usbh_data.ctrl_xfer_info.stage != CONTROL_STAGE_IDLE && _usbh_data.ctrl_xfer_info.daddr == daddr;
}

// Release the control slot, and an EP0 abort recorded for its device: that request ended first, the abort must not move
// on to the device's next one
static void control_xfer_release_slot(void) {
  (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
  _usbh_data.ctrl_xfer_info.stage = CONTROL_STAGE_IDLE;
  if (_usbh_data.ctrl_abort_daddr == _usbh_data.ctrl_xfer_info.daddr) {
    _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8;
  }
  (void) osal_mutex_unlock(_usbh_mutex);
}

// Carries both fields the sync waiter cares about, captured by its callback from the finished request's copy: the slot
// may already hold the next request
typedef struct {
  volatile xfer_result_t result;
  volatile uint32_t      actual_len;
} control_xfer_sync_param_t;

static void control_xfer_sync_complete(tuh_xfer_t* xfer) {
  control_xfer_sync_param_t* s = (control_xfer_sync_param_t*) xfer->user_data;
  s->actual_len = xfer->actual_len;
  s->result     = xfer->result;
}

// One step of a synchronous wait loop, giving the usbh task a chance to progress; the caller re-checks its condition
static void usbh_sync_wait(void) {
  // - OS_HAS_SCHEDULER: delay 1 ms
  // - Otherwise: single execution context; drive the loop ourselves to progress the queue and the in-flight transfer.
#if CFG_TUSB_OS_HAS_SCHEDULER
  osal_task_delay(1);
#else
  (void) usbh_task_run(0, false, false);
#endif
}

// Queue a request and wake the usbh task; false on a full queue, or with *connected false if its device is gone
static bool control_xfer_enqueue(const usbh_pending_ctrl_t* entry, bool* connected) {
  *connected = false;
  TU_VERIFY(tuh_inited()); // _usbh_mutex exists from the first init
  bool is_queued = false;
  (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
  // under the mutex usbh_device_close() takes, so nothing is queued for a device after its drain
  *connected = tuh_connected(entry->daddr);
  if (*connected) {
    const bool slot_idle = (_usbh_data.ctrl_xfer_info.stage == CONTROL_STAGE_IDLE);
    const uint16_t queue_depth = CFG_TUH_CONTROL_PENDING_QUEUE_SZ + ((slot_idle && usbh_in_task()) ? 1 : 0);
    if (control_xfer_pending_count() < queue_depth) {
      is_queued = (tu_fifo_write_n(&_usbh_pending_ctrl_q, entry, sizeof(*entry)) == sizeof(*entry));
    }
  }
  (void) osal_mutex_unlock(_usbh_mutex);
  if (is_queued) {
    usbh_wake_task(); // a host task blocked in its queue wait has not seen the request
  }
  return is_queued;
}

// TODO timeout_ms is not supported yet
bool tuh_control_xfer (tuh_xfer_t* xfer) {
  const uint8_t daddr = xfer->daddr;
  TU_VERIFY(daddr <= TOTAL_DEVICES && xfer->ep_addr == 0 && xfer->setup); // EP0 with setup packet
#if TUP_HCD_MEM_ALIGN > 1
  // The data stage buffer must meet the host controller's alignment (TUP_HCD_MEM_ALIGN), see usbh_edpt_xfer.
  // Without a data stage the HCD never touches it: SETUP is sent from _usbh_epbuf, the status stage has no buffer.
  TU_ASSERT(xfer->setup->wLength == 0 || (((uintptr_t) xfer->buffer) & (TUP_HCD_MEM_ALIGN - 1u)) == 0);
#endif

  // Every request is queued; only the usbh task starts it, see control_xfer_start_next()
  usbh_pending_ctrl_t entry = {
    .setup = *xfer->setup,
    .data  = {.buffer = xfer->buffer, .complete_cb = xfer->complete_cb, .user_data = xfer->user_data},
    .daddr = daddr
  };
  const bool is_nonblocking = (xfer->complete_cb != NULL);
  bool connected;
  if (is_nonblocking) {
    return control_xfer_enqueue(&entry, &connected);
  }

  // sync: wait for its callback, which captures result and actual_len
#if CFG_TUSB_OS_HAS_SCHEDULER
  // from a host-stack callback it would deadlock: the usbh task cannot wait on its own queue, chain async instead.
  // Without a scheduler the sync wait drives the loop itself.
  TU_ASSERT(!usbh_in_task());
#else
  // from a callback failing a removing device's transfer: usbh_task_run() does nothing then, it would never complete
  TU_VERIFY(!_usbh_data.ctrl_cancelling);
#endif
  // from a tuh_deinit() callback it never completes: the task loop it relies on is skipped until teardown ends
  TU_VERIFY(!_usbh_data.deinit_teardown);

  volatile control_xfer_sync_param_t sync_state = {.result = XFER_RESULT_INVALID, .actual_len = 0};
  entry.data.complete_cb = control_xfer_sync_complete;
  entry.data.user_data   = (uintptr_t) &sync_state;
  while (!control_xfer_enqueue(&entry, &connected)) {
    TU_VERIFY(connected); // gone, else the queue is full: wait for room
    usbh_sync_wait();
  }

  // No tuh_connected() escape needed: a removal or tuh_deinit() fails the request, queued or in flight, which fires
  // control_xfer_sync_complete and unblocks this poll.
  while (sync_state.result == XFER_RESULT_INVALID) {
    usbh_sync_wait();
  }

  // Forward to caller (xfer->user_data, if set, is a xfer_result_t pointer).
  if (xfer->user_data != 0) {
    *((xfer_result_t*) xfer->user_data) = sync_state.result;
  }
  xfer->result     = sync_state.result;
  xfer->actual_len = sync_state.actual_len;

  return true;
}

// Work for control_xfer_start_next(): a queued request for the idle slot
TU_ATTR_ALWAYS_INLINE static inline bool control_xfer_startable(void) {
  return _usbh_data.ctrl_xfer_info.stage == CONTROL_STAGE_IDLE && !tu_fifo_empty(&_usbh_pending_ctrl_q);
}

// Start the queue's next request in the idle slot, failing each head it cannot start before taking the next, so
// callbacks keep the submit order. Usbh task only: it is the queue's only reader. Bounded by the requests queued on
// entry: a retry queued from a failure's callback waits for a later pass, so the usbh task still reaches its events.
static void control_xfer_start_next(void) {
  usbh_ctrl_xfer_info_t* ctrl_info = &_usbh_data.ctrl_xfer_info;
  if (ctrl_info->stage != CONTROL_STAGE_IDLE) {
    return; // only the usbh task changes stage, so a busy slot needs no lock to see
  }

  for (uint16_t count = control_xfer_pending_count(); count > 0; count--) {
    usbh_pending_ctrl_t head;
    (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
    if (ctrl_info->stage != CONTROL_STAGE_IDLE ||
        tu_fifo_read_n(&_usbh_pending_ctrl_q, &head, sizeof(head)) != sizeof(head)) {
      (void) osal_mutex_unlock(_usbh_mutex);
      return;
    }
    // a removing device's request, e.g. queued from another device's teardown callback: fail it unsent
    const bool is_stale = !tuh_connected(head.daddr);
    if (!is_stale) {
      ctrl_info->timeout_at_ms  = tusb_time_millis_api() + CFG_TUH_CONTROL_TIMEOUT_MS;
      ctrl_info->expired_events = 0;
      ctrl_info->stage          = CONTROL_STAGE_SETUP;
      ctrl_info->daddr          = head.daddr;
      ctrl_info->actual_len     = 0;
      ctrl_info->failed_count   = 0;
      ctrl_info->data           = head.data;
      _usbh_epbuf.request       = head.setup;
    }
    (void) osal_mutex_unlock(_usbh_mutex);

    if (!is_stale) {
      TU_LOG_USBH("[%u:%u] %s: ", usbh_get_rhport(head.daddr), head.daddr,
                  (head.setup.bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD && head.setup.bRequest <= TUSB_REQ_SYNCH_FRAME) ?
                      tu_str_std_request[head.setup.bRequest] : "Class Request");
      TU_LOG_BUF_USBH(&head.setup, 8);
      if (hcd_setup_send(usbh_get_rhport(head.daddr), head.daddr, (uint8_t const *) &_usbh_epbuf.request)) {
        return;
      }
      control_xfer_release_slot();
    }
    // a stale request's callback may drive tuh_task(), which must not process events while the removal is in progress;
    // a refused one's may still wait on a sync request. Entered only with ctrl_cancelling false: usbh_task_run() skips
    // while cancelling
    _usbh_data.ctrl_cancelling = is_stale;
    control_xfer_cancel_pending(&head, XFER_RESULT_FAILED);
    _usbh_data.ctrl_cancelling = false;
  }
}

static bool usbh_control_xfer_cb (uint8_t daddr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  (void) ep_addr;

  const uint8_t rhport = usbh_get_rhport(daddr);
  tusb_control_request_t const * request = &_usbh_epbuf.request;
  usbh_ctrl_xfer_info_t* ctrl_info = &_usbh_data.ctrl_xfer_info;

  // Drop stale completions: slot already released (abort/close fired its cb)
  // or now owns a different device's xfer (a pending entry was dispatched).
  if (ctrl_info->stage == CONTROL_STAGE_IDLE || ctrl_info->daddr != daddr) {
    return true;
  }

  switch (result) {
    case XFER_RESULT_STALLED:
      TU_LOG_USBH("[%u:%u] Control STALLED, xferred_bytes = %" PRIu32 "\r\n", rhport, daddr, xferred_bytes);
      TU_LOG_BUF_USBH(request, 8);
      control_xfer_complete(result);
    break;

    case XFER_RESULT_FAILED:
      if (tuh_connected(daddr) && ctrl_info->failed_count < USBH_CONTROL_RETRY_MAX) {
        TU_LOG_USBH("[%u:%u] Control FAILED %u/%u, retrying\r\n", rhport, daddr, ctrl_info->failed_count+1, USBH_CONTROL_RETRY_MAX);
        ctrl_info->stage = CONTROL_STAGE_SETUP;
        ctrl_info->failed_count++;
        ctrl_info->actual_len = 0;
        if (!hcd_setup_send(rhport, daddr, (uint8_t const *) request)) {
          control_xfer_complete(XFER_RESULT_FAILED);
          return false;
        }
      } else {
        TU_LOG_USBH("[%u:%u] Control FAILED, xferred_bytes = %" PRIu32 "\r\n", rhport, daddr, xferred_bytes);
        TU_LOG_BUF_USBH(request, 8);
        control_xfer_complete(result);
      }
    break;

    case XFER_RESULT_SUCCESS:
      switch(ctrl_info->stage) {
        case CONTROL_STAGE_SETUP:
          if (request->wLength > 0) {
            // DATA stage: initial data toggle is always 1
            ctrl_info->stage = CONTROL_STAGE_DATA;
            const uint8_t ep_data = tu_edpt_addr(0, request->bmRequestType_bit.direction);
            if (!hcd_edpt_xfer_traced(rhport, daddr, ep_data, ctrl_info->data.buffer, request->wLength)) {
              control_xfer_complete(XFER_RESULT_FAILED);
              return false;
            }
            return true;
          }
          TU_ATTR_FALLTHROUGH;

        case CONTROL_STAGE_DATA: {
            if (request->wLength > 0) {
              TU_LOG_USBH("[%u:%u] Control data:\r\n", rhport, daddr);
              TU_LOG_MEM_USBH(ctrl_info->data.buffer, xferred_bytes, 2);
            }
            ctrl_info->actual_len = (uint16_t) xferred_bytes;

            // ACK stage: toggle is always 1
            ctrl_info->stage = CONTROL_STAGE_ACK;
            const uint8_t ep_status = tu_edpt_addr(0, 1 - request->bmRequestType_bit.direction);
            if (!hcd_edpt_xfer_traced(rhport, daddr, ep_status, NULL, 0)) {
              control_xfer_complete(XFER_RESULT_FAILED);
              return false;
            }
            break;
          }

        case CONTROL_STAGE_ACK: {
          // Abort all pending transfers if SET_CONFIGURATION request
          // NOTE: should we force closing all non-control endpoints in the future?
          if (request->bRequest == TUSB_REQ_SET_CONFIGURATION && request->bmRequestType == 0x00) {
            for(uint8_t epnum=1; epnum<CFG_TUH_ENDPOINT_MAX; epnum++) {
              for(uint8_t dir=0; dir<2; dir++) {
                tuh_edpt_abort_xfer(daddr, tu_edpt_addr(epnum, dir));
              }
            }
          }

          control_xfer_complete(result);
          break;
        }

        default: return false; // unsupported stage
      }
      break;

    default: return false; // unsupported result
  }

  return true;
}

// Complete the transfer in the control slot and release the slot
static void control_xfer_complete(xfer_result_t result) {
  TU_LOG_USBH("\r\n");
  const usbh_ctrl_xfer_info_t* ctrl_info = &_usbh_data.ctrl_xfer_info;

  // duplicate xfer since user can execute control transfer within callback
  tusb_control_request_t const request = _usbh_epbuf.request;
  tuh_xfer_t xfer_temp = {
    .daddr       = ctrl_info->daddr,
    .ep_addr     = 0,
    .result      = result,
    .setup       = &request,
    .actual_len  = (uint32_t) ctrl_info->actual_len,
    .buffer      = ctrl_info->data.buffer,
    .complete_cb = ctrl_info->data.complete_cb,
    .user_data   = ctrl_info->data.user_data
  };

  control_xfer_release_slot();

  if (xfer_temp.complete_cb != NULL) {
    xfer_temp.complete_cb(&xfer_temp);
  }
}

// End a request already taken off the FIFO, never sent: FAILED when its device is removed or the host deinits, ABORTED
// by tuh_edpt_abort_xfer(). The control slot is not touched, it may hold another device's transfer.
static void control_xfer_cancel_pending(const usbh_pending_ctrl_t* pending, xfer_result_t result) {
  tuh_xfer_t xfer_temp = {
    .daddr       = pending->daddr,
    .ep_addr     = 0,
    .result      = result,
    .setup       = &pending->setup,
    .actual_len  = 0,
    .buffer      = pending->data.buffer,
    .complete_cb = pending->data.complete_cb,
    .user_data   = pending->data.user_data
  };

  if (xfer_temp.complete_cb != NULL) {
    xfer_temp.complete_cb(&xfer_temp);
  }
}

// Under _usbh_mutex, from any task: the FIFO is only read, since the usbh task checks it without the mutex and must not
// find it empty while a request is queued
static bool control_xfer_is_queued(uint8_t daddr) {
  tu_fifo_buffer_info_t info;
  tu_fifo_get_read_info(&_usbh_pending_ctrl_q, &info);
  const uint16_t total = (uint16_t) (info.linear.len + info.wrapped.len);
  // an entry never straddles the wrap: the FIFO's depth is a multiple of its size
  for (uint16_t i = 0; i < total; i = (uint16_t) (i + sizeof(usbh_pending_ctrl_t))) {
    const uint8_t* entry = (i < info.linear.len) ? &info.linear.ptr[i] : &info.wrapped.ptr[i - info.linear.len];
    if (entry[offsetof(usbh_pending_ctrl_t, daddr)] == daddr) {
      return true;
    }
  }
  return false;
}

// Under _usbh_mutex, usbh task only: take daddr's oldest queued request off the FIFO; the others keep their order
static bool control_xfer_take_queued(uint8_t daddr, usbh_pending_ctrl_t* out) {
  bool found = false;
  for (uint16_t count = control_xfer_pending_count(); count > 0; count--) {
    usbh_pending_ctrl_t entry;
    (void) tu_fifo_read_n(&_usbh_pending_ctrl_q, &entry, sizeof(entry));
    if (!found && entry.daddr == daddr) {
      found = true;
      *out  = entry;
      continue;
    }
    (void) tu_fifo_write_n(&_usbh_pending_ctrl_q, &entry, sizeof(entry)); // fits: one entry was just read
  }
  return found;
}

// Fail every control transfer of daddr: the one in flight, then the queued ones in submit order, and drop an EP0 abort
// recorded for it, which a reused address must not inherit. Nests when a removed hub's request ends dev0's enumeration
// below it, which closes dev0: the inner cancel keeps the outer's flag.
static void control_xfer_cancel_device(uint8_t daddr) {
  const bool was_cancelling = _usbh_data.ctrl_cancelling;
  _usbh_data.ctrl_cancelling = true;

  if (control_xfer_in_slot(daddr)) {
    control_xfer_complete(XFER_RESULT_FAILED);
  }

  while (true) {
    usbh_pending_ctrl_t pending;
    (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
    if (_usbh_data.ctrl_abort_daddr == daddr) {
      _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8;
    }
    const bool found = control_xfer_take_queued(daddr, &pending);
    (void) osal_mutex_unlock(_usbh_mutex);
    if (!found) {
      break;
    }
    control_xfer_cancel_pending(&pending, XFER_RESULT_FAILED);
  }

  _usbh_data.ctrl_cancelling = was_cancelling;
}

// Abort the slot's request in the HCD on the endpoint its stage is active on, whatever EP0 address a caller named:
// some HCDs (samd, stm32_fsdev) abort only the direction given. A completion the HCD still delivers is dropped as
// stale unless the same device already has a new transfer in flight (#4070).
static void control_xfer_abort(xfer_result_t result) {
  const uint8_t daddr = _usbh_data.ctrl_xfer_info.daddr;
  const uint8_t dir   = _usbh_epbuf.request.bmRequestType_bit.direction;
  uint8_t ep_addr = 0; // SETUP stage is OUT
  if (_usbh_data.ctrl_xfer_info.stage == CONTROL_STAGE_DATA) {
    ep_addr = tu_edpt_addr(0, dir);
  } else if (_usbh_data.ctrl_xfer_info.stage == CONTROL_STAGE_ACK) {
    ep_addr = tu_edpt_addr(0, 1 - dir);
  }
  TU_LOG_USBH("[%u:%u] Control %s\r\n", usbh_get_rhport(daddr), daddr, tu_str_xfer_result[result]);
  hcd_edpt_abort_xfer(usbh_get_rhport(daddr), daddr, ep_addr);
  control_xfer_complete(result);
}

// Usbh task only: abort daddr's request in the slot, which keeps it once the lock is released (only the usbh task
// changes the slot), else its oldest queued one, taken off with an abort recorded for daddr in the same lock so a new
// record cannot pick it again. Leaves ctrl_cancelling as it is: an abort is an ordinary completion.
static bool control_xfer_abort_device(uint8_t daddr) {
  usbh_pending_ctrl_t pending;
  (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
  if (_usbh_data.ctrl_abort_daddr == daddr) {
    _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8;
  }
  const bool in_slot = control_xfer_in_slot(daddr);
  const bool queued  = (!in_slot && control_xfer_take_queued(daddr, &pending));
  (void) osal_mutex_unlock(_usbh_mutex);

  if (in_slot) {
    control_xfer_abort(XFER_RESULT_ABORTED);
  } else if (queued) {
    control_xfer_cancel_pending(&pending, XFER_RESULT_ABORTED);
  }
  return in_slot || queued;
}

// Carry out another task's recorded EP0 abort. Unlocked read: once set, only the usbh task clears it.
static void control_xfer_process_abort(void) {
  const uint8_t daddr = _usbh_data.ctrl_abort_daddr;
  if (daddr != TUSB_INDEX_INVALID_8) {
    (void) control_xfer_abort_device(daddr);
  }
}

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+

bool tuh_edpt_xfer(tuh_xfer_t* xfer) {
  uint8_t const daddr = xfer->daddr;
  uint8_t const ep_addr = xfer->ep_addr;

  TU_VERIFY(daddr && ep_addr && xfer->buflen <= UINT16_MAX);
  TU_VERIFY(usbh_edpt_claim(daddr, ep_addr));

  if (!usbh_edpt_xfer_with_callback(daddr, ep_addr, xfer->buffer, (uint16_t) xfer->buflen,
                                    xfer->complete_cb, xfer->user_data)) {
    usbh_edpt_release(daddr, ep_addr);
    return false;
  }

  return true;
}

static void edpt_release_busy(usbh_device_t* dev, uint8_t epnum, uint8_t dir) {
  dev->ep_status[epnum][dir] &= (uint8_t) ~TU_EDPT_STATE_BUSY; // clear busy
  tu_edpt_release(&dev->ep_status[epnum][dir], _usbh_mutex);
}

bool tuh_edpt_abort_xfer(uint8_t daddr, uint8_t ep_addr) {
  TU_LOG_USBH("[%u] Abort requested on EP %02X\r\n", daddr, ep_addr);
  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir   = tu_edpt_dir(ep_addr);

  if (epnum == 0) {
    // Only the usbh task touches the HCD's EP0 and runs control callbacks: carried out here in its context, else
    // recorded for its next pass
    TU_VERIFY(tuh_inited() && !_usbh_data.deinit_teardown); // no request to abort, or tuh_deinit() fails them all
    if (usbh_in_task()) {
      TU_VERIFY(!_usbh_data.ctrl_cancelling); // a removing device's cancel callback: would nest in that removal
      _usbh_data.task_depth++;               // its callbacks run as the usbh task's: tuh_deinit() is refused from them
      const bool aborted = control_xfer_abort_device(daddr);
      _usbh_data.task_depth--;
      return aborted;
    }
    (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
    const uint8_t recorded_daddr = _usbh_data.ctrl_abort_daddr;
    const bool    recorded       = ((recorded_daddr == TUSB_INDEX_INVALID_8 || recorded_daddr == daddr) &&
                                    (control_xfer_in_slot(daddr) || control_xfer_is_queued(daddr)));
    if (recorded) {
      _usbh_data.ctrl_abort_daddr = daddr;
    }
    (void) osal_mutex_unlock(_usbh_mutex);
    TU_VERIFY(recorded);
    usbh_wake_task();
  } else {
    usbh_device_t* dev = get_device(daddr);
    TU_VERIFY(dev);

    TU_VERIFY(dev->ep_status[epnum][dir] & TU_EDPT_STATE_BUSY); // non-control skip if not busy
    if (dev->removing) {
      // hcd_device_close() ran or is about to and drops the transfer; nothing new is admitted before it
      edpt_release_busy(dev, epnum, dir);
      return true;
    }
    // Abort, then mark as ready and release the endpoint. A transfer the HCD no longer has (completed, its event still
    // queued) is not aborted: that event releases the endpoint. Released here, a new transfer could start into the
    // same buffer, and the stale event would complete it with whatever that buffer holds by then.
    TU_VERIFY(hcd_edpt_abort_xfer(dev->bus_info.rhport, daddr, ep_addr));
    edpt_release_busy(dev, epnum, dir);
  }

  return true;
}

//--------------------------------------------------------------------+
// USBH API For Class Driver
//--------------------------------------------------------------------+

uint8_t usbh_get_rhport(uint8_t daddr) {
  tuh_bus_info_t bus_info;
  tuh_bus_info_get(daddr, &bus_info);
  return bus_info.rhport;
}

uint8_t *usbh_get_enum_buf(void) {
  return _usbh_epbuf.ctrl;
}

void usbh_int_set(bool enabled) {
  // TODO all host controller if multiple are used since they shared the same event queue
  if (enabled) {
    hcd_int_enable(_usbh_controller_id);
  } else {
    hcd_int_disable(_usbh_controller_id);
  }
}

void usbh_spin_lock(bool in_isr) {
  osal_spin_lock(&_usbh_spin, in_isr);
}

void usbh_spin_unlock(bool in_isr) {
  osal_spin_unlock(&_usbh_spin, in_isr);
}

void usbh_defer_func(osal_task_func_t func, void *param, bool in_isr) {
  hcd_event_t event = { 0 };
  event.event_id = USBH_EVENT_FUNC_CALL;
  event.func_call.func = func;
  event.func_call.param = param;
  queue_event(&event, in_isr);
}

//--------------------------------------------------------------------+
// Endpoint API
//--------------------------------------------------------------------+

// Claim an endpoint for transfer
bool usbh_edpt_claim(uint8_t dev_addr, uint8_t ep_addr) {
  // Note: addr0 only use tuh_control_xfer
  usbh_device_t* dev = get_device(dev_addr);
  TU_ASSERT(dev && dev->connected);

  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);

  TU_VERIFY(tu_edpt_claim(&dev->ep_status[epnum][dir], _usbh_mutex));
  TU_LOG_USBH("[%u] Claimed EP 0x%02x\r\n", dev_addr, ep_addr);

  return true;
}

// Release an claimed endpoint due to failed transfer attempt
bool usbh_edpt_release(uint8_t dev_addr, uint8_t ep_addr) {
  // Note: addr0 only use tuh_control_xfer
  usbh_device_t* dev = get_device(dev_addr);
  TU_VERIFY(dev && dev->connected);

  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);

  TU_VERIFY(tu_edpt_release(&dev->ep_status[epnum][dir], _usbh_mutex));
  TU_LOG_USBH("[%u] Released EP 0x%02x\r\n", dev_addr, ep_addr);

  return true;
}

// Submit an transfer
bool usbh_edpt_xfer_with_callback(uint8_t dev_addr, uint8_t ep_addr, uint8_t* buffer, uint16_t total_bytes,
                                  tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  (void) complete_cb;
  (void) user_data;

  usbh_device_t* dev = get_device(dev_addr);
  TU_VERIFY(dev);

  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);
  volatile uint8_t* ep_state = &dev->ep_status[epnum][dir];

  TU_LOG_USBH("  Queue EP %02X with %u bytes ... \r\n", ep_addr, total_bytes);

  // Attempt to transfer on a busy endpoint, sound like an race condition !
  TU_ASSERT((*ep_state & TU_EDPT_STATE_BUSY) == 0);

  // removing: unplugged, closed in the HCD or about to be, e.g. a class advancing a transfer from tuh_umount_cb()
  if (dev->removing) {
    *ep_state &= (uint8_t) ~TU_EDPT_STATE_CLAIMED;
    return false;
  }

#if TUP_HCD_MEM_ALIGN > 1
  // The buffer must meet the host controller's alignment (TUP_HCD_MEM_ALIGN): declare it with CFG_TUH_MEM_ALIGN.
  // A zero-length packet moves no data, so its buffer is not checked. A refused buffer ends the caller's claim, as a
  // transfer the HCD refuses does.
  bool const aligned = (total_bytes == 0) || ((((uintptr_t) buffer) & (TUP_HCD_MEM_ALIGN - 1u)) == 0);
  if (!aligned) {
    *ep_state &= (uint8_t) ~TU_EDPT_STATE_CLAIMED;
  }
  TU_ASSERT(aligned);
#endif

  // Set busy first since the actual transfer can be complete before hcd_edpt_xfer()
  // could return and USBH task can preempt and clear the busy
  *ep_state |= TU_EDPT_STATE_BUSY;

#if CFG_TUH_API_EDPT_XFER
  dev->ep_callback[epnum][dir].complete_cb = complete_cb;
  dev->ep_callback[epnum][dir].user_data   = user_data;
#endif

  if (hcd_edpt_xfer_traced(dev->bus_info.rhport, dev_addr, ep_addr, buffer, total_bytes)) {
    TU_LOG_USBH("OK\r\n");
    return true;
  } else {
    // HCD error, clear busy and claimed to allow next transfer
    *ep_state &= (uint8_t) ~(TU_EDPT_STATE_BUSY | TU_EDPT_STATE_CLAIMED);
    TU_LOG1("Failed\r\n");
//    TU_BREAKPOINT();
    return false;
  }
}

static bool usbh_edpt_control_open(uint8_t dev_addr, uint8_t max_packet_size) {
  TU_LOG_USBH("[%u:%u] Open EP0 with Size = %u\r\n", usbh_get_rhport(dev_addr), dev_addr, max_packet_size);
  tusb_desc_endpoint_t ep0_desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0,
    .bmAttributes     = { .xfer = TUSB_XFER_CONTROL },
    .wMaxPacketSize   = max_packet_size,
    .bInterval        = 0
  };

  return hcd_edpt_open(usbh_get_rhport(dev_addr), dev_addr, &ep0_desc);
}

// HACK: some device incorrectly always reports 512 bulk regardless of link speed, overwrite descriptor to force 64
static void edpt_fix_fullspeed_bulk_size(tusb_desc_endpoint_t *desc_ep, tusb_speed_t speed) {
  if (speed == TUSB_SPEED_FULL && desc_ep->bmAttributes.xfer == TUSB_XFER_BULK && tu_edpt_packet_size(desc_ep) > 64) {
    TU_LOG1("  WARN: EP %02X max packet size %u in fullspeed, force to 64\r\n", desc_ep->bEndpointAddress,
            tu_edpt_packet_size(desc_ep));
    desc_ep->wMaxPacketSize = tu_htole16(64);
  }
}

bool tuh_edpt_open(uint8_t dev_addr, tusb_desc_endpoint_t const* desc_ep) {
  TU_VERIFY(tuh_inited());
  // removing: hcd_device_close() ran or is about to, nothing would free an endpoint opened now
  const usbh_device_t* dev = get_device(dev_addr);
  TU_VERIFY(dev == NULL || !dev->removing);
  // EP0 is usbh's, usbh keeps no state for an endpoint number from CFG_TUH_ENDPOINT_MAX up
  const uint8_t epnum = tu_edpt_number(desc_ep->bEndpointAddress);
  TU_VERIFY(epnum > 0 && epnum < CFG_TUH_ENDPOINT_MAX);
  // enumeration already fixed the configuration descriptor, this covers descriptors the application opens itself
  edpt_fix_fullspeed_bulk_size((tusb_desc_endpoint_t *)(uintptr_t)desc_ep, tuh_speed_get(dev_addr));
  TU_ASSERT(tu_edpt_validate(desc_ep, tuh_speed_get(dev_addr)));
  return hcd_edpt_open(usbh_get_rhport(dev_addr), dev_addr, desc_ep);
}

bool tuh_edpt_close(uint8_t daddr, uint8_t ep_addr) {
  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir   = tu_edpt_dir(ep_addr);
  TU_VERIFY(0 != epnum); // cannot close EP0
  TU_VERIFY(tuh_inited()); // tuh_deinit() closed every endpoint before hcd_deinit()
  usbh_device_t* dev = get_device(daddr);
  if (!tuh_edpt_abort_xfer(daddr, ep_addr)) { // abort any pending transfer
    // the HCD had none to abort, but the endpoint is closing: release it all the same
    if (dev != NULL && (dev->ep_status[epnum][dir] & TU_EDPT_STATE_BUSY)) {
      edpt_release_busy(dev, epnum, dir);
    }
  }
  if (dev != NULL && dev->removing) {
    return true; // hcd_device_close() ran or is about to and closes the endpoint
  }
  return hcd_edpt_close(usbh_get_rhport(daddr), daddr, ep_addr);
}

bool usbh_edpt_busy(uint8_t dev_addr, uint8_t ep_addr) {
  usbh_device_t* dev = get_device(dev_addr);
  TU_VERIFY(dev);

  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);

  return (dev->ep_status[epnum][dir] & TU_EDPT_STATE_BUSY) != 0;
}

bool usbh_edpt_clear_stall(uint8_t dev_addr, uint8_t ep_addr) {
  const usbh_device_t* dev = get_device(dev_addr);
  TU_VERIFY(dev && dev->connected);

  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir   = tu_edpt_dir(ep_addr);
  TU_VERIFY(epnum > 0 && epnum < CFG_TUH_ENDPOINT_MAX);
  TU_VERIFY((dev->ep_status[epnum][dir] & TU_EDPT_STATE_BUSY) == 0);

  return hcd_edpt_clear_stall(dev->bus_info.rhport, dev_addr, ep_addr);
}

//--------------------------------------------------------------------+
// HCD Event Handler
//--------------------------------------------------------------------+

bool tuh_bus_info_get(uint8_t daddr, tuh_bus_info_t* bus_info) {
  usbh_device_t const* dev = get_device(daddr);
  if (dev != NULL) {
    *bus_info = dev->bus_info;
  } else {
    *bus_info = _usbh_data.dev0_bus;
  }
  return true;
}

TU_ATTR_FAST_FUNC void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  switch (event->event_id) {
    case HCD_EVENT_DEVICE_ATTACH:
    case HCD_EVENT_DEVICE_REMOVE:
      // Attach debouncing on roothub: skip attach/remove while debouncing delay
      if (event->connection.hub_addr == 0) {
        if (tu_bit_test(_usbh_data.attach_debouncing_bm, event->rhport)) {
          return;
        }

        if (event->event_id == HCD_EVENT_DEVICE_ATTACH) {
          // No debouncing, set flag if attach event
          _usbh_data.attach_debouncing_bm |= TU_BIT(event->rhport);
        }
      }
      break;

    default:
      // nothing to do
      break;
  }

  queue_event(event, in_isr);
}

//--------------------------------------------------------------------+
// Descriptors Async
//--------------------------------------------------------------------+

// generic helper to get a descriptor
// if blocking, user_data is pointed to xfer_result
TU_ATTR_ALWAYS_INLINE static inline
bool _get_descriptor(uint8_t daddr, uint8_t type, uint8_t index, uint16_t language_id, void* buffer, uint16_t len,
                    tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  tusb_control_request_t const request = {
    .bmRequestType_bit = {
      .recipient = TUSB_REQ_RCPT_DEVICE,
      .type      = TUSB_REQ_TYPE_STANDARD,
      .direction = TUSB_DIR_IN
    },
    .bRequest = TUSB_REQ_GET_DESCRIPTOR,
    .wValue   = tu_htole16( TU_U16(type, index) ),
    .wIndex   = tu_htole16(language_id),
    .wLength  = tu_htole16(len)
  };
  tuh_xfer_t xfer = {
    .daddr       = daddr,
    .ep_addr     = 0,
    .setup       = &request,
    .buffer      = buffer,
    .complete_cb = complete_cb,
    .user_data   = user_data
  };

  return tuh_control_xfer(&xfer);
}

bool tuh_descriptor_get(uint8_t daddr, uint8_t type, uint8_t index, void* buffer, uint16_t len,
                        tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  return _get_descriptor(daddr, type, index, 0x0000, buffer, len, complete_cb, user_data);
}

bool tuh_descriptor_get_device(uint8_t daddr, void* buffer, uint16_t len,
                               tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  len = tu_min16(len, sizeof(tusb_desc_device_t));
  return tuh_descriptor_get(daddr, TUSB_DESC_DEVICE, 0, buffer, len, complete_cb, user_data);
}

bool tuh_descriptor_get_configuration(uint8_t daddr, uint8_t index, void* buffer, uint16_t len,
                                      tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  return tuh_descriptor_get(daddr, TUSB_DESC_CONFIGURATION, index, buffer, len, complete_cb, user_data);
}

//------------- String Descriptor -------------//
bool tuh_descriptor_get_string(uint8_t daddr, uint8_t index, uint16_t language_id, void* buffer, uint16_t len,
                               tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  return _get_descriptor(daddr, TUSB_DESC_STRING, index, language_id, buffer, len, complete_cb, user_data);
}

// Get manufacturer string descriptor
bool tuh_descriptor_get_manufacturer_string(uint8_t daddr, uint16_t language_id, void* buffer, uint16_t len,
                                            tuh_xfer_cb_t complete_cb, uintptr_t user_data)
{
  usbh_device_t const* dev = get_device(daddr);
  TU_VERIFY(dev && dev->desc_device.iManufacturer);
  return tuh_descriptor_get_string(daddr, dev->desc_device.iManufacturer, language_id, buffer, len, complete_cb, user_data);
}

// Get product string descriptor
bool tuh_descriptor_get_product_string(uint8_t daddr, uint16_t language_id, void* buffer, uint16_t len,
                                       tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  usbh_device_t const* dev = get_device(daddr);
  TU_VERIFY(dev && dev->desc_device.iProduct);
  return tuh_descriptor_get_string(daddr, dev->desc_device.iProduct, language_id, buffer, len, complete_cb, user_data);
}

// Get serial string descriptor
bool tuh_descriptor_get_serial_string(uint8_t daddr, uint16_t language_id, void* buffer, uint16_t len,
                                      tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  usbh_device_t const* dev = get_device(daddr);
  TU_VERIFY(dev && dev->desc_device.iSerialNumber);
  return tuh_descriptor_get_string(daddr, dev->desc_device.iSerialNumber, language_id, buffer, len, complete_cb, user_data);
}

// Get HID report descriptor
// if blocking, user_data is pointed to xfer_result
bool tuh_descriptor_get_hid_report(uint8_t daddr, uint8_t itf_num, uint8_t desc_type, uint8_t index, void* buffer, uint16_t len,
                                   tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  TU_LOG_USBH("HID Get Report Descriptor\r\n");
  tusb_control_request_t const request = {
      .bmRequestType_bit = {
          .recipient = TUSB_REQ_RCPT_INTERFACE,
          .type      = TUSB_REQ_TYPE_STANDARD,
          .direction = TUSB_DIR_IN
      },
      .bRequest = TUSB_REQ_GET_DESCRIPTOR,
      .wValue   = tu_htole16(TU_U16(desc_type, index)),
      .wIndex   = tu_htole16((uint16_t) itf_num),
      .wLength  = len
  };
  tuh_xfer_t xfer = {
      .daddr       = daddr,
      .ep_addr     = 0,
      .setup       = &request,
      .buffer      = buffer,
      .complete_cb = complete_cb,
      .user_data   = user_data
  };

  return tuh_control_xfer(&xfer);
}

bool tuh_address_set(uint8_t daddr, uint8_t new_addr,
                     tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  TU_LOG_USBH("Set Address = %d\r\n", new_addr);
  const tusb_control_request_t request = {
    .bmRequestType_bit = {
      .recipient = TUSB_REQ_RCPT_DEVICE,
      .type      = TUSB_REQ_TYPE_STANDARD,
      .direction = TUSB_DIR_OUT
    },
    .bRequest = TUSB_REQ_SET_ADDRESS,
    .wValue   = tu_htole16(new_addr),
    .wIndex   = 0,
    .wLength  = 0
  };
  tuh_xfer_t xfer = {
    .daddr       = daddr,
    .ep_addr     = 0,
    .setup       = &request,
    .buffer      = NULL,
    .complete_cb = complete_cb,
    .user_data   = user_data
  };

  TU_ASSERT(tuh_control_xfer(&xfer));
  return true;
}

bool tuh_configuration_set(uint8_t daddr, uint8_t config_num,
                           tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  TU_LOG_USBH("Set Configuration = %d\r\n", config_num);
  tusb_control_request_t const request = {
      .bmRequestType_bit = {
          .recipient = TUSB_REQ_RCPT_DEVICE,
          .type      = TUSB_REQ_TYPE_STANDARD,
          .direction = TUSB_DIR_OUT
      },
      .bRequest = TUSB_REQ_SET_CONFIGURATION,
      .wValue   = tu_htole16(config_num),
      .wIndex   = 0,
      .wLength  = 0
  };
  tuh_xfer_t xfer = {
      .daddr       = daddr,
      .ep_addr     = 0,
      .setup       = &request,
      .buffer      = NULL,
      .complete_cb = complete_cb,
      .user_data   = user_data
  };

  return tuh_control_xfer(&xfer);
}

bool tuh_interface_set(uint8_t daddr, uint8_t itf_num, uint8_t itf_alt,
                       tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  TU_LOG_USBH("Set Interface %u Alternate %u\r\n", itf_num, itf_alt);
  tusb_control_request_t const request = {
      .bmRequestType_bit = {
          .recipient = TUSB_REQ_RCPT_INTERFACE,
          .type      = TUSB_REQ_TYPE_STANDARD,
          .direction = TUSB_DIR_OUT
      },
      .bRequest = TUSB_REQ_SET_INTERFACE,
      .wValue   = tu_htole16(itf_alt),
      .wIndex   = tu_htole16(itf_num),
      .wLength  = 0
  };
  tuh_xfer_t xfer = {
      .daddr       = daddr,
      .ep_addr     = 0,
      .setup       = &request,
      .buffer      = NULL,
      .complete_cb = complete_cb,
      .user_data   = user_data
  };

  return tuh_control_xfer(&xfer);
}

//--------------------------------------------------------------------+
// Detaching
//--------------------------------------------------------------------+

// process detach event from rhport:hub_addr:hub_port
static void process_remove_event(hcd_event_t *event) {
  const tuh_bus_info_t *dev0_bus = &_usbh_data.dev0_bus;
  // a failed hub child held at its address is not dev0: remove_device_tree() closes it, which ends its enumeration
  const bool dev0_enumerating = (_usbh_data.enumerating_daddr == 0) && (_usbh_data.enum_failed_child_daddr == 0) &&
                                (event->rhport == dev0_bus->rhport);

  if (dev0_enumerating &&
      event->connection.hub_addr == dev0_bus->hub_addr &&
      event->connection.hub_port == dev0_bus->hub_port) {
    // dev0 is unplugged while enumerating (not yet assigned an address)
    usbh_device_close(dev0_bus->rhport, 0);
    return;
  }

  // hub_addr = 0 is the whole roothub port: dev0 goes with it even if it sits behind a downstream
  // hub. Without this, enumerating_daddr stays 0 forever and every later attach is deferred.
  if (dev0_enumerating && event->connection.hub_addr == 0 && event->connection.hub_port == 0) {
    // dev0's failed transfer callback must already see the port's devices as unplugged
    mark_device_tree_removing(event->rhport, 0, 0);
    usbh_device_close(dev0_bus->rhport, 0);
  }

  remove_device_tree(event->rhport, event->connection.hub_addr, event->connection.hub_port);
}

// mark every device remove_device_tree() will visit, nested downstream hubs included: a callback that drives
// tuh_task() may deliver a completion for any of them, which its driver must see as unplugged
static void mark_device_tree_removing(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port) {
  bool marked;
  (void) osal_mutex_lock(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER); // tuh_control_xfer() admits under it
  do {
    marked = false;
    for (uint8_t dev_id = 0; dev_id < TOTAL_DEVICES; dev_id++) {
      usbh_device_t* dev = &_usbh_devices[dev_id];
      if (dev->bus_info.rhport != rhport || !dev->connected || dev->removing) {
        continue;
      }
      const usbh_device_t* parent = get_device(dev->bus_info.hub_addr);
      if (((hub_addr == 0 || dev->bus_info.hub_addr == hub_addr) &&
           (hub_port == 0 || dev->bus_info.hub_port == hub_port)) ||
          (parent != NULL && parent->removing)) {
        dev->removing = 1;
        marked = true;
      }
    }
  } while (marked);
  (void) osal_mutex_unlock(_usbh_mutex);
}

static void close_class_drivers(uint8_t daddr) {
  for (uint8_t drv_id = 0; drv_id < TOTAL_DRIVER_COUNT; drv_id++) {
    usbh_class_driver_t const* driver = get_driver(drv_id);
    if (driver != NULL) {
      driver->close(daddr);
    }
  }
}

// remove a device at rhport:hub_addr:hub_port and all of its downstream
static void remove_device_tree(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port) {
  // Find the all devices (star-network) under port that is unplugged
  #if CFG_TUH_HUB
  uint8_t removing_hubs[CFG_TUH_HUB] = { 0 };
  #endif

  mark_device_tree_removing(rhport, hub_addr, hub_port);

  do {
    for (uint8_t dev_id = 0; dev_id < TOTAL_DEVICES; dev_id++) {
      usbh_device_t* dev = &_usbh_devices[dev_id];
      uint8_t const daddr = dev_id + 1u;

      // hub_addr = 0 means roothub, hub_port = 0 means all devices of downstream hub
      if (dev->bus_info.rhport == rhport && dev->connected &&
          (hub_addr == 0 || dev->bus_info.hub_addr == hub_addr) &&
          (hub_port == 0 || dev->bus_info.hub_port == hub_port)) {
        TU_LOG_USBH("[%u:%u:%u] unplugged address = %u\r\n", rhport, hub_addr, hub_port, daddr);

        // first, so its control callbacks run before tuh_umount_cb() with class state intact
        usbh_device_close(rhport, daddr);

        #if CFG_TUH_HUB
        if (is_hub_addr(daddr)) {
          TU_LOG_USBH("  is a HUB device %u\r\n", daddr);
          removing_hubs[dev_id - CFG_TUH_DEVICE_MAX] = 1;
        } else
        #endif
        {
          // Invoke callback before closing driver (maybe call it later ?). Only for a device the application got
          // tuh_mount_cb() for: enumeration marks a device connected once it has an address and configured at
          // SET_CONFIG, ahead of its class drivers, so it can still fail after either.
          if (dev->mounted) {
            tuh_umount_cb(daddr);
          }
        }

        close_class_drivers(daddr);
        clear_device(dev);
      }
    }

#if CFG_TUH_HUB
    // if a hub is removed, we need to remove all of its downstream devices
    if (tu_mem_is_zero(removing_hubs, CFG_TUH_HUB)) {
      break;
    }

    // find a marked hub to process
    for (uint8_t h_id = 0; h_id < CFG_TUH_HUB; h_id++) {
      if (0 != removing_hubs[h_id]) {
        removing_hubs[h_id] = 0;

        // update hub_addr and hub_port for next loop
        hub_addr = h_id + 1 + CFG_TUH_DEVICE_MAX;
        hub_port = 0;
        break;
      }
    }
#else
    break;
#endif

  } while(1);
}

//--------------------------------------------------------------------+
// Enumeration Process
// is a lengthy process with a series of control transfer to configure newly attached device.
// NOTE: due to the shared control buffer, we must complete enumerating
// one device before enumerating another one.
//--------------------------------------------------------------------+
enum {                                      // USB 2.0 specs 7.1.7 for timing
  ENUM_DEBOUNCING_DELAY_MS           = 150, // T(ATTDB)  minimum 100 ms for stable connection
  ENUM_RESET_ROOT_DELAY_MS           = 60,  // T(DRSTr)  minimum 50 ms; i.MX RT needs 60 to let its 55 ms reset finish
  ENUM_RESET_ROOT_POST_DELAY_MS      = CFG_TUH_ENUM_RESET_ROOT_POST_DELAY_MS, // delay after root port reset before getting speed/status
  ENUM_RESET_HUB_DELAY_MS            = 20,  // T(DRST)   10-20 ms for hub reset
  ENUM_RESET_RECOVERY_DELAY_MS       = 50,  // T(RSTRCY) minimum 10 ms; 50 as Linux (hub_port_reset), many devices need more
  ENUM_SET_ADDRESS_RECOVERY_DELAY_MS = 10,  // USB 2.0 Spec 9.2.6.3 min is 2 ms; 10 as Linux (hub_port_init)
  ENUM_XFER_RETRY_DELAY_MS           = 100, // gap before a failed enumeration request is sent again, as Linux
};

enum {
  ENUM_XFER_ATTEMPT_MAX = 3, // tries of one enumeration request before a port reset, as Linux usb_get_descriptor()
};

enum {
  ENUM_IDLE,
  ENUM_HUB_RERSET,
  ENUM_HUB_RESET_COMPLETE,
  ENUM_HUB_CLEAR_RESET,
  ENUM_HUB_CLEAR_RESET_RETRY, // 2nd attempt waiting for hub reset
  ENUM_HUB_CLEAR_RESET_COMPLETE,
  ENUM_ADDR0_DEVICE_DESC,
  ENUM_SET_ADDR,
  ENUM_GET_DEVICE_DESC,
  ENUM_GET_STRING_LANGUAGE_ID_LEN,
  ENUM_GET_STRING_LANGUAGE_ID,
  ENUM_GET_STRING_MANUFACTURER_LEN,
  ENUM_GET_STRING_MANUFACTURER,
  ENUM_GET_STRING_PRODUCT_LEN,
  ENUM_GET_STRING_PRODUCT,
  ENUM_GET_STRING_SERIAL_LEN,
  ENUM_GET_STRING_SERIAL,
  ENUM_GET_9BYTE_CONFIG_DESC,
  ENUM_GET_FULL_CONFIG_DESC,
  ENUM_SET_CONFIG,
  ENUM_CONFIG_DRIVER
};

static uint8_t enum_get_new_address(bool is_hub);
static bool    enum_parse_configuration_desc(uint8_t dev_addr, const tusb_desc_configuration_t *desc_cfg);
static void    enum_failed(void);
static void    enum_full_complete(bool success);
#if CFG_TUH_HUB
static void    enum_hub_port_disable_send(void);
static void    enum_hub_port_disabled(tuh_xfer_t *xfer);
#endif
static bool    enum_retry(void);
static bool    enum_xfer_retry(const tuh_xfer_t *xfer);
static void    process_enumeration(tuh_xfer_t *xfer);

// user_data of an enumeration request: the state that handles its completion, tagged with the attempt that sent it.
// A request queued behind another device's control transfer outlives an unplug; the pending queue then completes it
// as FAILED, and that must not count against the attempt enumerating the next device.
TU_ATTR_ALWAYS_INLINE static inline uintptr_t enum_user_data(uintptr_t state) {
  return state | ((uintptr_t) _usbh_data.enum_gen << 8);
}

// true if the request was sent by an earlier attempt, see enum_user_data()
TU_ATTR_ALWAYS_INLINE static inline bool enum_gen_is_stale(const tuh_xfer_t *xfer) {
  return (uint8_t) (xfer->user_data >> 8) != _usbh_data.enum_gen;
}

enum {
  ENUM_AFTER_DEBOUNCING_DELAY,
  ENUM_AFTER_RESET_ROOT_DELAY,
  ENUM_AFTER_RESET_ROOT_POST_DELAY,
  ENUM_AFTER_RESET_HUB_DELAY,
  ENUM_AFTER_RESET_HUB_DELAY_RETRY,
  ENUM_AFTER_RESET_RECOVERY_DELAY,
  ENUM_AFTER_SET_ADDRESS_RECOVERY_DELAY,
  ENUM_AFTER_XFER_RETRY_DELAY,
  ENUM_AFTER_PORT_DISABLE_RETRY_DELAY,
};

// process async delay in enumeration
static void enum_delay_async(uintptr_t state) {
  tuh_bus_info_t *dev0_bus = &_usbh_data.dev0_bus;
  switch (state) {
    case ENUM_AFTER_DEBOUNCING_DELAY:
  #if CFG_TUH_HUB
      if (dev0_bus->hub_addr != 0) {
        // connected via hub
        TU_VERIFY(dev0_bus->hub_port != 0, );
        if (!hub_port_get_status(dev0_bus->hub_addr, dev0_bus->hub_port, NULL, process_enumeration,
                                 enum_user_data(ENUM_HUB_RERSET))) {
          enum_failed();
        }
      } else
  #endif
      {
        // connected directly to roothub
        _usbh_data.attach_debouncing_bm &= (uint8_t)~TU_BIT(dev0_bus->rhport); // clear roothub debouncing delay
        if (!hcd_port_connect_status(dev0_bus->rhport)) {
          TU_LOG_USBH("Device unplugged while debouncing\r\n");
          enum_failed();
          return;
        }
        hcd_port_reset(dev0_bus->rhport); // reset port
        usbh_defer_func_ms_async(ENUM_RESET_ROOT_DELAY_MS, enum_delay_async, ENUM_AFTER_RESET_ROOT_DELAY);
      }
      break;

    case ENUM_AFTER_RESET_ROOT_DELAY:
      hcd_port_reset_end(dev0_bus->rhport);
      usbh_defer_func_ms_async(ENUM_RESET_ROOT_POST_DELAY_MS, enum_delay_async, ENUM_AFTER_RESET_ROOT_POST_DELAY);
      break;

    case ENUM_AFTER_RESET_ROOT_POST_DELAY:
      if (!hcd_port_connect_status(dev0_bus->rhport)) {
        // device unplugged while delaying
        enum_failed();
        return;
      }

      dev0_bus->speed = hcd_port_speed_get(dev0_bus->rhport);
      TU_LOG_USBH("%s Speed\r\n", tu_str_speed[dev0_bus->speed]);

      // fake transfer to kick-off the enumeration process
      tuh_xfer_t xfer;
      xfer.daddr     = 0;
      xfer.result    = XFER_RESULT_SUCCESS;
      xfer.user_data = enum_user_data(ENUM_ADDR0_DEVICE_DESC);
      process_enumeration(&xfer);
      break;

  #if CFG_TUH_HUB
    case ENUM_AFTER_RESET_HUB_DELAY:
    case ENUM_AFTER_RESET_HUB_DELAY_RETRY:
      // get status after reset complete to check for reset change
      if (!hub_port_get_status(dev0_bus->hub_addr, dev0_bus->hub_port, NULL, process_enumeration,
                               enum_user_data(state == ENUM_AFTER_RESET_HUB_DELAY ? ENUM_HUB_CLEAR_RESET
                                                                                  : ENUM_HUB_CLEAR_RESET_RETRY))) {
        enum_failed();
      }
      break;
  #endif

    case ENUM_AFTER_RESET_RECOVERY_DELAY:
      // TODO probably doesn't need to open/close each enumeration
      if (!usbh_edpt_control_open(0, 8)) {
        TU_LOG_USBH("Failed to open dev0's control endpoint\r\n");
        enum_failed(); // Stop enumeration gracefully
        return;
      }
      // Get first 8 bytes of device descriptor for control endpoint size
      TU_LOG_USBH("Get 8 byte of Device Descriptor\r\n");
      if (!tuh_descriptor_get_device(0, _usbh_epbuf.ctrl, 8, process_enumeration, enum_user_data(ENUM_SET_ADDR))) {
        enum_failed();
      }
      break;

    case ENUM_AFTER_SET_ADDRESS_RECOVERY_DELAY: {
      const uint8_t  new_addr = _usbh_data.enumerating_daddr;
      usbh_device_t *new_dev  = get_device(new_addr);
      TU_ASSERT(new_dev, );
      if (!usbh_edpt_control_open(new_addr, new_dev->desc_device.bMaxPacketSize0)) {
        TU_LOG_USBH("Failed to open new device's control endpoint\r\n");
        enum_failed();
        return;
      }
      TU_LOG_USBH("Get Device Descriptor\r\n");
      if (!tuh_descriptor_get_device(new_addr, _usbh_epbuf.ctrl, sizeof(tusb_desc_device_t), process_enumeration,
                                     enum_user_data(ENUM_GET_STRING_LANGUAGE_ID_LEN))) {
        enum_failed();
      }
      break;
    }

    case ENUM_AFTER_XFER_RETRY_DELAY: {
      const usbh_pending_ctrl_t *saved = &_usbh_data.enum_xfer;
      tuh_xfer_t retry_xfer = {
        .daddr       = saved->daddr,
        .ep_addr     = 0,
        .setup       = &saved->setup,
        .buffer      = saved->data.buffer,
        .complete_cb = process_enumeration,
        .user_data   = saved->data.user_data,
      };
      if (!tuh_control_xfer(&retry_xfer) && !enum_retry()) {
        enum_failed();
      }
      break;
    }

  #if CFG_TUH_HUB
    case ENUM_AFTER_PORT_DISABLE_RETRY_DELAY:
      enum_hub_port_disable_send();
      break;
  #endif

    default:
      break;
  }
}

// start a new enumeration process
static void enum_new_device(hcd_event_t *event) {
  tuh_bus_info_t *dev0_bus = &_usbh_data.dev0_bus;
  dev0_bus->rhport         = event->rhport;
  dev0_bus->hub_addr       = event->connection.hub_addr;
  dev0_bus->hub_port       = event->connection.hub_port;
  _usbh_data.enum_attempt  = 0;
  _usbh_data.enum_xfer_retry = 0;
  _usbh_data.enum_gen++;
  usbh_defer_func_ms_async(ENUM_DEBOUNCING_DELAY_MS, enum_delay_async, ENUM_AFTER_DEBOUNCING_DELAY);
}

// process device enumeration
static void process_enumeration(tuh_xfer_t *xfer) {
  // usbh_device_close() ends an attempt without bumping enum_gen. A request still in flight then, e.g. the parent hub's
  // PORT_RESET (sent to the hub, so xfer->daddr can't tell), must not run the next stage or complete the attempt again.
  // Nor one completing while the device is marked for removal, e.g. from a sibling's tuh_umount_cb() driving tuh_task():
  // its usbh_device_close() follows in the same removal.
  if (_usbh_data.enumerating_daddr == TUSB_INDEX_INVALID_8 || !tuh_connected(_usbh_data.enumerating_daddr) ||
      enum_gen_is_stale(xfer)) {
    TU_LOG_USBH("Drop a request of an ended enumeration attempt\r\n");
    return;
  }

  // tuh_edpt_abort_xfer() ended the request: no stage goes on from it and it is not resent;
  // a root port still re-enumerates from enum_full_complete() like any failed attach
  if (XFER_RESULT_ABORTED == xfer->result) {
    enum_failed();
    return;
  }

  if (XFER_RESULT_FAILED == xfer->result || XFER_RESULT_TIMEOUT == xfer->result) {
    if (!enum_xfer_retry(xfer) && !enum_retry()) {
      enum_failed();
    }
    return;
  }
  _usbh_data.enum_xfer_retry = 0; // the device answered: the next request gets its own tries

  const uint8_t   daddr    = xfer->daddr;
  const uintptr_t state    = xfer->user_data & 0xFFu;
  usbh_device_t  *dev      = get_device(daddr);
  tuh_bus_info_t *dev0_bus = &_usbh_data.dev0_bus;
  if (daddr > 0) {
    TU_ASSERT(dev != NULL,);
  }

  // A device that STALLs SET_CONFIGURATION is not configured: its endpoints do not exist and every class driver would
  // fail against it, leaving it half-mounted for good. Re-enumerate it (fresh port reset) instead of going on.
  if (XFER_RESULT_STALLED == xfer->result && ENUM_CONFIG_DRIVER == state) {
    TU_LOG_USBH("[%u] SET_CONFIGURATION STALLed\r\n", daddr);
    if (!enum_retry()) {
      enum_failed();
    }
    return;
  }

  uint16_t langid = 0x0409; // default is English
  bool is_enum_failed = false;

  switch (state) {
  #if CFG_TUH_HUB
    case ENUM_HUB_RERSET: {
      if (xfer->result != XFER_RESULT_SUCCESS || xfer->actual_len < sizeof(hub_port_status_response_t)) {
        is_enum_failed = true; // ctrl_buf does not hold this port's status
        break;
      }
      hub_port_status_response_t port_status;
      hub_port_get_status_local(dev0_bus->hub_addr, dev0_bus->hub_port, &port_status);

      if (0 == port_status.status.connection) {
        TU_LOG_USBH("Device unplugged from hub while debouncing\r\n");
        is_enum_failed = true;
      } else {
        is_enum_failed = !hub_port_reset(dev0_bus->hub_addr, dev0_bus->hub_port, process_enumeration,
                                         enum_user_data(ENUM_HUB_RESET_COMPLETE));
      }
      break;
    }

    case ENUM_HUB_RESET_COMPLETE:
      // wait for reset to take effect
      usbh_defer_func_ms_async(ENUM_RESET_HUB_DELAY_MS, enum_delay_async, ENUM_AFTER_RESET_HUB_DELAY);
      break;

    case ENUM_HUB_CLEAR_RESET:
    case ENUM_HUB_CLEAR_RESET_RETRY: {
      if (xfer->result != XFER_RESULT_SUCCESS || xfer->actual_len < sizeof(hub_port_status_response_t)) {
        is_enum_failed = true; // ctrl_buf does not hold this port's status
        break;
      }
      hub_port_status_response_t port_status;
      hub_port_get_status_local(dev0_bus->hub_addr, dev0_bus->hub_port, &port_status);

      if (1 == port_status.change.reset) {
        // Acknowledge Port Reset Change
        is_enum_failed = !hub_port_clear_reset_change(dev0_bus->hub_addr, dev0_bus->hub_port, process_enumeration,
                                                       enum_user_data(ENUM_HUB_CLEAR_RESET_COMPLETE));
      } else if (state == ENUM_HUB_CLEAR_RESET) {
        // retry one more time if reset change not set yet
        usbh_defer_func_ms_async(ENUM_RESET_HUB_DELAY_MS, enum_delay_async, ENUM_AFTER_RESET_HUB_DELAY_RETRY);
      } else {
        // retry but still not set --> failed
        is_enum_failed = true;
      }
      break;
    }

    case ENUM_HUB_CLEAR_RESET_COMPLETE: {
      hub_port_status_response_t port_status;
      hub_port_get_status_local(dev0_bus->hub_addr, dev0_bus->hub_port, &port_status);

      if (0 == port_status.status.connection) {
        TU_LOG_USBH("Device unplugged from hub (not addressed yet)\r\n");
        is_enum_failed = true;
        break;
      }

      dev0_bus->speed = (port_status.status.high_speed)  ? TUSB_SPEED_HIGH
                        : (port_status.status.low_speed) ? TUSB_SPEED_LOW
                                                         : TUSB_SPEED_FULL;

      // a hub cannot run a device faster than its own link: endpoint buffers are sized to the host speed, so a
      // highspeed child behind a fullspeed hub (e.g. on a fullspeed host) would pass highspeed packet sizes
      if (dev0_bus->speed == TUSB_SPEED_HIGH && tuh_speed_get(dev0_bus->hub_addr) != TUSB_SPEED_HIGH) {
        TU_LOG_USBH("Hub %u reports a highspeed device on a non-highspeed link\r\n", dev0_bus->hub_addr);
        is_enum_failed = true;
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }
  #endif

    case ENUM_ADDR0_DEVICE_DESC:
      usbh_defer_func_ms_async(ENUM_RESET_RECOVERY_DELAY_MS, enum_delay_async, ENUM_AFTER_RESET_RECOVERY_DELAY);
      break;

    case ENUM_SET_ADDR: {
      const tusb_desc_device_t *desc_device = (const tusb_desc_device_t *) _usbh_epbuf.ctrl;
      if (!(desc_device->bDescriptorType == TUSB_DESC_DEVICE && desc_device->bMaxPacketSize0 >= 8)) {
        TU_LOG_USBH("Invalid Device descriptor\r\n");
        is_enum_failed = true;
        break;
      }

      const uint8_t new_addr = enum_get_new_address(desc_device->bDeviceClass == TUSB_CLASS_HUB);
      if (new_addr == 0) {
        TU_LOG1("No free device address\r\n");
        is_enum_failed = true;
        break;
      }

      usbh_device_t* new_dev = get_device(new_addr);
      new_dev->bus_info = *dev0_bus;
      new_dev->desc_device.bMaxPacketSize0 = desc_device->bMaxPacketSize0;

      is_enum_failed = !tuh_address_set(0, new_addr, process_enumeration, enum_user_data(ENUM_GET_DEVICE_DESC));
      break;
    }

    case ENUM_GET_DEVICE_DESC: {
      const uint8_t  new_addr = (uint8_t)tu_le16toh(xfer->setup->wValue);
      usbh_device_t *new_dev  = get_device(new_addr);
      TU_ASSERT(new_dev, );
      new_dev->connected           = 1;
      new_dev->addressed           = 1;
      _usbh_data.enumerating_daddr = new_addr;

      usbh_device_close(dev0_bus->rhport, 0); // close dev0
      usbh_defer_func_ms_async(ENUM_SET_ADDRESS_RECOVERY_DELAY_MS, enum_delay_async, ENUM_AFTER_SET_ADDRESS_RECOVERY_DELAY);
      break;
    }

    // For string descriptor (langid, manufacturer, product, serila): always get the first 2 bytes
    // to determine the length first. otherwise, some device may have buffer overflow.
    case ENUM_GET_STRING_LANGUAGE_ID_LEN: {
      // save the received device descriptor
      tusb_desc_device_t const *desc_device = (tusb_desc_device_t const *) _usbh_epbuf.ctrl;

      memcpy(&dev->desc_device, (const uint8_t*) desc_device + offsetof(tusb_desc_device_t, bcdUSB), sizeof(desc_device_noheader_t));

      tuh_enum_descriptor_device_cb(daddr, desc_device); // callback
      is_enum_failed = !tuh_descriptor_get_string_langid(daddr, _usbh_epbuf.ctrl, 2, process_enumeration,
                                                         enum_user_data(ENUM_GET_STRING_LANGUAGE_ID));
      break;
    }

    case ENUM_GET_STRING_LANGUAGE_ID: {
      const uint8_t str_len = xfer->buffer[0];
      is_enum_failed = !tuh_descriptor_get_string_langid(daddr, _usbh_epbuf.ctrl, str_len, process_enumeration,
                                                         enum_user_data(ENUM_GET_STRING_MANUFACTURER_LEN));
      break;
    }

    case ENUM_GET_STRING_MANUFACTURER_LEN: {
      const tusb_desc_string_t* desc_langid = (const tusb_desc_string_t *) _usbh_epbuf.ctrl;
      if (desc_langid->bLength >= 4) {
        langid = tu_le16toh(desc_langid->utf16le[0]); // previous request is langid
      }
      if (dev->desc_device.iManufacturer != 0) {
        is_enum_failed = !tuh_descriptor_get_string(daddr, dev->desc_device.iManufacturer, langid, _usbh_epbuf.ctrl, 2,
                                                    process_enumeration, enum_user_data(ENUM_GET_STRING_MANUFACTURER));
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }

    case ENUM_GET_STRING_MANUFACTURER: {
      if (dev->desc_device.iManufacturer != 0)  {
        langid = tu_le16toh(xfer->setup->wIndex); // langid from length's request
        const uint8_t str_len = xfer->buffer[0];
        is_enum_failed = !tuh_descriptor_get_string(daddr, dev->desc_device.iManufacturer, langid, _usbh_epbuf.ctrl,
                                                    str_len, process_enumeration,
                                                    enum_user_data(ENUM_GET_STRING_PRODUCT_LEN));
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }

    case ENUM_GET_STRING_PRODUCT_LEN: {
      if (dev->desc_device.iProduct != 0) {
        if (state == ENUM_GET_STRING_PRODUCT_LEN) {
          langid = tu_le16toh(xfer->setup->wIndex); // get langid from previous setup packet if not fall through
        }
        is_enum_failed = !tuh_descriptor_get_string(daddr, dev->desc_device.iProduct, langid, _usbh_epbuf.ctrl, 2,
                                                    process_enumeration, enum_user_data(ENUM_GET_STRING_PRODUCT));
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }

    case ENUM_GET_STRING_PRODUCT: {
      if (dev->desc_device.iProduct != 0) {
        langid = tu_le16toh(xfer->setup->wIndex); // langid from length's request
        const uint8_t str_len = xfer->buffer[0];
        is_enum_failed = !tuh_descriptor_get_string(daddr, dev->desc_device.iProduct, langid, _usbh_epbuf.ctrl, str_len,
                                                    process_enumeration, enum_user_data(ENUM_GET_STRING_SERIAL_LEN));
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }

    case ENUM_GET_STRING_SERIAL_LEN: {
      if (dev->desc_device.iSerialNumber != 0) {
        if (state == ENUM_GET_STRING_SERIAL_LEN) {
          langid = tu_le16toh(xfer->setup->wIndex); // get langid from previous setup packet if not fall through
        }
        is_enum_failed = !tuh_descriptor_get_string(daddr, dev->desc_device.iSerialNumber, langid, _usbh_epbuf.ctrl, 2,
                                                    process_enumeration, enum_user_data(ENUM_GET_STRING_SERIAL));
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }

    case ENUM_GET_STRING_SERIAL: {
      if (dev->desc_device.iSerialNumber != 0) {
        langid = tu_le16toh(xfer->setup->wIndex); // langid from length's request
        const uint8_t str_len = xfer->buffer[0];
        is_enum_failed = !tuh_descriptor_get_string(daddr, dev->desc_device.iSerialNumber, langid, _usbh_epbuf.ctrl,
                                                    str_len, process_enumeration,
                                                    enum_user_data(ENUM_GET_9BYTE_CONFIG_DESC));
        break;
      }
      TU_ATTR_FALLTHROUGH;
    }

    case ENUM_GET_9BYTE_CONFIG_DESC: {
      // Get 9-byte for total length
      uint8_t const config_idx = 0;
      TU_LOG_USBH("Get Configuration[%u] Descriptor (9 bytes)\r\n", config_idx);
      is_enum_failed = !tuh_descriptor_get_configuration(daddr, config_idx, _usbh_epbuf.ctrl, 9, process_enumeration,
                                                         enum_user_data(ENUM_GET_FULL_CONFIG_DESC));
      break;
    }

    case ENUM_GET_FULL_CONFIG_DESC: {
      uint8_t const* desc_config = _usbh_epbuf.ctrl;

      // Use offsetof to avoid pointer to the odd/misaligned address
      uint16_t const total_len = tu_le16toh(tu_unaligned_read16(desc_config + offsetof(tusb_desc_configuration_t, wTotalLength)));

      if (total_len > CFG_TUH_ENUMERATION_BUFSIZE) {
        TU_LOG1("Configuration wTotalLength %u exceeds CFG_TUH_ENUMERATION_BUFSIZE\r\n", total_len);
        is_enum_failed = true;
        break;
      }

      // Get full configuration descriptor
      // Assumption: xfer was a GET_DESCRIPTOR request, so the index is in wValue and not wIndex.
      uint8_t const config_idx = (uint8_t) (tu_le16toh(xfer->setup->wValue) & 0xFF);
      TU_LOG_USBH("Get Configuration[%u] Descriptor\r\n", config_idx);
      is_enum_failed = !tuh_descriptor_get_configuration(daddr, config_idx, _usbh_epbuf.ctrl, total_len,
                                                         process_enumeration, enum_user_data(ENUM_SET_CONFIG));
      break;
    }

    case ENUM_SET_CONFIG: {
      // Assumption: xfer was a GET_DESCRIPTOR request, so the index is in wValue and not wIndex.
      uint8_t config_idx = (uint8_t) (tu_le16toh(xfer->setup->wValue) & 0xFF);

      // Pointer to data from previous GET_DESCRIPTOR request. Allows us to get the bConfigurationValue used in SET_CONFIGURATION request.
      tusb_desc_configuration_t const* desc_config =
      (tusb_desc_configuration_t const*) _usbh_epbuf.ctrl;

      // wTotalLength was only bounded on the 9-byte read, the device can report a larger value in the full descriptor
      uint16_t const total_len = tu_le16toh(tu_unaligned_read16(_usbh_epbuf.ctrl + offsetof(tusb_desc_configuration_t, wTotalLength)));
      if (!TUH_VALIDATE_BASIC(total_len <= tu_le16toh(xfer->setup->wLength))) {
        TU_LOG_USBH("Configuration wTotalLength %u exceeds requested length\r\n", total_len);
        is_enum_failed = true;
        break;
      }

      if (tuh_enum_descriptor_configuration_cb(daddr, config_idx, (const tusb_desc_configuration_t*) _usbh_epbuf.ctrl)) {
        is_enum_failed = !tuh_configuration_set(daddr, desc_config->bConfigurationValue, process_enumeration,
                                                enum_user_data(ENUM_CONFIG_DRIVER));
      } else {
        config_idx++;
        if (config_idx >= dev->desc_device.bNumConfigurations) {
          TU_LOG_USBH("No acceptable configuration\r\n");
          is_enum_failed = true;
          break;
        }
        TU_LOG_USBH("Get Configuration[%u] Descriptor (9 bytes)\r\n", config_idx);
        is_enum_failed = !tuh_descriptor_get_configuration(daddr, config_idx, _usbh_epbuf.ctrl, 9, process_enumeration,
                                                           enum_user_data(ENUM_GET_FULL_CONFIG_DESC));
      }
      break;
    }

    case ENUM_CONFIG_DRIVER: {
      TU_LOG_USBH("Device configured\r\n");
      dev->configured = 1;

      // Parse configuration & set up drivers
      // driver_open() must not make any usb transfer
      if (!enum_parse_configuration_desc(daddr, (tusb_desc_configuration_t*) _usbh_epbuf.ctrl)) {
        TU_LOG1("Failed to bind class drivers\r\n");
        is_enum_failed = true;
        break;
      }

  #if CFG_TUH_HUB
      // get next hub status now since device can be unplugged before set_configure() is complete. Not before the bind:
      // on its failure enum_full_complete() resumes polling, a second arm could start a second port status sequence
      if (_usbh_data.dev0_bus.hub_addr != 0) {
        hub_edpt_status_xfer(_usbh_data.dev0_bus.hub_addr);
      }
  #endif

      // Start the Set Configuration process for interfaces (itf = TUSB_INDEX_INVALID_8)
      // Since driver can perform control transfer within its set_config, this is done asynchronously.
      // The process continue with next interface when class driver complete its sequence with usbh_driver_set_config_complete()
      // TODO use separated API instead of using TUSB_INDEX_INVALID_8
      usbh_driver_set_config_complete(daddr, TUSB_INDEX_INVALID_8);
      break;
    }

    default:
      is_enum_failed = true;
      break;
  }

  if (is_enum_failed) {
    enum_failed();
  }
}

static uint8_t enum_get_new_address(bool is_hub) {
  uint8_t start;
  uint8_t end;

  if ( is_hub ) {
    start = CFG_TUH_DEVICE_MAX;
    end   = start + CFG_TUH_HUB;
  }else {
    start = 0;
    end   = start + CFG_TUH_DEVICE_MAX;
  }

  for (uint8_t idx = start; idx < end; idx++) {
    if (0 == _usbh_devices[idx].connected) {
      return (idx + 1);
    }
  }

#if CFG_TUH_HUB
  if ( is_hub ) {
    TU_LOG1("All addresses are occupied, try to increase CFG_TUH_HUB value.\r\n");
  }
#endif // CFG_TUH_HUB

  return 0; // invalid address
}

static bool enum_parse_configuration_desc(uint8_t dev_addr, tusb_desc_configuration_t const* desc_cfg) {
  usbh_device_t* dev = get_device(dev_addr);
  TU_VERIFY(dev != NULL);
  uint16_t const total_len = tu_le16toh(desc_cfg->wTotalLength);
  uint8_t const* desc_end = ((uint8_t const*) desc_cfg) + total_len;
  uint8_t const* p_desc   = tu_desc_next(desc_cfg);

  TU_LOG_USBH("Parsing Configuration descriptor (wTotalLength = %u)\r\n", total_len);

  // Fix endpoint sizes before any driver opens: a driver can then check wMaxPacketSize against its buffers before
  // opening an endpoint, and reads the size tuh_edpt_open() uses. Alternate settings are fixed here too.
  if (dev->bus_info.speed == TUSB_SPEED_FULL) {
    for (const uint8_t *p = p_desc; tu_desc_in_bounds(p, desc_end) && tu_desc_len(p) > 0; p = tu_desc_next(p)) {
      if (TUSB_DESC_ENDPOINT == tu_desc_type(p) && tu_desc_len(p) >= sizeof(tusb_desc_endpoint_t)) {
        edpt_fix_fullspeed_bulk_size((tusb_desc_endpoint_t *)(uintptr_t)p, TUSB_SPEED_FULL);
      }
    }
  }

  // parse all interfaces
  while (tu_desc_in_bounds(p_desc, desc_end)) {
    // skip if not interface, or shorter than defined: drivers read its fields before any length check of their own
    if (TUSB_DESC_INTERFACE != tu_desc_type(p_desc) || tu_desc_len(p_desc) < sizeof(tusb_desc_interface_t)) {
      p_desc = tu_desc_interface_next(p_desc, desc_end);
      continue;
    }
    const tusb_desc_interface_t *desc_itf = (const tusb_desc_interface_t *)p_desc;

    // uint16_t const drv_len = tu_desc_get_interface_total_len(desc_itf, assoc_itf_count, (uint16_t)
    // (desc_end-p_desc)); TU_ASSERT(drv_len >= sizeof(tusb_desc_interface_t));

    // Find a driver for this interface
    const uint16_t remaining_len = (uint16_t)(desc_end - p_desc);
    uint8_t        drv_id;
    for (drv_id = 0; drv_id < TOTAL_DRIVER_COUNT; drv_id++) {
      const usbh_class_driver_t *driver = get_driver(drv_id);
      if (driver) {
        const uint16_t drv_len = driver->open(dev->bus_info.rhport, dev_addr, desc_itf, remaining_len);
        if ((sizeof(tusb_desc_interface_t) <= drv_len) && (drv_len <= remaining_len)) {
          // open successfully
          TU_LOG_USBH("  %s opened\r\n", driver->name);

          // bind found driver to all interfaces and endpoint within drv_len
          TU_VERIFY(tu_bind_driver_to_ep_itf(drv_id, dev->ep2drv, dev->itf2drv, CFG_TUH_INTERFACE_MAX,
                                             CFG_TUH_ENDPOINT_MAX, p_desc, drv_len));

          p_desc += drv_len; // next Interface
          break;             // exit driver find loop
        }
      }
    }

    // no driver found
    if (drv_id == TOTAL_DRIVER_COUNT) {
      p_desc = tu_desc_interface_next(p_desc, desc_end); // skip this interface
      TU_LOG_USBH("[%u:%u] Interface %u: class = %u subclass = %u protocol = %u is not supported\r\n",
                  dev->bus_info.rhport, dev_addr, desc_itf->bInterfaceNumber, desc_itf->bInterfaceClass,
                  desc_itf->bInterfaceSubClass, desc_itf->bInterfaceProtocol);
    }
  }

  if (p_desc < desc_end) {
    // A descriptor with bLength < 2 or running past wTotalLength: the device is off spec (e.g. wrong wTotalLength).
    // Parsed interfaces should still be usable
    TU_LOG_USBH("Encountered a malformed descriptor after %" PRIu32 " bytes\r\n", (uint32_t)p_desc - (uint32_t)desc_cfg);
  }

  return true;
}

void usbh_driver_set_config_complete(uint8_t dev_addr, uint8_t itf_num) {
  usbh_device_t* dev = get_device(dev_addr);
  TU_ASSERT(dev != NULL,);
  // Drivers complete after the application's mount callback, which may run tuh_task() and remove the device (#4425).
  // Rejects a removed or unconfigured device or another address, but not a same-address replacement already configured.
  TU_VERIFY(dev->configured && dev_addr == _usbh_data.enumerating_daddr,);

  for(itf_num++; itf_num < CFG_TUH_INTERFACE_MAX; itf_num++) {
    // continue with next valid interface
    // IAD binding interface such as CDCs should return itf_num + 1 when complete
    // with usbh_driver_set_config_complete()
    uint8_t const drv_id = dev->itf2drv[itf_num];
    usbh_class_driver_t const * driver = get_driver(drv_id);
    if (driver != NULL) {
      TU_LOG_USBH("%s set config: itf = %u\r\n", driver->name, itf_num);
      driver->set_config(dev_addr, itf_num);
      break;
    }
  }

  // all interfaces are configured
  if (itf_num == CFG_TUH_INTERFACE_MAX) {
    enum_full_complete(true);

    if (is_hub_addr(dev_addr)) {
      TU_LOG_USBH("HUB address = %u is mounted\r\n", dev_addr);
    }else {
      // Invoke callback if available
      dev->mounted = 1;
      tuh_mount_cb(dev_addr);
    }
  }
}

// End the current enumeration; on failure also close the half-enumerated device and its class drivers, unless
// enum_failed() already did
static void enum_teardown(bool success) {
  const uint8_t daddr      = _usbh_data.enumerating_daddr;
  const bool    child_held = (_usbh_data.enum_failed_child_daddr != 0);
  _usbh_data.enumerating_daddr       = TUSB_INDEX_INVALID_8; // end this enumeration attempt
  _usbh_data.enum_failed_child_daddr = 0;
  _usbh_data.call_after.func = NULL;

  if (!success && !child_held && daddr <= TOTAL_DEVICES) {
    usbh_device_close(_usbh_data.dev0_bus.rhport, daddr);
    if (daddr > 0) {
      close_class_drivers(daddr); // a bind failure can leave drivers open
      clear_device(get_device(daddr));
    }
  }
}

#if CFG_TUH_HUB
// A failed hub child's port is disabled before the enumeration ends, see enum_hub_port_disable_send()
static bool enum_hub_can_disable_port(void) {
  const uint8_t hub_addr = _usbh_data.dev0_bus.hub_addr;
  return hub_addr != 0 && _usbh_data.enumerating_daddr <= TOTAL_DEVICES && !_usbh_data.attach_teardown &&
         tuh_connected(hub_addr);
}

// A hub keeps a failed child's port enabled after usbh gave up on it, so the child still answers on the bus: at
// address 0 together with the next child the hub resets, or at its own address together with the next device
// enum_get_new_address() gives that address to. Its enumeration stays open, holding every attach, until the hub
// disabled its port (USB 2.0 11.5, 11.24.2.2: a compliant hub accepts it, even for a port already disabled, as
// corrected by the 2000-12 errata; no C_PORT_ENABLE follows, 11.24.2.7.2.2). Given up once the hub is gone or after
// ENUM_XFER_ATTEMPT_MAX requests, failed or refused, ENUM_XFER_RETRY_DELAY_MS apart
static void enum_hub_port_disable_send(void) {
  const tuh_bus_info_t *dev0_bus = &_usbh_data.dev0_bus;
  if (!tuh_connected(dev0_bus->hub_addr) || _usbh_data.enum_xfer_retry >= ENUM_XFER_ATTEMPT_MAX) {
    TU_LOG_USBH("Hub %u port %u not disabled, giving up\r\n", dev0_bus->hub_addr, dev0_bus->hub_port);
    enum_full_complete(false);
    return;
  }
  _usbh_data.enum_xfer_retry++;
  if (!hub_port_clear_feature(dev0_bus->hub_addr, dev0_bus->hub_port, HUB_FEATURE_PORT_ENABLE, enum_hub_port_disabled,
                              enum_user_data(0))) {
    (void) usbh_defer_func_ms_async(ENUM_XFER_RETRY_DELAY_MS, enum_delay_async, ENUM_AFTER_PORT_DISABLE_RETRY_DELAY);
  }
}

// A failure, a removed hub's cancel included, only arms the retry timer: the next send gives up from the usbh task.
// A held address is freed once the port is disabled, and kept when a timeout or abort ends the stage
static void enum_hub_port_disabled(tuh_xfer_t *xfer) {
  if (_usbh_data.enumerating_daddr != 0 || enum_gen_is_stale(xfer)) {
    return;
  }
  if (xfer->result == XFER_RESULT_FAILED || xfer->result == XFER_RESULT_STALLED) {
    (void) usbh_defer_func_ms_async(ENUM_XFER_RETRY_DELAY_MS, enum_delay_async, ENUM_AFTER_PORT_DISABLE_RETRY_DELAY);
    return;
  }
  // every close of the failed child zeroes enum_failed_child_daddr, so a child found here is as enum_failed() left it
  usbh_device_t *child = get_device(_usbh_data.enum_failed_child_daddr);
  if (xfer->result == XFER_RESULT_SUCCESS && child != NULL) {
    clear_device(child);
  }
  enum_full_complete(false);
}
#endif

// End a failed enumeration; a hub child's port is disabled first, see enum_hub_port_disable_send()
static void enum_failed(void) {
  #if CFG_TUH_HUB
  if (enum_hub_can_disable_port()) {
    _usbh_data.call_after.func = NULL;
    _usbh_data.enum_xfer_retry = 0;
    _usbh_data.enum_gen++; // drops a request of the failed attempt still in flight
    const uint8_t daddr = _usbh_data.enumerating_daddr;
    // the child already has an address: close it as an unplug does, but keep the address from being given to the
    // next device until its port is disabled
    if (daddr != 0) {
      // enter the port-disable stage, as a failed child at address 0 does; usbh_device_close() then closes daddr as a
      // device outside the enumeration, which stays open
      _usbh_data.enumerating_daddr = 0;
      usbh_device_close(_usbh_data.dev0_bus.rhport, daddr);
      _usbh_data.enum_failed_child_daddr = daddr; // only now, so a later close of daddr is a removal
      close_class_drivers(daddr);
      usbh_device_t *dev = get_device(daddr);
      if (dev != NULL) { // always: daddr is the enumerating device's address
        clear_device(dev);
        // removing keeps it out of tuh_connected(), and connected out of enum_get_new_address() until the port is
        // disabled or remove_device_tree() sees it unplugged
        dev->bus_info  = _usbh_data.dev0_bus;
        dev->removing  = 1;
        dev->connected = 1;
      }
    }
    enum_hub_port_disable_send();
    return;
  }
  #endif
  enum_full_complete(false);
}

static void enum_full_complete(bool success) {
  TU_LOG_USBH("Enumeration complete: success = %u\r\n", success);
  // defensive: the next enumeration would rewrite dev0_bus, but the teardown's cancel callbacks cannot start one, as
  // usbh_task_run() skips while ctrl_cancelling
  const tuh_bus_info_t dev0_bus = _usbh_data.dev0_bus;
  enum_teardown(success);

  #if CFG_TUH_HUB
  // Hub status is already requested in case of successful enumeration
  // a removed hub took the child with it, and is neither polled nor sent a request
  if (!success && dev0_bus.hub_addr != 0 && tuh_connected(dev0_bus.hub_addr)) {
    hub_edpt_status_xfer(dev0_bus.hub_addr);
  }
  #endif

  const uint8_t rhport = dev0_bus.rhport;
  if (rhport != _usbh_data.root_retry_rhport) {
    _usbh_data.root_retry_rhport = rhport; // the budget is per port, and only one port enumerates at a time
    _usbh_data.root_retry_count = 0;
  }

  if (success || _usbh_data.attach_teardown || dev0_bus.hub_addr != 0 ||
      !hcd_port_connect_status(rhport)) {
    // The budget covers one attachment, so it has to be given back when that attachment ends,
    // whether it succeeded or the device was unplugged part-way through. Carrying a spent count
    // into the next device would deny it the retries it has not used. An attach event that tore
    // down this enumeration is such a fresh start, and needs no retry of its own: the handler that
    // set the flag goes on to enumerate the device that has just arrived.
    _usbh_data.root_retry_count = 0;
  } else {
    // A device behind a hub gets another chance from the next port status change, but nothing ever
    // retries the root port: the host stays dead until reboot. Re-post the attach so the port is
    // reset and enumerated again, e.g. after the controller dropped it on a bus error.
    if (_usbh_data.root_retry_count < USBH_ENUM_ROOT_RETRY_MAX) {
      _usbh_data.root_retry_count++;
      TU_LOG_USBH("Retry root port enumeration %u/%u\r\n", _usbh_data.root_retry_count, USBH_ENUM_ROOT_RETRY_MAX);
      hcd_event_device_attach(rhport, false);
    } else {
      _usbh_data.root_retry_count = 0; // give up on this attach, but allow a later one to retry again
    }
  }
}

// Device failed an enumeration transfer: restart as dev0 with a fresh port reset.
// False (nothing changed) when attempts are used up or an unplug already invalidated the device.
static bool enum_retry(void) {
#if CFG_TUH_ENUM_ATTEMPT_MAX > 1
  if (_usbh_data.enumerating_daddr == TUSB_INDEX_INVALID_8 ||
      _usbh_data.enum_attempt + 1 >= CFG_TUH_ENUM_ATTEMPT_MAX) {
    return false;
  }
  enum_teardown(false);
  _usbh_data.enum_attempt++;
  _usbh_data.enum_xfer_retry = 0;
  _usbh_data.enum_gen++;
  TU_LOG_USBH("Enumeration failed, retry attempt %u/%u\r\n", _usbh_data.enum_attempt + 1, CFG_TUH_ENUM_ATTEMPT_MAX);
  _usbh_data.enumerating_daddr = 0;
  usbh_defer_func_ms_async(ENUM_DEBOUNCING_DELAY_MS, enum_delay_async, ENUM_AFTER_DEBOUNCING_DELAY);
  return true;
#else
  return false;
#endif
}

// Device failed an enumeration request (after the immediate USBH_CONTROL_RETRY_MAX resends): send it again after
// ENUM_XFER_RETRY_DELAY_MS without a port reset, so a device still recovering from the reset gets more time; a reset
// would restart its recovery. A timeout is not retried, the device already NAKed for CFG_TUH_CONTROL_TIMEOUT_MS.
// False (nothing changed) when the request's tries are used up or an unplug already invalidated the device.
static bool enum_xfer_retry(const tuh_xfer_t *xfer) {
  if (XFER_RESULT_FAILED != xfer->result || _usbh_data.enumerating_daddr == TUSB_INDEX_INVALID_8 ||
      _usbh_data.enum_xfer_retry + 1 >= ENUM_XFER_ATTEMPT_MAX) {
    return false;
  }
  usbh_pending_ctrl_t *saved = &_usbh_data.enum_xfer;
  saved->setup     = *xfer->setup;
  saved->data.buffer    = xfer->buffer;
  saved->data.user_data = xfer->user_data;
  saved->daddr     = xfer->daddr;
  TU_VERIFY(usbh_defer_func_ms_async(ENUM_XFER_RETRY_DELAY_MS, enum_delay_async, ENUM_AFTER_XFER_RETRY_DELAY));

  _usbh_data.enum_xfer_retry++;
  TU_LOG_USBH("Enumeration request failed, try %u/%u in %u ms\r\n", _usbh_data.enum_xfer_retry + 1,
              ENUM_XFER_ATTEMPT_MAX, ENUM_XFER_RETRY_DELAY_MS);
  return true;
}

#endif
