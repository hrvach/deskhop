/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if (CFG_TUD_ENABLED && CFG_TUD_MSC)

#include "device/usbd.h"
#include "device/usbd_pvt.h"

#include "msc_device.h"

// Level where CFG_TUSB_DEBUG must be at least for this driver is logged
#ifndef CFG_TUD_MSC_LOG_LEVEL
  #define CFG_TUD_MSC_LOG_LEVEL   CFG_TUD_LOG_LEVEL
#endif

#define TU_LOG_DRV(...)   TU_LOG(CFG_TUD_MSC_LOG_LEVEL, __VA_ARGS__)

//--------------------------------------------------------------------+
// Weak stubs: invoked if no strong implementation is available
//--------------------------------------------------------------------+
TU_ATTR_WEAK void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4]) {
  (void) lun; (void) vendor_id; (void) product_id; (void) product_rev;
}
TU_ATTR_WEAK uint32_t tud_msc_inquiry2_cb(uint8_t lun, scsi_inquiry_resp_t *inquiry_resp, uint32_t bufsize) {
  (void) lun; (void) inquiry_resp; (void) bufsize;
  return 0;
}

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF
//--------------------------------------------------------------------+
enum {
  MSC_STAGE_CMD  = 0,
  MSC_STAGE_DATA,
  MSC_STAGE_STATUS,
  MSC_STAGE_STATUS_SENT,
  MSC_STAGE_NEED_RESET,
};

typedef struct {
  TU_ATTR_ALIGNED(4) msc_cbw_t cbw; // 31 bytes
  uint8_t  rhport;

  TU_ATTR_ALIGNED(4) msc_csw_t csw; // 13 bytes
  uint8_t  itf_num;
  uint8_t  ep_in;
  uint8_t  ep_out;

  uint32_t total_len;   // byte to be transferred, can be smaller than total_bytes in cbw
  uint32_t xferred_len; // numbered of bytes transferred so far in the Data Stage

  // Bulk Only Transfer (BOT) Protocol
  uint8_t stage;

  // SCSI Sense Response Data
  uint8_t sense_key;
  uint8_t add_sense_code;
  uint8_t add_sense_qualifier;

#if CFG_TUD_MSC_PAD_SHORT_REPLY
  bool data_padded; // Data-In reply padded with fill data up to the host's length: no case-5 STALL
#endif
  uint16_t ep_in_mps; // Bulk-In max packet size: a shorter READ10 chunk ends the Data Stage on the wire
  uint16_t ep_out_mps; // Bulk-Out max packet size: a CBW is armed as whole packets
  uint16_t write_len; // host data bytes in the buffer for tud_msc_write10_cb(), kept for an async completion or a retry
  uint16_t block_size; // LUN block size of the current READ10/WRITE10, set by rdwr10_validate_cmd()

  // Below is not cleared by a bus reset (ITF_MEM_RESET_SIZE): an async I/O the reset abandoned stays pending, and
  // tud_msc_async_io_done() reads it from any context, so the reset never makes it read false meanwhile
  bool pending_io; // an async READ10/WRITE10 is pending
}mscd_interface_t;

#define ITF_MEM_RESET_SIZE offsetof(mscd_interface_t, pending_io)

static mscd_interface_t _mscd_itf;

CFG_TUD_MEM_SECTION static struct {
  TUD_EPBUF_DEF(buf, CFG_TUD_MSC_EP_BUFSIZE);
} _mscd_epbuf;

TU_VERIFY_STATIC(CFG_TUD_MSC_EP_BUFSIZE >= 64, "CFG_TUD_MSC_EP_BUFSIZE must be at least 64");
// The buffer holds whole bulk packets: READ10 chunks end on a packet boundary, the CBW is armed as one packet, and a
// host sending a longer last OUT packet than its length stays inside the buffer on a controller that stores whole
// packets (TUP_DCD_EDPT_OUT_WHOLE_PACKET). A compliant bulk size divides TUD_EPSIZE_BULK_MAX, mscd_open() still checks
// the endpoints the configuration opens
TU_VERIFY_STATIC(CFG_TUD_MSC_EP_BUFSIZE % TUD_EPSIZE_BULK_MAX == 0,
                 "CFG_TUD_MSC_EP_BUFSIZE must be a multiple of the bulk packet size "
                 "(1024 SuperSpeed, 512 high speed, 64 full speed)");

//--------------------------------------------------------------------+
// INTERNAL OBJECT & FUNCTION DECLARATION
//--------------------------------------------------------------------+
static int32_t proc_builtin_scsi(uint8_t lun, uint8_t const scsi_cmd[16], uint8_t* buffer, uint32_t bufsize);
static void proc_read10_cmd(mscd_interface_t* p_msc);
static void proc_read_io_data(mscd_interface_t* p_msc, int32_t nbytes);
static void proc_write10_cmd(mscd_interface_t* p_msc);
static void proc_write10_host_data(mscd_interface_t* p_msc, uint32_t xferred_bytes);
static void proc_write_io_data(mscd_interface_t* p_msc, uint32_t xferred_bytes, int32_t nbytes);
static bool proc_stage_status(mscd_interface_t* p_msc);

TU_ATTR_ALWAYS_INLINE static inline bool is_data_in(uint8_t dir) {
  return tu_bit_test(dir, 7);
}

TU_ATTR_ALWAYS_INLINE static inline bool send_csw(mscd_interface_t* p_msc) {
  // Data residue is always = host expect - actual transferred
  uint8_t rhport = p_msc->rhport;
  p_msc->csw.data_residue = p_msc->cbw.total_bytes - p_msc->xferred_len;
  p_msc->stage = MSC_STAGE_STATUS_SENT;
  memcpy(_mscd_epbuf.buf, &p_msc->csw, sizeof(msc_csw_t)); //-V1086
  return usbd_edpt_xfer(rhport, p_msc->ep_in , _mscd_epbuf.buf, sizeof(msc_csw_t), false);
}

TU_ATTR_ALWAYS_INLINE static inline bool prepare_cbw(mscd_interface_t* p_msc) {
  uint8_t rhport = p_msc->rhport;
  p_msc->stage = MSC_STAGE_CMD;
  // Whole packets holding a CBW (one packet, or 32 bytes of 8- or 16-byte ones): a controller that cuts a packet to the
  // transfer would report a longer CBW as 31 bytes, which then passes the CBW check in mscd_xfer_cb()
  return usbd_edpt_xfer(rhport, p_msc->ep_out, _mscd_epbuf.buf, tu_max16(p_msc->ep_out_mps, 32), false);
}

// default sense NOT READY, MEDIUM NOT PRESENT, unless the callback already set one
TU_ATTR_ALWAYS_INLINE static inline void set_sense_medium_not_present(uint8_t lun) {
  if (_mscd_itf.sense_key == 0) {
    (void) tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, SCSI_ASC_MEDIUM_NOT_PRESENT, SCSI_ASCQ_MEDIUM_NOT_PRESENT);
  }
}

// Fails the command. `bus_bytes` is how much of the Data Stage has crossed the bus, which can be more than the
// xferred_len that the residue reports: data received from the host but not processed
static void fail_scsi_op_after(mscd_interface_t* p_msc, uint8_t status, uint32_t bus_bytes) {
  msc_cbw_t const * p_cbw = &p_msc->cbw;
  msc_csw_t       * p_csw = &p_msc->csw;
  uint8_t rhport = p_msc->rhport;

  p_csw->status       = status;
  p_csw->data_residue = p_msc->cbw.total_bytes - p_msc->xferred_len;
  p_msc->stage        = MSC_STAGE_STATUS;

  // failed but sense key is not set: default to Illegal Request
  if (p_msc->sense_key == 0) {
    (void) tud_msc_set_sense(p_cbw->lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
  }

  // If there is data stage and not yet complete on the bus, stall it. Once the host has sent or received all of it,
  // the failed CSW alone reports the error (BOT 6.7.2 and 6.7.3, case Hi = Di / Ho = Do): a stall now would hit the
  // host's next CBW, which BOT 6.6.1 reserves for an invalid CBW
  if (p_cbw->total_bytes && bus_bytes < p_cbw->total_bytes) {
    if (is_data_in(p_cbw->dir)) {
      usbd_edpt_stall(rhport, p_msc->ep_in);
    } else {
      usbd_edpt_stall(rhport, p_msc->ep_out);
    }
  }
}

static void fail_scsi_op(mscd_interface_t* p_msc, uint8_t status) {
  fail_scsi_op_after(p_msc, status, p_msc->xferred_len);
}

TU_ATTR_ALWAYS_INLINE static inline uint32_t rdwr10_get_lba(uint8_t const command[]) {
  // use offsetof to avoid pointer to the odd/unaligned address
  const uint32_t lba = tu_unaligned_read32(command + offsetof(scsi_write10_t, lba));
  return tu_ntohl(lba); // lba is in Big Endian
}

TU_ATTR_ALWAYS_INLINE static inline uint16_t rdwr10_get_blockcount(msc_cbw_t const* cbw) {
  uint16_t const block_count = tu_unaligned_read16(cbw->command + offsetof(scsi_write10_t, block_count));
  return tu_ntohs(block_count);
}

// Single gate for READ10/WRITE10: on success the data stage only reaches the read10/write10 callbacks with an
// in-range lba and offset < LUN block size, both derived from the LUN rather than from host fields
static uint8_t rdwr10_validate_cmd(mscd_interface_t* p_msc) {
  msc_cbw_t const* cbw = &p_msc->cbw;
  uint16_t const block_count = rdwr10_get_blockcount(cbw);

  if (cbw->total_bytes == 0) {
    if (block_count > 0) {
      TU_LOG_DRV("  SCSI case 2 (Hn < Di) or case 3 (Hn < Do) \r\n");
      return MSC_CSW_STATUS_PHASE_ERROR;
    }
    return MSC_CSW_STATUS_PASSED; // no data transfer, only exist in complaint test suite
  }

  if (SCSI_CMD_READ_10 == cbw->command[0] && !is_data_in(cbw->dir)) {
    TU_LOG_DRV("  SCSI case 10 (Ho <> Di)\r\n");
    return MSC_CSW_STATUS_PHASE_ERROR;
  }
  if (SCSI_CMD_WRITE_10 == cbw->command[0] && is_data_in(cbw->dir)) {
    TU_LOG_DRV("  SCSI case 8 (Hi <> Do)\r\n");
    return MSC_CSW_STATUS_PHASE_ERROR;
  }
  if (block_count == 0) {
    TU_LOG_DRV("  SCSI case 4 Hi > Dn (READ10) or case 9 Ho > Dn (WRITE10) \r\n");
    return MSC_CSW_STATUS_FAILED;
  }

  uint32_t lun_block_count = 0;
  uint16_t lun_block_size  = 0;
  tud_msc_capacity_cb(cbw->lun, &lun_block_count, &lun_block_size);

  if (lun_block_count == 0 || lun_block_size == 0) {
    TU_LOG_DRV("  LUN not ready\r\n");
    set_sense_medium_not_present(cbw->lun);
    return MSC_CSW_STATUS_FAILED;
  }

  uint32_t const lba = rdwr10_get_lba(cbw->command);
  if (lba >= lun_block_count || block_count > lun_block_count - lba) {
    TU_LOG_DRV("  LBA out of range\r\n");
    (void) tud_msc_set_sense(cbw->lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
    return MSC_CSW_STATUS_FAILED;
  }

  uint32_t const lun_bytes = (uint32_t) block_count * lun_block_size;
  if (cbw->total_bytes > lun_bytes) {
    TU_LOG_DRV("  SCSI case 5 Hi > Di (READ10) or case 11 Ho > Do (WRITE10)\r\n");
    return MSC_CSW_STATUS_FAILED;
  }
  if (cbw->total_bytes < lun_bytes) {
    TU_LOG_DRV("  SCSI case 7 Hi < Di (READ10) or case 13 Ho < Do (WRITE10)\r\n");
    return MSC_CSW_STATUS_PHASE_ERROR;
  }

  p_msc->block_size = lun_block_size;
  return MSC_CSW_STATUS_PASSED;
}

static bool proc_stage_status(mscd_interface_t *p_msc) {
  uint8_t rhport = p_msc->rhport;
  msc_cbw_t const *p_cbw = &p_msc->cbw;

  // skip status if epin is currently stalled, will do it when received Clear Stall request
  if (!usbd_edpt_stalled(rhport, p_msc->ep_in)) {
    bool short_in = (p_cbw->total_bytes > p_msc->xferred_len) && is_data_in(p_cbw->dir);
  #if CFG_TUD_MSC_PAD_SHORT_REPLY
    short_in = short_in && !p_msc->data_padded;
  #endif
    if (short_in) {
      // 6.7 The 13 Cases: case 5 (Hi > Di): STALL before status
      // TU_LOG_DRV("  SCSI case 5 (Hi > Di): %lu > %lu\r\n", p_cbw->total_bytes, p_msc->xferred_len);
      usbd_edpt_stall(rhport, p_msc->ep_in);
    } else {
      TU_ASSERT(send_csw(p_msc));
    }
  }

  #if TU_CHECK_MCU(OPT_MCU_CXD56)
  // WORKAROUND: cxd56 has its own nuttx usb stack which does not forward Set/ClearFeature(Endpoint) to DCD.
  // There is no way for us to know when EP is un-stall, therefore we will unconditionally un-stall here and
  // hope everything will work
  if (usbd_edpt_stalled(rhport, p_msc->ep_in)) {
    usbd_edpt_clear_stall(rhport, p_msc->ep_in);
    send_csw(p_msc);
  }
  #endif
  return true;
}

//--------------------------------------------------------------------+
// Weak stubs: invoked if no strong implementation is available
//--------------------------------------------------------------------+
TU_ATTR_WEAK void tud_msc_read10_complete_cb(uint8_t lun) {
  (void) lun;
}

TU_ATTR_WEAK void tud_msc_write10_complete_cb(uint8_t lun) {
  (void) lun;
}

TU_ATTR_WEAK void tud_msc_scsi_complete_cb(uint8_t lun, uint8_t const scsi_cmd[16]) {
  (void) lun;
  (void) scsi_cmd;
}

TU_ATTR_WEAK uint8_t tud_msc_get_maxlun_cb(void) {
  return 1;
}

TU_ATTR_WEAK bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject) {
  (void) lun;
  (void) power_condition;
  (void) start;
  (void) load_eject;
  return true;
}

TU_ATTR_WEAK bool tud_msc_prevent_allow_medium_removal_cb(uint8_t lun, uint8_t prohibit_removal, uint8_t control) {
  (void) lun;
  (void) prohibit_removal;
  (void) control;
  return true;
}

TU_ATTR_WEAK int32_t tud_msc_request_sense_cb(uint8_t lun, void* buffer, uint16_t bufsize) {
  (void) lun;
  (void) buffer;
  (void) bufsize;
  return sizeof(scsi_sense_fixed_resp_t);
}

TU_ATTR_WEAK bool tud_msc_is_writable_cb(uint8_t lun) {
  (void) lun;
  return true;
}

//--------------------------------------------------------------------+
// Debug
//--------------------------------------------------------------------+
#if CFG_TUSB_DEBUG >= CFG_TUD_MSC_LOG_LEVEL

TU_ATTR_UNUSED tu_static tu_lookup_entry_t const _msc_scsi_cmd_lookup[] = {
  { .key = SCSI_CMD_TEST_UNIT_READY              , .data = "Test Unit Ready" },
  { .key = SCSI_CMD_INQUIRY                      , .data = "Inquiry" },
  { .key = SCSI_CMD_MODE_SELECT_6                , .data = "Mode_Select 6" },
  { .key = SCSI_CMD_MODE_SENSE_6                 , .data = "Mode_Sense 6" },
  { .key = SCSI_CMD_START_STOP_UNIT              , .data = "Start Stop Unit" },
  { .key = SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL , .data = "Prevent/Allow Medium Removal" },
  { .key = SCSI_CMD_READ_CAPACITY_10             , .data = "Read Capacity10" },
  { .key = SCSI_CMD_REQUEST_SENSE                , .data = "Request Sense" },
  { .key = SCSI_CMD_READ_FORMAT_CAPACITY         , .data = "Read Format Capacity" },
  { .key = SCSI_CMD_READ_10                      , .data = "Read10" },
  { .key = SCSI_CMD_WRITE_10                     , .data = "Write10" }
};

TU_ATTR_UNUSED tu_static tu_lookup_table_t const _msc_scsi_cmd_table = {
  .count = TU_ARRAY_SIZE(_msc_scsi_cmd_lookup),
  .items = _msc_scsi_cmd_lookup
};

#endif

//--------------------------------------------------------------------+
// APPLICATION API
//--------------------------------------------------------------------+
bool tud_msc_set_sense(uint8_t lun, uint8_t sense_key, uint8_t add_sense_code, uint8_t add_sense_qualifier) {
  (void) lun;
  _mscd_itf.sense_key           = sense_key;
  _mscd_itf.add_sense_code      = add_sense_code;
  _mscd_itf.add_sense_qualifier = add_sense_qualifier;
  return true;
}

static void proc_async_io_done(void *bytes_io) {
  mscd_interface_t *p_msc = &_mscd_itf;
  TU_VERIFY(p_msc->pending_io, );
  const int32_t nbytes = (int32_t) (intptr_t) bytes_io;
  const uint8_t cmd = p_msc->cbw.command[0];

  p_msc->pending_io = false;
  if (p_msc->stage == MSC_STAGE_CMD) {
    // I/O abandoned by a reset: discard it. The buffer is free now, receive the next CBW unless Bulk-Out is still
    // stalled (its clear-halt arms it) or not open yet after a bus reset (mscd_open() arms it)
    if ((p_msc->ep_out != 0) && usbd_edpt_ready(p_msc->rhport, p_msc->ep_out)) {
      TU_ASSERT(prepare_cbw(p_msc), );
    }
    return;
  }

  switch (cmd) {
    case SCSI_CMD_READ_10:
      proc_read_io_data(p_msc, nbytes);
      break;

    case SCSI_CMD_WRITE_10:
      // bytes_io is the number consumed: fewer than handed to write10_cb() leaves the rest pending for a retry
      proc_write_io_data(p_msc, p_msc->write_len, nbytes);
      break;

    default: break; // nothing to do
  }

  // send status if stage is transitioned to STATUS
  if (p_msc->stage == MSC_STAGE_STATUS) {
    proc_stage_status(p_msc);
  }
}

bool tud_msc_async_io_done(int32_t bytes_io, bool in_isr) {
  // Precheck to avoid queueing multiple RW done callback
  TU_VERIFY(_mscd_itf.pending_io);
  if (bytes_io == 0) {
    bytes_io = TUD_MSC_RET_ERROR; // 0 is treated as error, no reason to call this with BUSY here
  }
  usbd_defer_func(proc_async_io_done, (void *) (intptr_t) bytes_io, in_isr);
  return true;
}

//--------------------------------------------------------------------+
// USBD Driver API
//--------------------------------------------------------------------+
void mscd_init(void) {
  TU_LOG_INT(CFG_TUD_MSC_LOG_LEVEL, sizeof(mscd_interface_t));
  tu_memclr(&_mscd_itf, sizeof(mscd_interface_t));
}

bool mscd_deinit(void) {
  return true; // nothing to do
}

void mscd_reset(uint8_t rhport) {
  (void) rhport;
  // A bus reset abandons a pending async I/O like a Bulk-Only Mass Storage Reset does (proc_bot_reset): the clear
  // leaves pending_io set, so its completion is still accepted and discarded
  tu_memclr(&_mscd_itf, ITF_MEM_RESET_SIZE);
}

uint16_t mscd_open(uint8_t rhport, tusb_desc_interface_t const * itf_desc, uint16_t max_len) {
  // only support SCSI's BOT protocol
  TU_VERIFY(TUSB_CLASS_MSC    == itf_desc->bInterfaceClass &&
            MSC_SUBCLASS_SCSI == itf_desc->bInterfaceSubClass &&
            MSC_PROTOCOL_BOT  == itf_desc->bInterfaceProtocol, 0);
  const uint8_t *desc_end = (const uint8_t *) itf_desc + max_len;
  const tusb_desc_endpoint_t *desc_epout;
  const tusb_desc_endpoint_t *desc_epin;
  const uint8_t *p_desc =
    tu_desc_edpt_pair_parse(tu_desc_next(itf_desc), desc_end, 2, TUSB_XFER_BULK, &desc_epout, &desc_epin);
  TU_VERIFY(p_desc, 0); // the parser asserted
  const uint16_t drv_len = (uint16_t)(p_desc - (const uint8_t *)itf_desc);

  // A full READ10 chunk must end on a packet boundary of the Bulk-In endpoint this configuration opens: one ending in a
  // short packet ends the Data Stage (mscd_xfer()). The buffer must also be whole Bulk-Out packets: the CBW is armed as
  // one, and a whole-packet controller (e.g. dwc2 DMA) stores a longer last packet in full. A failure fails the open, so
  // SET_CONFIGURATION stalls; checked before the endpoints are opened, so it leaves nothing opened, like the checks above
  uint16_t const ep_in_mps  = tu_edpt_packet_size(desc_epin);
  uint16_t const ep_out_mps = tu_edpt_packet_size(desc_epout);
  TU_ASSERT(ep_in_mps > 0 && (CFG_TUD_MSC_EP_BUFSIZE % ep_in_mps) == 0, 0);
  TU_ASSERT(TUD_VALIDATE_BASIC(ep_out_mps > 0 && (CFG_TUD_MSC_EP_BUFSIZE % ep_out_mps) == 0), 0);

  mscd_interface_t * p_msc = &_mscd_itf;
  p_msc->itf_num = itf_desc->bInterfaceNumber;
  p_msc->rhport = rhport;

  TU_ASSERT(usbd_edpt_open(rhport, desc_epout), 0);
  p_msc->ep_out = desc_epout->bEndpointAddress;
  TU_ASSERT(usbd_edpt_open(rhport, desc_epin), 0);
  p_msc->ep_in = desc_epin->bEndpointAddress;
  p_msc->ep_in_mps = ep_in_mps;
  p_msc->ep_out_mps = ep_out_mps;

  // Prepare for Command Block Wrapper, unless an async I/O abandoned by a bus reset still owns the buffer: its
  // completion arms it
  if (!p_msc->pending_io) {
    TU_ASSERT(prepare_cbw(p_msc), drv_len);
  }

  return drv_len;
}

static void proc_bot_reset(mscd_interface_t* p_msc) {
  uint8_t const rhport = p_msc->rhport;

  // Drop only a transfer the abandoned command left armed: a Data Stage chunk or a CSW on Bulk-In, or a Data-Out
  // receive on Bulk-Out. Reset Recovery's clear-halts (BOT 5.3.4) keep the transfer of an endpoint that isn't stalled,
  // so stale data would reach the host's next IN. Where the DCD has no dcd_edpt_abort_xfer(), the abort is a stall and
  // clear-stall, which also resets the data toggle. An idle endpoint, and the CBW receive armed on Bulk-Out between
  // commands (the only transfer armed in the CMD stage), are left alone: BOT 3.1 preserves the data toggles and the
  // reset readies the device for that next CBW. A stalled endpoint dropped its transfer when it stalled, and keeps the
  // stall (BOT 3.1).
  if (usbd_edpt_busy(rhport, p_msc->ep_in) && !usbd_edpt_stalled(rhport, p_msc->ep_in)) {
    usbd_edpt_abort(rhport, p_msc->ep_in);
  }
  bool const out_stalled = usbd_edpt_stalled(rhport, p_msc->ep_out);
  bool const out_armed   = !out_stalled && usbd_edpt_busy(rhport, p_msc->ep_out);
  bool const cbw_armed   = out_armed && (p_msc->stage == MSC_STAGE_CMD);
  if (out_armed && !cbw_armed) {
    usbd_edpt_abort(rhport, p_msc->ep_out);
  }

  // An async READ10/WRITE10 still pending is abandoned: pending_io stays set in the CMD stage, where no command
  // has I/O of its own, so proc_async_io_done() discards its completion whenever it comes. The I/O still owns the
  // buffer, so the next CBW is received only after that completion. A completion deferred ahead of the reset ran
  // before it, and its transfer is dropped by the abort above.
  p_msc->stage       = MSC_STAGE_CMD;
  p_msc->total_len   = 0;
  p_msc->xferred_len = 0;
  p_msc->sense_key           = 0;
  p_msc->add_sense_code      = 0;
  p_msc->add_sense_qualifier = 0;

  // Receive the next CBW, unless it is still armed, Bulk-Out is stalled (its clear-halt arms it) or an abandoned async
  // I/O owns the buffer
  if (!out_stalled && !cbw_armed && !p_msc->pending_io) {
    TU_ASSERT(prepare_cbw(p_msc), );
  }
}

// Invoked when a control transfer occurred on an interface of this class
// Driver response accordingly to the request and the transfer stage (setup/data/ack)
// return false to stall control endpoint (e.g unsupported request)
bool mscd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const * request) {
  if (stage != CONTROL_STAGE_SETUP) {
    return true; // nothing to do with DATA & ACK stage
  }

  mscd_interface_t* p_msc = &_mscd_itf;

  // Clear Endpoint Feature (stall) for recovery
  if ( TUSB_REQ_TYPE_STANDARD     == request->bmRequestType_bit.type      &&
       TUSB_REQ_RCPT_ENDPOINT     == request->bmRequestType_bit.recipient &&
       TUSB_REQ_CLEAR_FEATURE     == request->bRequest                    &&
       TUSB_REQ_FEATURE_EDPT_HALT == request->wValue ) {
    uint8_t const ep_addr = tu_u16_low(request->wIndex);

    if (p_msc->stage == MSC_STAGE_NEED_RESET) {
      // reset recovery is required to recover from this stage
      // Clear Stall request cannot resolve this -> continue to stall endpoint
      usbd_edpt_stall(rhport, ep_addr);
    } else {
      if (ep_addr == p_msc->ep_in) {
        if (p_msc->stage == MSC_STAGE_STATUS) {
          // resume sending SCSI status if we are in this stage previously before stalled
          TU_ASSERT(send_csw(p_msc));
        }
      } else if (ep_addr == p_msc->ep_out) {
        if (p_msc->stage == MSC_STAGE_CMD) {
          // part of reset recovery (probably due to invalid CBW) -> prepare for new command
          // Note: skip if already queued previously, or if an async I/O abandoned by the reset still owns the buffer
          if (!p_msc->pending_io && usbd_edpt_ready(rhport, p_msc->ep_out)) {
            TU_ASSERT(prepare_cbw(p_msc));
          }
        }
      } else {
        // nothing to do
      }
    }

    return true;
  }

  // From this point only handle class request only
  TU_VERIFY(request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS);

  switch ( request->bRequest ) {
    case MSC_REQ_RESET:
      TU_LOG_DRV("  MSC BOT Reset\r\n");
      TU_VERIFY(request->wValue == 0 && request->wLength == 0);
      proc_bot_reset(p_msc); // driver state reset
      tud_control_status(rhport, request);
    break;

    case MSC_REQ_GET_MAX_LUN: {
      TU_LOG_DRV("  MSC Get Max Lun\r\n");
      TU_VERIFY(request->wValue == 0 && request->wLength == 1);
      // device-to-host (BOT 3.2): an OUT data stage would write host data into maxlun after this returns
      TU_VERIFY(request->bmRequestType_bit.direction == TUSB_DIR_IN);

      uint8_t maxlun = tud_msc_get_maxlun_cb();
      TU_VERIFY(maxlun != 0);
      maxlun--; // MAX LUN is minus 1 by specs
      tud_control_xfer(rhport, request, &maxlun, 1);
      break;
    }

    default: return false; // stall unsupported request
  }

  return true;
}

static bool mscd_xfer(uint8_t rhport, uint8_t ep_addr, uint32_t xferred_bytes) {
  mscd_interface_t* p_msc = &_mscd_itf;
  msc_cbw_t * p_cbw = &p_msc->cbw;
  msc_csw_t * p_csw = &p_msc->csw;

  switch (p_msc->stage) {
    case MSC_STAGE_CMD: {
      //------------- new CBW received -------------//
      // Complete IN while waiting for CMD is usually Status of previous SCSI op, ignore it
      if (ep_addr != p_msc->ep_out) {
        return true;
      }

      const uint32_t signature = tu_le32toh(tu_unaligned_read32(_mscd_epbuf.buf));

      if (!(xferred_bytes == sizeof(msc_cbw_t) && signature == MSC_CBW_SIGNATURE)) {
        // BOT 6.6.1 If CBW is not valid stall both endpoints until reset recovery
        TU_LOG_DRV("  SCSI CBW is not valid\r\n");
        p_msc->stage = MSC_STAGE_NEED_RESET;
        usbd_edpt_stall(rhport, p_msc->ep_in);
        usbd_edpt_stall(rhport, p_msc->ep_out);
        return false;
      }

      memcpy(p_cbw, _mscd_epbuf.buf, sizeof(msc_cbw_t));

      TU_LOG_DRV("  SCSI Command [Lun%u]: %s\r\n", p_cbw->lun, tu_lookup_find(&_msc_scsi_cmd_table, p_cbw->command[0]));
      // TU_LOG_MEM(CFG_TUD_MSC_LOG_LEVEL, p_cbw, xferred_bytes, 2);

      p_csw->signature    = MSC_CSW_SIGNATURE;
      p_csw->tag          = p_cbw->tag;
      p_csw->data_residue = 0;
      p_csw->status       = MSC_CSW_STATUS_PASSED;

      /*------------- Parse command and prepare DATA -------------*/
      p_msc->stage = MSC_STAGE_DATA;
      p_msc->total_len = p_cbw->total_bytes;
      p_msc->xferred_len = 0;
#if CFG_TUD_MSC_PAD_SHORT_REPLY
      p_msc->data_padded = false;
#endif

      // Read10 or Write10
      if ((SCSI_CMD_READ_10 == p_cbw->command[0]) || (SCSI_CMD_WRITE_10 == p_cbw->command[0])) {
        uint8_t const status = rdwr10_validate_cmd(p_msc);

        if (status != MSC_CSW_STATUS_PASSED) {
          fail_scsi_op(p_msc, status);
        } else if (p_cbw->total_bytes > 0) {
          if (SCSI_CMD_READ_10 == p_cbw->command[0]) {
            proc_read10_cmd(p_msc);
          } else {
            proc_write10_cmd(p_msc);
          }
        } else {
          // no data transfer, only exist in complaint test suite
          p_msc->stage = MSC_STAGE_STATUS;
        }
      } else {
        // For other SCSI commands
        // 1. OUT : queue transfer (invoke app callback after done)
        // 2. IN & Zero: Process if is built-in, else Invoke app callback. Skip DATA if zero length
        if ((p_cbw->total_bytes > 0) && !is_data_in(p_cbw->dir)) {
          if (p_cbw->total_bytes > CFG_TUD_MSC_EP_BUFSIZE) {
            TU_LOG_DRV("  SCSI reject non READ10/WRITE10 with large data\r\n");
            fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
          } else {
            // Didn't check for case 9 (Ho > Dn), which requires examining scsi command first
            // but it is OK to just receive data then responded with failed status
            TU_ASSERT(usbd_edpt_xfer(rhport, p_msc->ep_out, _mscd_epbuf.buf, (uint16_t) p_msc->total_len, false));
          }
        } else {
          // First process if it is a built-in commands
          int32_t resplen = proc_builtin_scsi(p_cbw->lun, p_cbw->command, _mscd_epbuf.buf, CFG_TUD_MSC_EP_BUFSIZE);

          // Invoke user callback if not built-in
          if ((resplen < 0) && (p_msc->sense_key == 0)) {
            resplen = tud_msc_scsi_cb(p_cbw->lun, p_cbw->command, _mscd_epbuf.buf,
                                      (uint16_t) tu_min32(p_msc->total_len, CFG_TUD_MSC_EP_BUFSIZE));
          }

          if (resplen < 0) {
            // unsupported command
            TU_LOG_DRV("  SCSI unsupported or failed command\r\n");
            fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
          } else if (resplen == 0) {
            if (p_cbw->total_bytes > 0) {
              // 6.7 The 13 Cases: case 4 (Hi > Dn)
              // TU_LOG_DRV("  SCSI case 4 (Hi > Dn): %lu\r\n", p_cbw->total_bytes);
              fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
            } else {
              // case 1 Hn = Dn: all good
              p_msc->stage = MSC_STAGE_STATUS;
            }
          } else {
            if (p_cbw->total_bytes == 0) {
              // 6.7 The 13 Cases: case 2 (Hn < Di)
              // TU_LOG_DRV("  SCSI case 2 (Hn < Di): %lu\r\n", p_cbw->total_bytes);
              fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
            } else {
              // cannot return more than host expect
              p_msc->total_len = tu_min32((uint32_t)resplen, p_cbw->total_bytes);
              uint16_t xfer_len = (uint16_t) p_msc->total_len;

            #if CFG_TUD_MSC_PAD_SHORT_REPLY
              if ((p_cbw->total_bytes > p_msc->total_len) && (p_cbw->total_bytes <= CFG_TUD_MSC_EP_BUFSIZE)) {
                // 6.7.2 case 5 (Hi > Di): fill data up to the host's length instead of a STALL after the reply
                // (CFG_TUD_MSC_PAD_SHORT_REPLY). The residue still counts only the reply.
                tu_memclr(_mscd_epbuf.buf + p_msc->total_len, p_cbw->total_bytes - p_msc->total_len);
                xfer_len = (uint16_t) p_cbw->total_bytes;
                p_msc->data_padded = true;
              }
            #endif
              TU_ASSERT(usbd_edpt_xfer(rhport, p_msc->ep_in, _mscd_epbuf.buf, xfer_len, false));
            }
          }
        }
      }
      break;
    }

    case MSC_STAGE_DATA:
      TU_LOG_DRV("  SCSI Data [Lun%u]\r\n", p_cbw->lun);
      // sanity check to avoid buffer overflow
      TU_ASSERT(xferred_bytes <= CFG_TUD_MSC_EP_BUFSIZE);
      // TU_LOG_MEM(CFG_TUD_MSC_LOG_LEVEL, _mscd_epbuf.buf, xferred_bytes, 2);

      if (SCSI_CMD_READ_10 == p_cbw->command[0]) {
        p_msc->xferred_len += xferred_bytes;

      #if CFG_TUD_MSC_PAD_SHORT_REPLY
        if (p_msc->data_padded) {
          // Fill data after a partial chunk: xferred_len counts the bytes on the wire until the host's length is sent
          if (p_msc->xferred_len < p_cbw->total_bytes) {
            uint16_t const chunk = (uint16_t) tu_min32(CFG_TUD_MSC_EP_BUFSIZE, p_cbw->total_bytes - p_msc->xferred_len);
            tu_memclr(_mscd_epbuf.buf, chunk);
            TU_ASSERT(usbd_edpt_xfer(rhport, p_msc->ep_in, _mscd_epbuf.buf, chunk, false));
          } else {
            p_msc->xferred_len = p_msc->total_len; // the residue counts only the data read
            p_msc->stage       = MSC_STAGE_STATUS;
          }
        } else
      #endif
        if ( p_msc->xferred_len >= p_msc->total_len ) {
          // Data Stage is complete
          p_msc->stage = MSC_STAGE_STATUS;
        } else if (0 != (xferred_bytes % p_msc->ep_in_mps)) {
          // read10_cb returned a partial chunk ending in a short packet, which ends the Data Stage for the host: more
          // data would answer its CSW read. Finish as case 5 (Hi > Di): STALL Bulk-In, then CSW with the residue.
          TU_LOG_DRV("  READ10 short packet ends Data Stage\r\n");
          p_msc->stage = MSC_STAGE_STATUS;
        } else {
          proc_read10_cmd(p_msc);
        }
      } else if (SCSI_CMD_WRITE_10 == p_cbw->command[0]) {
        proc_write10_host_data(p_msc, xferred_bytes);
      } else {
        if (!is_data_in(p_cbw->dir)) {
          // a whole-packet controller may take a longer last packet: bytes past the host's length are not data
          xferred_bytes = tu_min32(xferred_bytes, p_msc->total_len - p_msc->xferred_len);
        }
        p_msc->xferred_len += xferred_bytes;

        // OUT transfer, invoke callback if needed
        if ( !is_data_in(p_cbw->dir) ) {
          int32_t cb_result = tud_msc_scsi_cb(p_cbw->lun, p_cbw->command, _mscd_epbuf.buf, (uint16_t) p_msc->total_len);

          if ( cb_result < 0 ) {
            // unsupported command
            TU_LOG_DRV("  SCSI unsupported command\r\n");
            fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
          }else {
            // TODO haven't implement this scenario any further yet
          }
        }

        if ( p_msc->xferred_len >= p_msc->total_len ) {
          // Data Stage is complete
        #if CFG_TUD_MSC_PAD_SHORT_REPLY
          p_msc->xferred_len = p_msc->total_len; // fill data after a padded reply is not relevant data for the residue
        #endif
          p_msc->stage = MSC_STAGE_STATUS;
        } else {
          // This scenario with command that take more than one transfer is already rejected at Command stage
          TU_BREAKPOINT();
        }
      }
    break;

    case MSC_STAGE_STATUS:
      // processed immediately after this switch, supposedly to be empty
    break;

    case MSC_STAGE_STATUS_SENT:
      // Status phase is complete
      if ((ep_addr == p_msc->ep_in) && (xferred_bytes == sizeof(msc_csw_t))) {
        TU_LOG_DRV("  SCSI Status [Lun%u] = %u\r\n", p_cbw->lun, p_csw->status);
        // TU_LOG_MEM(CFG_TUD_MSC_LOG_LEVEL, p_csw, xferred_bytes, 2);

        // Invoke complete callback if defined
        // Note: There is racing issue with samd51 + qspi flash testing with arduino
        // if complete_cb() is invoked after queuing the status.
        switch (p_cbw->command[0]) {
          case SCSI_CMD_READ_10:
            tud_msc_read10_complete_cb(p_cbw->lun);
            break;

          case SCSI_CMD_WRITE_10:
            tud_msc_write10_complete_cb(p_cbw->lun);
            break;

          default:
            tud_msc_scsi_complete_cb(p_cbw->lun, p_cbw->command);
            break;
        }

        if (!usbd_edpt_stalled(rhport, p_msc->ep_out)) {
          TU_ASSERT(prepare_cbw(p_msc));
        } else {
          p_msc->stage = MSC_STAGE_CMD;
        }
      } else {
        // Any xfer ended here is considered unknown error, ignore it
        TU_LOG1("  Warning expect SCSI Status but received unknown data\r\n");
      }
      break;

    default: break; // nothing to do
  }

  if (p_msc->stage == MSC_STAGE_STATUS) {
    TU_ASSERT(proc_stage_status(p_msc));
  }

  return true;
}

bool mscd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t event, uint32_t xferred_bytes) {
  (void) event;
  TU_SYSVIEW_CALL(CFG_TUSB_SYSVIEW_LEVEL_CLASS, TU_SV_ID_MSC_XFER);
  bool const ret = mscd_xfer(rhport, ep_addr, xferred_bytes);
  TU_SYSVIEW_RET(CFG_TUSB_SYSVIEW_LEVEL_CLASS, TU_SV_ID_MSC_XFER);
  return ret;
}

/*------------------------------------------------------------------*/
/* SCSI Command Process
 *------------------------------------------------------------------*/

// return response's length (copied to buffer). Negative if it is not an built-in command or indicate Failed status (CSW)
// In case of a failed status, sense key must be set for reason of failure
static int32_t proc_builtin_scsi(uint8_t lun, uint8_t const scsi_cmd[16], uint8_t* buffer, uint32_t bufsize) {
  (void)bufsize; // TODO refractor later
  int32_t resplen;

  mscd_interface_t* p_msc = &_mscd_itf;

  switch (scsi_cmd[0]) {
    case SCSI_CMD_TEST_UNIT_READY:
      resplen = 0;
      if (!tud_msc_test_unit_ready_cb(lun)) {
        // Failed status response
        resplen = -1;

        // set default sense if not set by callback
        set_sense_medium_not_present(lun);
      }
      break;

    case SCSI_CMD_START_STOP_UNIT: {
      resplen = 0;
      scsi_start_stop_unit_t const* start_stop = (scsi_start_stop_unit_t const*)scsi_cmd;
      if (!tud_msc_start_stop_cb(lun, start_stop->power_condition, start_stop->start, start_stop->load_eject)) {
        // Failed status response
        resplen = -1;

        // set default sense if not set by callback
        set_sense_medium_not_present(lun);
      }
      break;
    }

    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL: {
      resplen = 0;
      scsi_prevent_allow_medium_removal_t const* prevent_allow = (scsi_prevent_allow_medium_removal_t const*)scsi_cmd;
      if (!tud_msc_prevent_allow_medium_removal_cb(lun, prevent_allow->prohibit_removal, prevent_allow->control)) {
        // Failed status response
        resplen = -1;

        // set default sense if not set by callback
        set_sense_medium_not_present(lun);
      }
      break;
    }

    case SCSI_CMD_READ_CAPACITY_10: {
      uint32_t block_count;
      uint32_t block_size;
      uint16_t block_size_u16;

      tud_msc_capacity_cb(lun, &block_count, &block_size_u16);
      block_size = (uint32_t)block_size_u16;

      // Invalid block size/count from callback, possibly unit is not ready
      // stall this request, set sense key to NOT READY
      if (block_count == 0 || block_size == 0) {
        resplen = -1;

        // set default sense if not set by callback
        set_sense_medium_not_present(lun);
      } else {
        scsi_read_capacity10_resp_t read_capa10;

        read_capa10.last_lba = tu_htonl(block_count-1);
        read_capa10.block_size = tu_htonl(block_size);

        resplen = sizeof(read_capa10);
        TU_VERIFY(0 == tu_memcpy_s(buffer, bufsize, &read_capa10, (size_t) resplen));
      }
      break;
    }

    case SCSI_CMD_READ_FORMAT_CAPACITY: {
      scsi_read_format_capacity_data_t read_fmt_capa = {
        .list_length = 8,
        .block_num = 0,
        .descriptor_type = 2, // formatted media
        .block_size_u16 = 0
      };

      uint32_t block_count;
      uint16_t block_size;

      tud_msc_capacity_cb(lun, &block_count, &block_size);

      // Invalid block size/count from callback, possibly unit is not ready
      // stall this request, set sense key to NOT READY
      if (block_count == 0 || block_size == 0) {
        resplen = -1;

        // set default sense if not set by callback
        set_sense_medium_not_present(lun);
      } else {
        read_fmt_capa.block_num = tu_htonl(block_count);
        read_fmt_capa.block_size_u16 = tu_htons(block_size);

        resplen = sizeof(read_fmt_capa);
        TU_VERIFY(0 == tu_memcpy_s(buffer, bufsize, &read_fmt_capa, (size_t) resplen));
      }
      break;
    }

    case SCSI_CMD_INQUIRY: {
      scsi_inquiry_resp_t *inquiry_rsp = (scsi_inquiry_resp_t *) buffer;
      tu_memclr(inquiry_rsp, sizeof(scsi_inquiry_resp_t));
      inquiry_rsp->is_removable = 1;
      inquiry_rsp->version = 2;
      inquiry_rsp->response_data_format = 2;
      inquiry_rsp->additional_length = sizeof(scsi_inquiry_resp_t) - 5;

      resplen = (int32_t) tud_msc_inquiry2_cb(lun, inquiry_rsp, bufsize);
      if (resplen == 0) {
        // stub callback with no response, use v1 callback
        tud_msc_inquiry_cb(lun, inquiry_rsp->vendor_id, inquiry_rsp->product_id, inquiry_rsp->product_rev);
        resplen = sizeof(scsi_inquiry_resp_t);
      }
      break;
    }

    case SCSI_CMD_MODE_SENSE_6: {
      scsi_mode_sense6_resp_t mode_resp = {
        .data_len = 3,
        .medium_type = 0,
        .write_protected = false,
        .reserved = 0,
        .block_descriptor_len = 0 // no block descriptor are included
      };

      bool writable = tud_msc_is_writable_cb(lun);

      mode_resp.write_protected = !writable;

      resplen = sizeof(mode_resp);
      TU_VERIFY(0 == tu_memcpy_s(buffer, bufsize, &mode_resp, (size_t) resplen));
      break;
    }

    case SCSI_CMD_REQUEST_SENSE: {
      scsi_sense_fixed_resp_t sense_rsp = {
        .response_code = 0x70, // current, fixed format
        .valid = 1
      };

      sense_rsp.add_sense_len = sizeof(scsi_sense_fixed_resp_t) - 8;
      sense_rsp.sense_key = (uint8_t)(p_msc->sense_key & 0x0F);
      sense_rsp.add_sense_code = p_msc->add_sense_code;
      sense_rsp.add_sense_qualifier = p_msc->add_sense_qualifier;

      resplen = sizeof(sense_rsp);
      TU_VERIFY(0 == tu_memcpy_s(buffer, bufsize, &sense_rsp, (size_t) resplen));

      // request sense callback could overwrite the sense data
      resplen = tud_msc_request_sense_cb(lun, buffer, (uint16_t)bufsize);

      // Clear sense data after copy
      (void) tud_msc_set_sense(lun, 0, 0, 0);
      break;
    }

    default: resplen = -1;
      break;
  }

  return resplen;
}

// Retry a READ10/WRITE10 chunk the application answered with TUD_MSC_RET_BUSY or, for WRITE10, consumed only in part.
// A reset processed meanwhile ended the Data Stage: the retry is then dropped, where a faked transfer completion would
// have been taken for the next CBW.
static void proc_io_retry(void* param) {
  (void) param;
  mscd_interface_t* p_msc = &_mscd_itf;
  TU_VERIFY(p_msc->stage == MSC_STAGE_DATA, );

  if (SCSI_CMD_READ_10 == p_msc->cbw.command[0]) {
    proc_read10_cmd(p_msc);
  } else {
    proc_write10_host_data(p_msc, p_msc->write_len);
  }

  if (p_msc->stage == MSC_STAGE_STATUS) {
    proc_stage_status(p_msc);
  }
}

static void proc_read10_cmd(mscd_interface_t* p_msc) {
  msc_cbw_t const* p_cbw = &p_msc->cbw;
  uint16_t const block_sz = p_msc->block_size; // validated non-zero by rdwr10_validate_cmd()
  TU_VERIFY(block_sz != 0, );
  // Adjust lba & offset with transferred bytes
  uint32_t const lba = rdwr10_get_lba(p_cbw->command) + (p_msc->xferred_len / block_sz);
  uint32_t const offset = p_msc->xferred_len % block_sz;

  // remaining bytes capped at class buffer
  int32_t nbytes = (int32_t)tu_min32(CFG_TUD_MSC_EP_BUFSIZE, p_cbw->total_bytes - p_msc->xferred_len);

  p_msc->pending_io = true;
  nbytes = tud_msc_read10_cb(p_cbw->lun, lba, offset, _mscd_epbuf.buf, (uint32_t)nbytes);
  if (nbytes != TUD_MSC_RET_ASYNC) {
    p_msc->pending_io = false;
    proc_read_io_data(p_msc, nbytes);
  }
}

static void proc_read_io_data(mscd_interface_t* p_msc, int32_t nbytes) {
  const uint8_t rhport = p_msc->rhport;
  uint16_t const chunk = (uint16_t) tu_min32(CFG_TUD_MSC_EP_BUFSIZE, p_msc->cbw.total_bytes - p_msc->xferred_len);
  if (nbytes > (int32_t) chunk) {
    TU_LOG_DRV("  IO read() returned more than requested\r\n");
    nbytes = TUD_MSC_RET_ERROR;
  }

  if (nbytes > 0) {
    uint16_t xfer_len = (uint16_t) nbytes;
  #if CFG_TUD_MSC_PAD_SHORT_REPLY
    if ((0 != (xfer_len % p_msc->ep_in_mps)) && (xfer_len < chunk)) {
      // A partial chunk ending in a short packet would end the Data Stage: fill the rest of the host's length with
      // zeros instead of the case-5 STALL (CFG_TUD_MSC_PAD_SHORT_REPLY). The residue counts only the data read.
      p_msc->total_len   = p_msc->xferred_len + xfer_len;
      p_msc->data_padded = true;
      tu_memclr(_mscd_epbuf.buf + xfer_len, chunk - xfer_len);
      xfer_len = chunk;
    }
  #endif
    TU_ASSERT(usbd_edpt_xfer(rhport, p_msc->ep_in, _mscd_epbuf.buf, xfer_len, false),);
  } else {
    // nbytes is status
    switch (nbytes) {
      case TUD_MSC_RET_ERROR:
        // error -> endpoint is stalled & status in CSW set to failed
        TU_LOG_DRV("  IO read() failed\r\n");
        set_sense_medium_not_present(p_msc->cbw.lun);
        fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
        break;

      case TUD_MSC_RET_BUSY:
        // not ready yet -> invoke the callback again later
        usbd_defer_func(proc_io_retry, NULL, false);
        break;

      default: break; // nothing to do
    }
  }
}

static void proc_write10_cmd(mscd_interface_t* p_msc) {
  msc_cbw_t const* p_cbw = &p_msc->cbw;
  const bool writable = tud_msc_is_writable_cb(p_cbw->lun);

  if (!writable) {
    // Not writable, complete this SCSI op with error
    // Sense = Write protected
    (void) tud_msc_set_sense(p_cbw->lun, SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);
    fail_scsi_op(p_msc, MSC_CSW_STATUS_FAILED);
    return;
  }

  // remaining bytes capped at class buffer
  uint16_t nbytes = (uint16_t)tu_min32(CFG_TUD_MSC_EP_BUFSIZE, p_cbw->total_bytes - p_msc->xferred_len);
  // Write10 callback will be called later when usb transfer complete
  TU_ASSERT(usbd_edpt_xfer(p_msc->rhport, p_msc->ep_out, _mscd_epbuf.buf, nbytes, false),);
}

// process new data arrived from WRITE10
static void proc_write10_host_data(mscd_interface_t* p_msc, uint32_t xferred_bytes) {
  msc_cbw_t const* p_cbw = &p_msc->cbw;
  uint16_t const block_sz = p_msc->block_size; // validated non-zero by rdwr10_validate_cmd()
  TU_VERIFY(block_sz != 0, );

  // a whole-packet controller may take a longer last packet: bytes past the host's length are not data
  xferred_bytes = tu_min32(xferred_bytes, p_cbw->total_bytes - p_msc->xferred_len);

  // Adjust lba & offset with transferred bytes
  uint32_t const lba = rdwr10_get_lba(p_cbw->command) + (p_msc->xferred_len / block_sz);
  uint32_t const offset = p_msc->xferred_len % block_sz;

  p_msc->write_len = (uint16_t) xferred_bytes; // at most CFG_TUD_MSC_EP_BUFSIZE
  p_msc->pending_io = true;
  int32_t nbytes =  tud_msc_write10_cb(p_cbw->lun, lba, offset, _mscd_epbuf.buf, xferred_bytes);
  if (nbytes != TUD_MSC_RET_ASYNC) {
    p_msc->pending_io = false;
    proc_write_io_data(p_msc, xferred_bytes, nbytes);
  }
}

static void proc_write_io_data(mscd_interface_t* p_msc, uint32_t xferred_bytes, int32_t nbytes) {
  if (nbytes < 0) {
    // nbytes is status
    switch (nbytes) {
      case TUD_MSC_RET_ERROR:
        // IO error -> failed this scsi op. The bytes in the buffer have been received from the host already.
        TU_LOG_DRV("  IO write() failed\r\n");
        set_sense_medium_not_present(p_msc->cbw.lun);
        fail_scsi_op_after(p_msc, MSC_CSW_STATUS_FAILED, p_msc->xferred_len + xferred_bytes);
        break;

      default: break; // nothing to do
    }
  } else {
    if ((uint32_t)nbytes < xferred_bytes) {
      // Application consume less than what we got including TUD_MSC_RET_BUSY (0)
      const uint32_t left_over = xferred_bytes - (uint32_t)nbytes;
      if (nbytes > 0) {
        TU_ASSERT((uint32_t)nbytes < CFG_TUD_MSC_EP_BUFSIZE, ); // always true, bounds the memmove for GCC (LTO)
        memmove(_mscd_epbuf.buf, _mscd_epbuf.buf + nbytes, left_over);
        // the consumed prefix is written: the retry's lba/offset and the Data Stage length continue after it
        p_msc->xferred_len += (uint32_t) nbytes;
      }

      // invoke the callback again later with the bytes left over
      p_msc->write_len = (uint16_t) left_over;
      usbd_defer_func(proc_io_retry, NULL, false);
    } else {
      // Application consume all bytes in our buffer
      p_msc->xferred_len += xferred_bytes;

      if (p_msc->xferred_len >= p_msc->total_len) {
        // Data Stage is complete
        p_msc->stage = MSC_STAGE_STATUS;
      } else {
        // prepare to receive more data from host
        proc_write10_cmd(p_msc);
      }
    }
  }
}

#endif
