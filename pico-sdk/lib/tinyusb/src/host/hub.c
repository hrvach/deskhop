/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if (CFG_TUH_ENABLED && CFG_TUH_HUB)

#include "hcd.h"
#include "usbh.h"
#include "usbh_pvt.h"
#include "hub.h"

// Debug level, TUSB_CFG_DEBUG must be at least this level for debug message
#define HUB_DEBUG   2
#define TU_LOG_DRV(...)   TU_LOG(HUB_DEBUG, __VA_ARGS__)

// consecutive failed status-change polls before the hub or a port status is read directly
#define HUB_POLL_FAIL_THRESHOLD  3

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF
//--------------------------------------------------------------------+
// Status change buffer: the IN transfer is one whole packet (a controller, e.g. dwc2, accepts a full packet whatever the
// transfer has left), so the endpoint's packet size must fit. 8 bytes, as Linux's hub driver: the bitmap of a hub up
// to 63 ports, and hubs declaring an 8-byte status endpoint for fewer ports
#define HUB_STATUS_CHANGE_BUFSIZE 8

typedef struct {
  uint8_t itf_num;
  uint8_t ep_in;
  uint8_t ep_in_mps;

  // from hub descriptor
  uint8_t bNbrPorts;
  // uint16_t wHubCharacteristics;
  bool mtt;

  uint8_t poll_failed_count; // consecutive failed status-change interrupt polls
  uint8_t recover_port;      // last status read by the recovery: 0 = hub, 1..bNbrPorts = port
  bool    status_seq_active; // a status sequence owns ctrl_buf: it re-arms the poll, or an attach hands that to usbh
} hub_interface_t;
TU_VERIFY_STATIC(sizeof(hub_interface_t) == 8, "keep get_hub_itf() indexing a shift");

typedef struct {
  TUH_EPBUF_DEF(status_change, HUB_STATUS_CHANGE_BUFSIZE); // interrupt endpoint
  TUH_EPBUF_DEF(ctrl_buf, TUH_CTRL_BUFSIZE(CFG_TUH_HUB_BUFSIZE)); // control IN: whole packets, see TUH_CTRL_BUFSIZE
} hub_epbuf_t;

static hub_interface_t hub_itfs[CFG_TUH_HUB];
CFG_TUH_MEM_SECTION static hub_epbuf_t hub_epbufs[CFG_TUH_HUB];


static hub_interface_t* get_hub_itf(uint8_t daddr) {
  return &hub_itfs[daddr-1-CFG_TUH_DEVICE_MAX];
}

static hub_epbuf_t* get_hub_epbuf(uint8_t daddr) {
  return &hub_epbufs[daddr-1-CFG_TUH_DEVICE_MAX];
}

// last port GET_STATUS response, kept in ctrl_buf until the next data-stage request to this hub
static const hub_port_status_response_t* get_port_status(uint8_t daddr) {
  return (const hub_port_status_response_t*) (uintptr_t) get_hub_epbuf(daddr)->ctrl_buf;
}

#if CFG_TUSB_DEBUG >= HUB_DEBUG
static char const* const _hub_feature_str[] = {
  [HUB_FEATURE_PORT_CONNECTION          ] = "PORT_CONNECTION",
  [HUB_FEATURE_PORT_ENABLE              ] = "PORT_ENABLE",
  [HUB_FEATURE_PORT_SUSPEND             ] = "PORT_SUSPEND",
  [HUB_FEATURE_PORT_OVER_CURRENT        ] = "PORT_OVER_CURRENT",
  [HUB_FEATURE_PORT_RESET               ] = "PORT_RESET",
  [HUB_FEATURE_PORT_POWER               ] = "PORT_POWER",
  [HUB_FEATURE_PORT_LOW_SPEED           ] = "PORT_LOW_SPEED",
  [HUB_FEATURE_PORT_CONNECTION_CHANGE   ] = "PORT_CONNECTION_CHANGE",
  [HUB_FEATURE_PORT_ENABLE_CHANGE       ] = "PORT_ENABLE_CHANGE",
  [HUB_FEATURE_PORT_SUSPEND_CHANGE      ] = "PORT_SUSPEND_CHANGE",
  [HUB_FEATURE_PORT_OVER_CURRENT_CHANGE ] = "PORT_OVER_CURRENT_CHANGE",
  [HUB_FEATURE_PORT_RESET_CHANGE        ] = "PORT_RESET_CHANGE",
  [HUB_FEATURE_PORT_TEST                ] = "PORT_TEST",
  [HUB_FEATURE_PORT_INDICATOR           ] = "PORT_INDICATOR",
};
#endif

//--------------------------------------------------------------------+
// HUB
//--------------------------------------------------------------------+
bool hub_port_clear_feature(uint8_t hub_addr, uint8_t hub_port, uint8_t feature,
                            tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  tusb_control_request_t const request = {
    .bmRequestType_bit = {
      .recipient = (hub_port == 0) ? TUSB_REQ_RCPT_DEVICE : TUSB_REQ_RCPT_OTHER,
      .type      = TUSB_REQ_TYPE_CLASS,
      .direction = TUSB_DIR_OUT
    },
    .bRequest = HUB_REQUEST_CLEAR_FEATURE,
    .wValue   = feature,
    .wIndex   = hub_port,
    .wLength  = 0
  };

  tuh_xfer_t xfer = {
    .daddr       = hub_addr,
    .ep_addr     = 0,
    .setup       = &request,
    .buffer      = NULL,
    .complete_cb = complete_cb,
    .user_data   = user_data
  };

  TU_LOG_DRV("HUB Clear Feature: %s, addr = %u port = %u\r\n", _hub_feature_str[feature], hub_addr, hub_port);
  return tuh_control_xfer(&xfer);
}

bool hub_port_set_feature(uint8_t hub_addr, uint8_t hub_port, uint8_t feature,
                          tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  tusb_control_request_t const request = {
    .bmRequestType_bit = {
      .recipient = (hub_port == 0) ? TUSB_REQ_RCPT_DEVICE : TUSB_REQ_RCPT_OTHER,
      .type      = TUSB_REQ_TYPE_CLASS,
      .direction = TUSB_DIR_OUT
    },
    .bRequest = HUB_REQUEST_SET_FEATURE,
    .wValue   = feature,
    .wIndex   = hub_port,
    .wLength  = 0
  };

  tuh_xfer_t xfer = {
    .daddr       = hub_addr,
    .ep_addr     = 0,
    .setup       = &request,
    .buffer      = NULL,
    .complete_cb = complete_cb,
    .user_data   = user_data
  };

  TU_LOG_DRV("HUB Set Feature: %s, addr = %u port = %u\r\n", _hub_feature_str[feature], hub_addr, hub_port);
  return tuh_control_xfer(&xfer);
}

bool hub_port_get_status(uint8_t hub_addr, uint8_t hub_port, void* resp,
                         tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  tusb_control_request_t const request = {
    .bmRequestType_bit = {
      .recipient = (hub_port == 0) ? TUSB_REQ_RCPT_DEVICE : TUSB_REQ_RCPT_OTHER,
      .type      = TUSB_REQ_TYPE_CLASS,
      .direction = TUSB_DIR_IN
    },
    .bRequest = HUB_REQUEST_GET_STATUS,
    .wValue   = 0,
    .wIndex   = hub_port,
    .wLength  = tu_htole16(4)
  };

  tuh_xfer_t xfer = {
    .daddr       = hub_addr,
    .ep_addr     = 0,
    .setup       = &request,
    .buffer      = (hub_port != 0) ? get_hub_epbuf(hub_addr)->ctrl_buf : resp,
    .complete_cb = complete_cb,
    .user_data   = user_data
  };

  TU_LOG_DRV("HUB Get Port Status: addr = %u port = %u\r\n", hub_addr, hub_port);
  TU_VERIFY(tuh_control_xfer(&xfer));
  return true;
}

bool hub_port_get_status_local(uint8_t hub_addr, uint8_t hub_port, hub_port_status_response_t* resp) {
  (void) hub_port;
  *resp = *get_port_status(hub_addr);
  return true;
}

//--------------------------------------------------------------------+
// CLASS-USBH API (don't require to verify parameters)
//--------------------------------------------------------------------+
bool hub_init(void) {
  tu_memclr(hub_itfs, sizeof(hub_itfs));
  return true;
}

bool hub_deinit(void) {
  return true;
}

// interrupt status endpoint descriptor at p_desc, NULL unless it lies within desc_end
static const tusb_desc_endpoint_t *get_status_ep_desc(const uint8_t *p_desc, const uint8_t *desc_end) {
  TU_VERIFY(tu_desc_len_valid(p_desc, desc_end, sizeof(tusb_desc_endpoint_t)) &&
              TUSB_DESC_ENDPOINT == tu_desc_type(p_desc), NULL);
  const tusb_desc_endpoint_t *desc_ep = (const tusb_desc_endpoint_t *) p_desc;
  TU_VERIFY(TUSB_XFER_INTERRUPT == desc_ep->bmAttributes.xfer, NULL);
  return desc_ep;
}

uint16_t hub_open(uint8_t rhport, uint8_t dev_addr, const tusb_desc_interface_t *itf_desc, uint16_t max_len) {
  (void)rhport;
  const uint8_t *desc_end = (const uint8_t *) itf_desc + max_len;

  TU_VERIFY(dev_addr > CFG_TUH_DEVICE_MAX, 0); // only a hub-class device gets a hub address
  TU_VERIFY(tu_desc_len_valid((const uint8_t *) itf_desc, desc_end, sizeof(tusb_desc_interface_t)), 0);
  TU_VERIFY(TUSB_CLASS_HUB == itf_desc->bInterfaceClass && 0 == itf_desc->bInterfaceSubClass, 0);

  // Descriptors longer than defined are valid and their extra bytes are skipped (USB 2.0 9.5): walk by bLength
  // within max_len. Alt setting 0 and its status endpoint
  const uint8_t              *p_desc  = tu_desc_edpt_next((const uint8_t *) itf_desc, desc_end);
  const tusb_desc_endpoint_t *desc_ep = get_status_ep_desc(p_desc, desc_end);
  TU_ASSERT(desc_ep != NULL, 0);
  p_desc = tu_desc_interface_next(p_desc, desc_end);

  // Check device descriptor for MTT hub (bDeviceProtocol == 2)
  // MTT hub has 2 alt settings: alt 0 is STT (protocol 1), alt 1 is MTT (protocol 2)
  // Consume both alt settings and use alt setting 1 for endpoint
  bool               mtt = false;
  tusb_desc_device_t desc_dev;
  if (tuh_descriptor_get_device_local(dev_addr, &desc_dev) && desc_dev.bDeviceProtocol == HUB_PROTOCOL_HIGH_SPEED_MTT) {
    TU_ASSERT(tu_desc_len_valid(p_desc, desc_end, sizeof(tusb_desc_interface_t)) &&
                TUSB_DESC_INTERFACE == tu_desc_type(p_desc), 0);
    const tusb_desc_interface_t *desc_alt1 = (const tusb_desc_interface_t *) p_desc;
    TU_ASSERT(desc_alt1->bInterfaceClass == TUSB_CLASS_HUB &&
                desc_alt1->bInterfaceProtocol == HUB_PROTOCOL_HIGH_SPEED_MTT, 0);
    p_desc  = tu_desc_edpt_next(p_desc, desc_end);
    desc_ep = get_status_ep_desc(p_desc, desc_end);
    TU_ASSERT(desc_ep != NULL, 0);
    p_desc = tu_desc_interface_next(p_desc, desc_end);
    mtt    = true;
  }

  // Interrupt Status endpoint, armed as one packet into the HUB_STATUS_CHANGE_BUFSIZE buffer (a bit per port): a larger
  // packet would write past it. Failing here leaves the hub unopened, so nothing behind it enumerates
  uint16_t const ep_in_mps = tu_edpt_packet_size(desc_ep);
  TU_ASSERT(TUH_VALIDATE_BASIC(ep_in_mps > 0 && ep_in_mps <= HUB_STATUS_CHANGE_BUFSIZE), 0);
  TU_ASSERT(tuh_edpt_open(dev_addr, desc_ep), 0);

  // set only once opened: hub_close() clears an opened hub
  hub_interface_t *p_hub = get_hub_itf(dev_addr);
  p_hub->mtt       = mtt;
  p_hub->itf_num   = itf_desc->bInterfaceNumber;
  p_hub->ep_in     = desc_ep->bEndpointAddress;
  p_hub->ep_in_mps = (uint8_t) ep_in_mps;

  return (uint16_t) (p_desc - (const uint8_t *) itf_desc);
}

void hub_close(uint8_t dev_addr) {
  TU_VERIFY(dev_addr > CFG_TUH_DEVICE_MAX, );
  hub_interface_t* p_hub = get_hub_itf(dev_addr);

  if (p_hub->ep_in) {
    TU_LOG_DRV("  HUB close addr = %d\r\n", dev_addr);
    tu_memclr(p_hub, sizeof( hub_interface_t));
  }
}

bool hub_edpt_status_xfer(uint8_t daddr) {
  hub_interface_t* p_hub = get_hub_itf(daddr);
  hub_epbuf_t* p_epbuf = get_hub_epbuf(daddr);

  TU_VERIFY(p_hub->ep_in != 0); // closed
  TU_VERIFY(!p_hub->status_seq_active); // usbh ending an enumeration: the running sequence re-arms
  TU_VERIFY(usbh_edpt_claim(daddr, p_hub->ep_in));
  if (!usbh_edpt_xfer(daddr, p_hub->ep_in, p_epbuf->status_change, p_hub->ep_in_mps)) {
    usbh_edpt_release(daddr, p_hub->ep_in);
    return false;
  }

  return true;
}

//--------------------------------------------------------------------+
// Set Configure
//--------------------------------------------------------------------+
static void config_set_port_power (tuh_xfer_t* xfer);
static void config_port_power_complete (tuh_xfer_t* xfer);
static void config_get_hub_descriptor(tuh_xfer_t* xfer);

// usbh holds every later enumeration until SET_CONFIG completes, so each path of the chain ends here (#4064).
// The status poll is armed only for a hub whose port count is known: without it the hub serves no port.
static void config_complete(uint8_t daddr, bool arm_poll) {
  hub_interface_t *p_hub = get_hub_itf(daddr);
  TU_VERIFY(p_hub->ep_in != 0,); // closed meanwhile: usbh no longer waits for it

  if (arm_poll && !hub_edpt_status_xfer(daddr)) {
    TU_MESS_FAILED();
    TU_BREAKPOINT();
  }
  usbh_driver_set_config_complete(daddr, p_hub->itf_num);
}

bool hub_set_config(uint8_t daddr, uint8_t itf_num) {
  hub_interface_t* p_hub = get_hub_itf(daddr);
  TU_ASSERT(itf_num == p_hub->itf_num);

  // Set Alternate Setting 1 for MTT hub
  if (p_hub->mtt && tuh_interface_set(daddr, itf_num, 1, config_get_hub_descriptor, 0)) {
    return true;
  }

  // a SET_INTERFACE that failed to queue goes on as single-TT, like a failed one
  tuh_xfer_t xfer;
  xfer.daddr     = daddr;
  xfer.ep_addr   = 0;
  xfer.result    = p_hub->mtt ? XFER_RESULT_FAILED : XFER_RESULT_SUCCESS;
  xfer.user_data = 0;
  config_get_hub_descriptor(&xfer);

  return true;
}

static void config_get_hub_descriptor(tuh_xfer_t* xfer) {
  const uint8_t daddr = xfer->daddr;
  TU_VERIFY(tuh_connected(daddr),);
  if (xfer->result != XFER_RESULT_SUCCESS) {
    // A STALL keeps alternate setting 0, single-TT (USB 2.0 9.4.10, 11.23.1); after a transport error the setting is
    // unknown. Either way schedule it as single-TT: one TT budget for every port is safe for both organizations.
    get_hub_itf(daddr)->mtt = false;
  }

  // Get Hub Descriptor: the descriptor type goes in the high byte of wValue (USB 2.0 11.24.2.5). Some hubs, e.g. the
  // VIA VL817 (2109:2817), STALL a request with type 0, and then none of their ports would be served
  tusb_control_request_t const request = {
    .bmRequestType_bit = {
      .recipient = TUSB_REQ_RCPT_DEVICE,
      .type      = TUSB_REQ_TYPE_CLASS,
      .direction = TUSB_DIR_IN
    },
    .bRequest = HUB_REQUEST_GET_DESCRIPTOR,
    .wValue   = tu_htole16(HUB_DESC_TYPE_HUB << 8),
    .wIndex   = 0,
    .wLength  = tu_htole16(sizeof(hub_desc_cs_t))
  };

  xfer->setup       = &request;
  xfer->buffer      = get_hub_epbuf(daddr)->ctrl_buf;
  xfer->complete_cb = config_set_port_power;

  if (!tuh_control_xfer(xfer)) {
    config_complete(daddr, false);
  }
}

// power the port after prev_port; once every port is done, arm the status poll and complete SET_CONFIG
static void config_power_next_port(uint8_t daddr, uint8_t prev_port) {
  if (prev_port < get_hub_itf(daddr)->bNbrPorts &&
      hub_port_set_feature(daddr, (uint8_t) (prev_port + 1), HUB_FEATURE_PORT_POWER, config_port_power_complete, 0)) {
    return;
  }
  config_complete(daddr, true);
}

static void config_set_port_power (tuh_xfer_t* xfer) {
  uint8_t const daddr = xfer->daddr;
  TU_VERIFY(tuh_connected(daddr),);
  // a compliant hub returns all 9 bytes requested (USB 2.0 11.23.2.1); a short reply leaves stale ctrl_buf bytes
  if (XFER_RESULT_SUCCESS != xfer->result || xfer->actual_len < sizeof(hub_desc_cs_t)) {
    TU_LOG_DRV("HUB Get Hub Descriptor failed, addr = %u: no port is served\r\n", daddr);
    config_complete(daddr, false);
    return;
  }

  hub_interface_t* p_hub = get_hub_itf(daddr);
  hub_epbuf_t* p_epbuf = get_hub_epbuf(daddr);

  // only use the number of ports in the hub descriptor
  hub_desc_cs_t const* desc_hub = (hub_desc_cs_t const*) p_epbuf->ctrl_buf;
  p_hub->bNbrPorts = desc_hub->bNbrPorts;

  // May need to GET_STATUS

  // Set Port Power to be able to detect connection, starting with port 1
  config_power_next_port(daddr, 0);
}

static void config_port_power_complete (tuh_xfer_t* xfer) {
  TU_VERIFY(tuh_connected(xfer->daddr),);
  // A port whose power request failed may still be powered (ganged or no power switching); if not, it just never
  // reports a connection. Carry on with the other ports.
  const uint8_t hub_port = (uint8_t) tu_le16toh(xfer->setup->wIndex);
  if (XFER_RESULT_SUCCESS != xfer->result) {
    TU_LOG_DRV("HUB Set Port Power failed, addr = %u port = %u\r\n", xfer->daddr, hub_port);
  }
  config_power_next_port(xfer->daddr, hub_port);
}

//--------------------------------------------------------------------+
// Connection Changes
//--------------------------------------------------------------------+
enum {
  STATE_IDLE = 0,
  STATE_HUB_STATUS,
  STATE_CLEAR_CHANGE,
  STATE_CHECK_CONN,
  STATE_COMPLETE
};

static void process_new_status(tuh_xfer_t* xfer);

// callback as response of interrupt endpoint polling
bool hub_xfer_cb(uint8_t daddr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  (void) xferred_bytes;
  (void) ep_addr;

  // removing, delivered before hub_close(): usbh refuses its transfers, so there is nothing to read or re-arm
  if (!tuh_connected(daddr)) {
    return true;
  }

  bool processed = false; // true if new status is processed
  hub_interface_t* p_hub = get_hub_itf(daddr);

  if (result == XFER_RESULT_SUCCESS) {
    p_hub->poll_failed_count = 0;
    hub_epbuf_t *p_epbuf = get_hub_epbuf(daddr);
    const uint8_t status_change = p_epbuf->status_change[0];
    TU_LOG_DRV("  Hub Status Change = 0x%02X\r\n", status_change);

    if (status_change == 0) {
      // The status change event was neither for the hub, nor for any of its ports.
      // This shouldn't happen, but it does with some devices. Re-Initiate the interrupt poll.
      processed = false;
    } else if (tu_bit_test(status_change, 0)) {
      // Hub bit 0 is for the hub device events
      processed = hub_get_status(daddr, p_epbuf->ctrl_buf, process_new_status, STATE_HUB_STATUS);
    } else {
      // Hub bits 1 to n are hub port events
      for (uint8_t port=1; port <= p_hub->bNbrPorts; port++) {
        if (tu_bit_test(status_change, port)) {
          processed = hub_port_get_status(daddr, port, NULL, process_new_status, STATE_CLEAR_CHANGE);
          break; // after completely processed one port, we will re-queue the status poll and handle next one
        }
      }
    }
  } else if (result == XFER_RESULT_FAILED || result == XFER_RESULT_STALLED || result == XFER_RESULT_TIMEOUT) {
    // A poll that keeps failing never reports a change (e.g. a downstream unplug). Fall back to reading
    // one status per round over EP0, ports 1..bNbrPorts then the hub, so a latched change still goes the
    // normal path. This does not repair the status endpoint itself.
    if (p_hub->bNbrPorts && ++p_hub->poll_failed_count >= HUB_POLL_FAIL_THRESHOLD) {
      p_hub->poll_failed_count = 0;
      const uint8_t port = (p_hub->recover_port < p_hub->bNbrPorts) ? (uint8_t) (p_hub->recover_port + 1) : 0;
      TU_LOG_DRV("HUB status poll keeps failing, addr = %u: read port %u status\r\n", daddr, port);
      processed = hub_port_get_status(daddr, port, get_hub_epbuf(daddr)->ctrl_buf, process_new_status,
                                      port ? STATE_CLEAR_CHANGE : STATE_HUB_STATUS);
      if (processed) {
        p_hub->recover_port = port;
      }
    }
  } else {
    p_hub->poll_failed_count = 0;
  }

  // If new status event is processed: next status pool is queued by usbh.c after handled this request
  // Otherwise re-queue the status poll here
  if (processed) {
    p_hub->status_seq_active = true; // false while the poll was armed
  } else {
    TU_ASSERT(hub_edpt_status_xfer(daddr));
  }

  return true;
}

static void process_new_status(tuh_xfer_t* xfer) {
  const uint8_t daddr = xfer->daddr;

  // usbh fails a removed hub's requests before hub_close(): nothing to re-arm
  TU_VERIFY(tuh_connected(daddr),);
  hub_interface_t *p_hub = get_hub_itf(daddr);

  // a reply shorter than requested (GET_STATUS: 4 bytes, CLEAR_FEATURE: none) fails, so a short status is
  // never decoded from the previous buffer contents
  if (xfer->result != XFER_RESULT_SUCCESS || xfer->actual_len < tu_le16toh(xfer->setup->wLength)) {
    p_hub->status_seq_active = false;
    TU_ASSERT(hub_edpt_status_xfer(daddr),);
    return;
  }

  const uint8_t port_num = (uint8_t) tu_le16toh(xfer->setup->wIndex);
  const hub_port_status_response_t *port_status = get_port_status(daddr);
  const uintptr_t state = xfer->user_data;
  bool processed = false; // true if new status is processed

  switch (state) {
    case STATE_HUB_STATUS: {
      hub_status_response_t hub_status = *((const hub_status_response_t *) (uintptr_t) xfer->buffer);
      TU_LOG_DRV("HUB Got hub status, addr = %u, status = %04x\r\n", daddr, hub_status.change.value);
      if (hub_status.change.local_power_source) {
        TU_LOG_DRV("  Local Power Change\r\n");
        processed = hub_clear_feature(daddr, HUB_FEATURE_HUB_LOCAL_POWER_CHANGE,
                                      process_new_status, STATE_COMPLETE);
      } else if (hub_status.change.over_current) {
        TU_LOG_DRV("  Over Current\r\n");
        processed = hub_clear_feature(daddr, HUB_FEATURE_HUB_OVER_CURRENT_CHANGE,
                                      process_new_status, STATE_COMPLETE);
      }
      break;
    }

    case STATE_CLEAR_CHANGE:
      // Get port status complete --> clear change
      if (port_status->change.connection) {
        // Connection change
        // Port is powered and enabled
        //TU_VERIFY(port_status.status_current.port_power && port_status.status_current.port_enable, );

        // Acknowledge Port Connection Change
        processed = hub_port_clear_feature(daddr, port_num, HUB_FEATURE_PORT_CONNECTION_CHANGE,
                                           process_new_status, STATE_CHECK_CONN);
      } else if (port_status->change.port_enable) {
        processed = hub_port_clear_feature(daddr, port_num, HUB_FEATURE_PORT_ENABLE_CHANGE,
                                           process_new_status, STATE_COMPLETE);
      } else if (port_status->change.suspend) {
        processed = hub_port_clear_feature(daddr, port_num, HUB_FEATURE_PORT_SUSPEND_CHANGE,
                                           process_new_status, STATE_COMPLETE);
      } else if (port_status->change.over_current) {
        processed = hub_port_clear_feature(daddr, port_num, HUB_FEATURE_PORT_OVER_CURRENT_CHANGE,
                                           process_new_status, STATE_COMPLETE);
      } else if (port_status->change.reset) {
        processed = hub_port_clear_feature(daddr, port_num, HUB_FEATURE_PORT_RESET_CHANGE,
                                           process_new_status, STATE_COMPLETE);
      }
      break;

    case STATE_CHECK_CONN: {
      const hcd_event_t event = {
        .rhport     = usbh_get_rhport(daddr),
        .event_id   = port_status->status.connection ? HCD_EVENT_DEVICE_ATTACH : HCD_EVENT_DEVICE_REMOVE,
        .connection = {
          .hub_addr = daddr,
          .hub_port = port_num
        }
      };
      hcd_event_handler(&event, false);
      if (event.event_id == HCD_EVENT_DEVICE_ATTACH) {
        p_hub->status_seq_active = false; // usbh re-arms the poll once it has handled this enumeration
        return;
      }
      break;
    }

    case STATE_COMPLETE:
    default:
      processed = false; // complete this status, queue next status
      break;

  }

  if (!processed) {
    p_hub->status_seq_active = false;
    TU_ASSERT(hub_edpt_status_xfer(daddr),);
  }
}

//--------------------------------------------------------------------+
// Transaction Translator
//--------------------------------------------------------------------+

// A multi-TT hub runs in its multi-TT alternate setting, with one transaction translator per downstream port. False
// also when that setting is unknown: scheduling it as single-TT is conservative.
bool hub_tt_multi(uint8_t hub_addr) {
  TU_VERIFY(hub_addr > CFG_TUH_DEVICE_MAX && hub_addr <= CFG_TUH_DEVICE_MAX + CFG_TUH_HUB);
  return get_hub_itf(hub_addr)->mtt;
}

//--------------------------------------------------------------------+
// Split ISO Slot Allocation
//--------------------------------------------------------------------+

// Best-effort ISO split windows on one transaction translator: every port of a
// single-TT hub, or one port of a multi-TT hub. Slot s is the microframe Y(s)
// a 188-byte piece is budgeted in, its start-split going out in Y(s-1) as in an
// EHCI H-frame. `used` holds the slots of every open endpoint on the TT, idle
// ones included. OUT grows from slot 0; IN grows from the end, leaving two
// complete retries. Requires 1..564 bytes for IN or 1..1023 for OUT. No
// bus-time admission, interrupt reservations or frame-spanning splits.
bool hub_iso_split_slot(uint8_t used, uint16_t packet_size, uint8_t dir, uint8_t* slot) {
  TU_VERIFY(packet_size >= 1 && packet_size <= (dir == TUSB_DIR_IN ? 564u : 1023u));
  uint8_t const count = (uint8_t) ((packet_size + 187u) / 188u);
  uint8_t const last = (dir == TUSB_DIR_IN ? 4u : 6u) - count;
  for (uint8_t i = 0; i <= last; i++) {
    uint8_t const start = dir == TUSB_DIR_IN ? last - i : i;
    uint8_t const mask = (uint8_t) (((1u << count) - 1u) << start);
    if (!(used & mask)) {
      *slot = start;
      return true;
    }
  }
  return false;
}

#endif
