#ifndef PL_VUSB_H
#define PL_VUSB_H

/*
 * PeripheralLink Virtual USB Host Controller Driver (KMDF + UdeCx) — Header
 *
 * Target Fidelity Level: V4 (Virtual USB 2.0 Host Controller Emulation).
 * Pre-1.0 KMDF + UdeCx driver skeleton and C11 state-machine core targeting a
 * root-enumerated virtual USB 2.0 host controller (`ucx01000.sys` / `usbhub3.sys`)
 * for standard in-box class drivers (`usbprint.sys`, `usbser.sys`, `hidusb.sys`,
 * `winusb.sys`, `usbccgp.sys`).
 * Status: KMDF + UdeCx driver with asynchronous manual-queue URB forwarding to
 * the user-mode broker (`IOCTL_PL_POLL_EVENT` / `PL_USB_OP_COMPLETE_URB`),
 * Microsoft OS 2.0 descriptors for WinUSB (`0x1209:0x0004`), SAL annotations,
 * PnP/power callbacks, per-session file cleanup, and ETW tracing.
 *
 * Distinct from `pl_vhid` (VHF, Fidelity V3): UdeCx emulates the full USB host
 * controller, descriptors, endpoints, and URB transfer lifecycle.
 *
 * Test USB identity policy (pid.codes private test allocation):
 *   - VID is strictly restricted to pid.codes `0x1209`, PIDs `0x0001`..`0x000F`.
 *   - WARNING: pid.codes test PIDs `0x1209:0x0001`..`0x000F` are for private
 *     testing only, are not unique, and must not be redistributed on physical
 *     hardware (https://pid.codes/1209/0001/).
 *
 * Build prerequisite: Windows Driver Kit (WDK) 10.0.26100+ with KMDF + UdeCx.
 * Testing prerequisite: Disposable Windows VM with test-signing enabled.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#if defined(_MSC_VER)
#include <sal.h>
#else
#ifndef _In_
#define _In_
#endif
#ifndef _In_opt_
#define _In_opt_
#endif
#ifndef _Out_
#define _Out_
#endif
#ifndef _Out_opt_
#define _Out_opt_
#endif
#ifndef _Inout_
#define _Inout_
#endif
#ifndef _In_reads_bytes_
#define _In_reads_bytes_(size)
#endif
#ifndef _In_reads_bytes_opt_
#define _In_reads_bytes_opt_(size)
#endif
#ifndef _Out_writes_bytes_
#define _Out_writes_bytes_(size)
#endif
#ifndef _Out_writes_bytes_opt_
#define _Out_writes_bytes_opt_(size)
#endif
#ifndef _Out_writes_bytes_to_
#define _Out_writes_bytes_to_(size, count)
#endif
#ifndef _Out_writes_bytes_to_opt_
#define _Out_writes_bytes_to_opt_(size, count)
#endif
#ifndef _Check_return_
#define _Check_return_
#endif
#ifndef _Success_
#define _Success_(expr)
#endif
#ifndef _Use_decl_annotations_
#define _Use_decl_annotations_
#endif
#endif
#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Controller & buffer bounds */
#define PL_VUSB_MAX_PORTS          8u
#define PL_VUSB_MAX_EP_SLOTS       32u   /* 0..15 OUT, 16..31 IN */
#define PL_VUSB_MAX_CONFIG_DESC    256u
#define PL_VUSB_MAX_HID_DESC       128u
#define PL_VUSB_MAX_DEVICE_ID_STR  256u
#define PL_VUSB_RING_BYTES         4096u
#define PL_VUSB_MAX_URB_DATA       2048u
#define PL_VUSB_MAX_REPLY_BYTES    (PL_USB_URB_HEADER_SIZE + PL_VUSB_MAX_URB_DATA)
#define PL_VUSB_MAX_EVENTS         32u
#define PL_VUSB_MAX_EVENT_PAYLOAD  32u
#define PL_VUSB_FS_BULK_MPS        64u
#define PL_VUSB_HS_BULK_MPS        512u
#define PL_VUSB_EP0_MPS_PRINTER    8u
#define PL_VUSB_EP0_MPS_DEFAULT    64u
#define PL_VUSB_MSOS20_VENDOR_CODE UINT8_C(0x20)
#define PL_VUSB_BOS_DESC_SIZE      40u
#define PL_VUSB_MSOS20_SET_SIZE    162u

/* Restrictive control-plane SDDL: SYSTEM + Built-in Administrators only */
#define PL_VUSB_SDDL_CONTROL       "D:P(A;;GA;;;SY)(A;;GA;;;BA)"

/* pid.codes private test VID/PID allocation (for private testing only; not unique; never redistribute on physical hardware) */
#define PL_VUSB_VID_SYNTHETIC      UINT16_C(0x1209)
#define PL_VUSB_PID_MIN            UINT16_C(0x0001)
#define PL_VUSB_PID_MAX            UINT16_C(0x000F)

#define PL_VUSB_PID_PRINTER        UINT16_C(0x0001) /* Class 0x07/0x01/0x02 -> usbprint.sys */
#define PL_VUSB_PID_CDC_ACM        UINT16_C(0x0002) /* Class 0x02/0x02/0x01 -> usbser.sys */
#define PL_VUSB_PID_HID            UINT16_C(0x0003) /* Class 0x03/0x00/0x00 -> hidusb.sys */
#define PL_VUSB_PID_VENDOR_BULK    UINT16_C(0x0004) /* Class 0xFF/0x00/0x00 -> winusb.sys */
#define PL_VUSB_PID_COMPOSITE      UINT16_C(0x0005) /* Class 0xEF/0x02/0x01 -> usbccgp.sys */

/* USB speeds */
typedef enum PlVUsbSpeed {
    PL_VUSB_SPEED_LOW   = 1,
    PL_VUSB_SPEED_FULL  = 2,
    PL_VUSB_SPEED_HIGH  = 3,
    PL_VUSB_SPEED_SUPER = 4
} PlVUsbSpeed;

/* Built-in virtual USB device personalities */
typedef enum PlVUsbPersonality {
    PL_VUSB_PERSONALITY_NONE        = 0,
    PL_VUSB_PERSONALITY_PRINTER     = 1, /* 0x07/0x01/0x02 Bidirectional Printer */
    PL_VUSB_PERSONALITY_CDC_ACM     = 2, /* 0x02/0x02/0x01 CDC-ACM Virtual Serial */
    PL_VUSB_PERSONALITY_HID         = 3, /* 0x03/0x00/0x00 USB HID Device */
    PL_VUSB_PERSONALITY_VENDOR_BULK = 4, /* 0xFF/0x00/0x00 Vendor-Defined Bulk */
    PL_VUSB_PERSONALITY_COMPOSITE   = 5  /* 0xEF/0x02/0x01 Composite Printer + CDC-ACM */
} PlVUsbPersonality;

/* Attach payload flags */
#define PL_VUSB_ATTACH_FLAG_LOOPBACK         UINT8_C(0x01)
#define PL_VUSB_ATTACH_FLAG_SOFT_RESET_STALL UINT8_C(0x02)
#define PL_VUSB_ATTACH_FLAG_MALFORMED_DESC   UINT8_C(0x04)

/* Detach payload flags */
#define PL_VUSB_DETACH_FLAG_SURPRISE         UINT32_C(0x00000001)

/* USB Printer Class 1.1 GET_PORT_STATUS bits (Section 4.2.2) */
#define PL_VUSB_PRINTER_STATUS_PAPER_EMPTY   UINT8_C(0x20)
#define PL_VUSB_PRINTER_STATUS_SELECTED      UINT8_C(0x10)
#define PL_VUSB_PRINTER_STATUS_NOT_ERROR     UINT8_C(0x08)

/* On-demand fault injection codes (PL_OP_FAULT_INJECT) */
typedef enum PlVUsbFaultCode {
    PL_VUSB_FAULT_NONE                 = 0,
    PL_VUSB_FAULT_MALFORMED_DESCRIPTOR = 1,
    PL_VUSB_FAULT_SOFT_RESET_STALL     = 2,
    PL_VUSB_FAULT_BULK_STALL           = 3,
    PL_VUSB_FAULT_SHORT_PACKET         = 4,
    PL_VUSB_FAULT_SURPRISE_DETACH      = 5
} PlVUsbFaultCode;

/* Wire payload for PL_USB_OP_ATTACH_DEVICE (16-byte fixed header + optional raw descriptors) */
#define PL_VUSB_ATTACH_PAYLOAD_SIZE 16u
typedef struct PlVUsbAttachPayload {
    uint8_t  port_index;   /* 0 = auto-assign, or 1..PL_VUSB_MAX_PORTS */
    uint8_t  personality;  /* PlVUsbPersonality */
    uint8_t  speed;        /* PlVUsbSpeed (0 defaults to PL_VUSB_SPEED_FULL) */
    uint8_t  flags;        /* PL_VUSB_ATTACH_FLAG_* */
    uint16_t vid;          /* 0 or 0x1209 (pid.codes private test VID; all other VIDs rejected) */
    uint16_t pid;          /* 0 = default for personality, or 0x0001..0x000F */
    uint16_t dev_desc_len; /* 0 = synthesize default, else custom Device Descriptor bytes */
    uint16_t cfg_desc_len; /* 0 = synthesize default, else custom Config Descriptor bytes */
    uint32_t reserved;     /* must be 0 */
} PlVUsbAttachPayload;

/* Per-endpoint state */
typedef struct PlVUsbEndpointState {
    bool     configured;
    bool     stalled;
    uint8_t  address;
    uint8_t  transfer_type; /* PlUsbTransferType */
    uint16_t max_packet_size;
    uint64_t packets_transferred;
    uint64_t bytes_transferred;
} PlVUsbEndpointState;

/* Per-port virtual USB device state */
typedef struct PlVUsbPortState {
    bool              attached;
    bool              surprise_detached;
    bool              ever_used;
    uint8_t           port_index;       /* 1..PL_VUSB_MAX_PORTS */
    uint64_t          device_id;
    uint32_t          generation;       /* monotonic; incremented on detach/reset/reattach */
    PlVUsbPersonality personality;
    uint8_t           speed;
    uint16_t          vid;
    uint16_t          pid;
    uint8_t           configuration_value;
    uint8_t           interface_alt_setting;

    /* Descriptors */
    uint8_t           device_desc[18];
    uint8_t           config_desc[PL_VUSB_MAX_CONFIG_DESC];
    size_t            config_desc_len;
    uint8_t           hid_report_desc[PL_VUSB_MAX_HID_DESC];
    size_t            hid_report_desc_len;

    /* Endpoints (0..15 OUT, 16..31 IN) */
    PlVUsbEndpointState endpoints[PL_VUSB_MAX_EP_SLOTS];

    /* Printer class state (Class 0x07/0x01/0x02) */
    char              ieee1284_device_id[PL_VUSB_MAX_DEVICE_ID_STR];
    size_t            ieee1284_device_id_len;
    uint8_t           printer_port_status;
    uint32_t          soft_reset_count;

    /* CDC-ACM class state (Class 0x02/0x02) */
    uint8_t           cdc_line_coding[7];
    uint16_t          cdc_control_line_state;

    /* HID class state (Class 0x03) */
    uint8_t           hid_last_report[64];
    size_t            hid_last_report_len;
    uint8_t           hid_protocol;
    uint8_t           hid_idle_rate;

    /* Bulk OUT/IN full-speed rings */
    bool              bulk_loopback;
    uint8_t           bulk_out_ring[PL_VUSB_RING_BYTES];
    size_t            bulk_out_head;
    size_t            bulk_out_tail;
    size_t            bulk_out_count;

    uint8_t           bulk_in_ring[PL_VUSB_RING_BYTES];
    size_t            bulk_in_head;
    size_t            bulk_in_tail;
    size_t            bulk_in_count;

    /* Interrupt IN/OUT packet buffers */
    uint8_t           intr_in_buf[64];
    size_t            intr_in_len;
    bool              intr_in_ready;
    uint8_t           intr_out_buf[64];
    size_t            intr_out_len;

    /* Fault injection flags */
    bool              fault_malformed_descriptor;
    bool              fault_soft_reset_stall;
    bool              fault_short_packet;

    /* Counters */
    uint32_t          bus_reset_count;
    uint64_t          urbs_submitted;
    uint64_t          urbs_completed;
    uint64_t          urbs_stalled;
} PlVUsbPortState;

/* Async event entry delivered to the user-mode broker via IOCTL_PL_POLL_EVENT */
typedef struct PlVUsbEventEntry {
    uint16_t family_id;
    uint16_t op_code;
    uint32_t event_seq;
    uint64_t device_id;
    size_t   payload_len;
    uint8_t  payload[PL_VUSB_MAX_EVENT_PAYLOAD];
} PlVUsbEventEntry;

/* Virtual USB Host Controller core state shared between KMDF/UdeCx and host unit tests */
typedef struct PlVUsbControllerState {
    uint64_t         controller_id;
    uint32_t         event_seq;
    uint32_t         next_generation;
    uint64_t         completed_frames;
    uint64_t         cancelled_requests;
    PlVUsbPortState  ports[PL_VUSB_MAX_PORTS];
    PlVUsbEventEntry events[PL_VUSB_MAX_EVENTS];
    size_t           event_head;
    size_t           event_tail;
    size_t           event_count;
    uint8_t          scratch_reply[PL_VUSB_MAX_REPLY_BYTES];
} PlVUsbControllerState;

/* Microsoft OS 2.0 descriptors for PL_VUSB_PERSONALITY_VENDOR_BULK (0x1209:0x0004) */
void pl_vusb_get_msos20_bos(_Out_writes_bytes_(PL_VUSB_BOS_DESC_SIZE) uint8_t* out);
void pl_vusb_get_msos20_set(_Out_writes_bytes_(PL_VUSB_MSOS20_SET_SIZE) uint8_t* out);

/* Pop next queued async event (returns false if empty) */
bool pl_vusb_controller_pop_event(_Inout_ PlVUsbControllerState* ctrl,
                                  _Out_ PlVUsbEventEntry* out);

/* Attach payload little-endian codec (zero struct casting) */
_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vusb_attach_payload_encode(_In_ const PlVUsbAttachPayload* in,
                                               _Out_writes_bytes_to_(cap, PL_VUSB_ATTACH_PAYLOAD_SIZE) uint8_t* out,
                                               size_t cap);
_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vusb_attach_payload_decode(_In_reads_bytes_(len) const uint8_t* in,
                                               size_t len,
                                               _Out_ PlVUsbAttachPayload* out);

/* Descriptor validation (enforces USB 2.0 structural bounds + pid.codes 0x1209:0x0001..0x000F policy) */
_Check_return_
PlContractStatus pl_vusb_validate_descriptors(_In_reads_bytes_(dev_len) const uint8_t* dev_desc,
                                              size_t dev_len,
                                              _In_reads_bytes_(cfg_len) const uint8_t* cfg_desc,
                                              size_t cfg_len);

/* Core controller lifecycle */
void pl_vusb_controller_init(_Out_ PlVUsbControllerState* ctrl, uint64_t controller_id);

/* Direct port helpers */
PlVUsbPortState* pl_vusb_controller_find_port_by_device(_Inout_ PlVUsbControllerState* ctrl,
                                                        uint64_t device_id);
_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vusb_controller_attach_port(_Inout_ PlVUsbControllerState* ctrl,
                                                uint64_t device_id,
                                                _In_ const PlVUsbAttachPayload* cfg,
                                                _In_reads_bytes_opt_(cfg->dev_desc_len) const uint8_t* custom_dev_desc,
                                                _In_reads_bytes_opt_(cfg->cfg_desc_len) const uint8_t* custom_cfg_desc,
                                                _Out_opt_ uint8_t* out_port_index,
                                                _Out_opt_ uint32_t* out_generation);
_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vusb_controller_detach_device(_Inout_ PlVUsbControllerState* ctrl,
                                                  uint64_t device_id,
                                                  bool surprise_detach,
                                                  _Out_opt_ uint32_t* out_new_generation);
_Check_return_
PlContractStatus pl_vusb_port_set_stall(_Inout_ PlVUsbPortState* port, uint8_t ep_addr, bool stalled);
_Check_return_
PlContractStatus pl_vusb_port_bus_reset(_Inout_ PlVUsbControllerState* ctrl, _Inout_ PlVUsbPortState* port);
_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vusb_port_submit_urb(_Inout_ PlVUsbPortState* port,
                                         _In_ const PlUsbUrbHeader* req_urb,
                                         _In_reads_bytes_opt_(req_data_len) const uint8_t* req_data,
                                         size_t req_data_len,
                                         _Out_ PlUsbUrbHeader* out_urb,
                                         _Out_writes_bytes_to_opt_(out_data_cap, 0) uint8_t* out_data,
                                         size_t out_data_cap);

/* Canonical PLK1 wire frame dispatcher */
_Check_return_
PlContractStatus pl_vusb_controller_handle_frame(_Inout_ PlVUsbControllerState* ctrl,
                                                 _In_reads_bytes_(in_len) const uint8_t* in_frame,
                                                 size_t in_len,
                                                 _Out_writes_bytes_to_opt_(out_cap, *out_written) uint8_t* out_frame,
                                                 size_t out_cap,
                                                 _Out_ size_t* out_written);

#ifdef __cplusplus
}
#endif

#endif /* PL_VUSB_H */
