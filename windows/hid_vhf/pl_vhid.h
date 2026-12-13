#ifndef PL_VHID_H
#define PL_VHID_H

/*
 * PeripheralLink Virtual HID Device Driver (KMDF + VHF) — Header
 *
 * ============================================================================
 * ARCHITECTURAL DISTINCTION: VHF (Fidelity V3) vs. UdeCx (Fidelity V4)
 * ============================================================================
 * - `pl_vhid` uses the Windows Virtual HID Framework (VHF: `vhf.sys`,
 *   `VhfCreate` / `VhfStart` / `VhfReadReportSubmit`) to instantiate an
 *   OS-visible virtual HID device directly under `hidclass.sys` (**Fidelity V3**).
 * - **VHF is NOT USB host controller emulation (Fidelity V4).** It does NOT
 *   exercise `ucx01000.sys`, `usbhub3.sys`, `hidusb.sys`, USB device/config
 *   descriptors, USB endpoints, or URB STALL/reset behavior.
 * - Use `pl_vhid` (V3) for lightweight HID report-descriptor and HID client
 *   application testing; use `pl_vusb` (KMDF + UdeCx, PID `0x0003`, V4)
 *   whenever full USB-bus-level HID verification is required.
 * ============================================================================
 *
 * Test USB identity policy: pid.codes `0x1209:0x0006` (for private testing only;
 * not unique; must not be redistributed on physical hardware).
 * Control-plane ACL: `D:P(A;;GA;;;SY)(A;;GA;;;BA)` (SYSTEM + Administrators).
 *
 * Build prerequisite: Windows Driver Kit (WDK) 10.0.26100+ with KMDF + VHF.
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

#define PL_VHID_VID_SYNTHETIC       UINT16_C(0x1209)
#define PL_VHID_PID_VENDOR_8B       UINT16_C(0x0006)
#define PL_VHID_PID_VENDOR_32B      UINT16_C(0x0007)
#define PL_VHID_PID_GAMEPAD         UINT16_C(0x0008)
#define PL_VHID_PID_DEFAULT         PL_VHID_PID_VENDOR_8B
#define PL_VHID_VERSION_NUMBER      UINT16_C(0x0100)

#define PL_VHID_MAX_REPORT_DESC     256u
#define PL_VHID_MAX_REPORT_BYTES    64u
#define PL_VHID_MAX_INPUT_QUEUE     16u
#define PL_VHID_MAX_OUTPUT_QUEUE    16u
#define PL_VHID_MAX_FEATURE_SLOTS   8u
#define PL_VHID_MAX_EVENTS          32u

#define PL_VHID_SDDL_CONTROL        "D:P(A;;GA;;;SY)(A;;GA;;;BA)"

/* Extension family ID under PeripheralLink-Contract PLK1 open extension space */
#define PL_VHID_FAMILY_ID           UINT16_C(0x8000)

typedef enum PlVHidPersonality {
    PL_VHID_PERSONALITY_VENDOR_8B  = 1, /* PID 0x0006, Report ID 1: 8B In/Out/Feature */
    PL_VHID_PERSONALITY_VENDOR_32B = 2, /* PID 0x0007, Report ID 2: 32B In/Out/Feature */
    PL_VHID_PERSONALITY_GAMEPAD    = 3  /* PID 0x0008, Report ID 3: 8B In / 4B Out / 4B Feature */
} PlVHidPersonality;

typedef enum PlVHidOp {
    PL_VHID_OP_SUBMIT_INPUT    = 0x0001, /* Payload: [report_id:1][bytes...] -> queue Input report */
    PL_VHID_OP_READ_INPUT      = 0x0002, /* Empty -> pops oldest Input report: [report_id:1][bytes...] */
    PL_VHID_OP_WRITE_OUTPUT    = 0x0003, /* Payload: [report_id:1][bytes...] -> host writes Output report */
    PL_VHID_OP_READ_OUTPUT     = 0x0004, /* Empty -> device reads oldest Output report */
    PL_VHID_OP_SET_FEATURE     = 0x0005, /* Payload: [report_id:1][bytes...] -> store Feature report */
    PL_VHID_OP_GET_FEATURE     = 0x0006, /* Payload: [report_id:1] -> fetch Feature report */
    PL_VHID_OP_GET_DESC        = 0x0007, /* Empty -> returns HID Report Descriptor bytes */
    PL_VHID_OP_SET_DESC        = 0x0008, /* Payload: bounded HID Report Descriptor */
    PL_VHID_OP_SET_PERSONALITY = 0x0009, /* Payload: [personality_id:1] -> switch built-in personality */
    PL_VHID_OP_GET_PERSONALITY = 0x000A  /* Empty -> [personality:1][vid_le:2][pid_le:2][report_id:1] */
} PlVHidOp;

typedef struct PlVHidReportEntry {
    uint8_t report_id;
    size_t  length;
    uint8_t data[PL_VHID_MAX_REPORT_BYTES];
} PlVHidReportEntry;

typedef struct PlVHidFeatureSlot {
    bool    in_use;
    uint8_t report_id;
    size_t  length;
    uint8_t data[PL_VHID_MAX_REPORT_BYTES];
} PlVHidFeatureSlot;

typedef struct PlVHidEventEntry {
    uint16_t family_id;
    uint16_t op_code;
    uint32_t event_seq;
    size_t   payload_len;
    uint8_t  payload[1u + PL_VHID_MAX_REPORT_BYTES];
} PlVHidEventEntry;

/* Pure VHF driver-core state shared between KMDF/VHF entry points and user-mode tests */
typedef struct PlVHidCoreState {
    uint64_t          device_id;
    uint64_t          active_session_id;
    uint32_t          generation;
    uint32_t          event_seq;
    uint16_t          vid;
    uint16_t          pid;
    PlVHidPersonality personality;
    uint8_t           default_report_id;
    bool              started;
    bool              surprise_removed;
    bool              inject_next_io_error;
    uint64_t          fault_activation_limit;

    uint8_t           report_desc[PL_VHID_MAX_REPORT_DESC];
    size_t            report_desc_len;

    /* Input reports (virtual device -> OS hidclass.sys) */
    PlVHidReportEntry input_queue[PL_VHID_MAX_INPUT_QUEUE];
    size_t            input_head;
    size_t            input_tail;
    size_t            input_count;

    /* Most recent Input report per report_id (for HidD_GetInputReport) */
    PlVHidFeatureSlot last_input_slots[PL_VHID_MAX_FEATURE_SLOTS];

    /* Output reports (OS hidclass.sys -> virtual device) */
    PlVHidReportEntry output_queue[PL_VHID_MAX_OUTPUT_QUEUE];
    size_t            output_head;
    size_t            output_tail;
    size_t            output_count;

    /* Feature reports keyed by report_id */
    PlVHidFeatureSlot feature_slots[PL_VHID_MAX_FEATURE_SLOTS];

    /* Broker notification queue (delivered via IOCTL_PL_POLL_EVENT) */
    PlVHidEventEntry  events[PL_VHID_MAX_EVENTS];
    size_t            event_head;
    size_t            event_tail;
    size_t            event_count;

    /* Counters */
    uint64_t          input_reports_submitted;
    uint64_t          input_reports_read;
    uint64_t          output_reports_written;
    uint64_t          feature_sets;
    uint64_t          feature_gets;
    uint64_t          completed_frames;
    uint64_t          events_pushed;
    uint64_t          events_popped;
    uint64_t          cancelled_requests;
    uint64_t          session_cleanups;
    uint64_t          fault_errors_injected;
    uint64_t          personality_changes;
} PlVHidCoreState;

void pl_vhid_core_init(_Out_ PlVHidCoreState* st, uint64_t device_id);

_Check_return_
PlContractStatus pl_vhid_core_set_personality(_Inout_ PlVHidCoreState* st,
                                              PlVHidPersonality personality);

_Check_return_
PlContractStatus pl_vhid_core_set_report_descriptor(_Inout_ PlVHidCoreState* st,
                                                    _In_reads_bytes_(len) const uint8_t* desc,
                                                    size_t len);

/* Direct report APIs */
_Check_return_
PlContractStatus pl_vhid_core_submit_input_report(_Inout_ PlVHidCoreState* st,
                                                  uint8_t report_id,
                                                  _In_reads_bytes_opt_(len) const uint8_t* data,
                                                  size_t len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vhid_core_get_last_input_report(_In_ const PlVHidCoreState* st,
                                                    uint8_t report_id,
                                                    _Out_writes_bytes_to_(out_cap, *out_len) uint8_t* out_buf,
                                                    size_t out_cap,
                                                    _Out_ size_t* out_len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vhid_core_read_input_report(_Inout_ PlVHidCoreState* st,
                                                _Out_opt_ uint8_t* out_report_id,
                                                _Out_writes_bytes_to_opt_(out_cap, *out_len) uint8_t* out_buf,
                                                size_t out_cap,
                                                _Out_ size_t* out_len);

_Check_return_
PlContractStatus pl_vhid_core_write_output_report(_Inout_ PlVHidCoreState* st,
                                                  uint8_t report_id,
                                                  _In_reads_bytes_opt_(len) const uint8_t* data,
                                                  size_t len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vhid_core_read_output_report(_Inout_ PlVHidCoreState* st,
                                                 _Out_opt_ uint8_t* out_report_id,
                                                 _Out_writes_bytes_to_opt_(out_cap, *out_len) uint8_t* out_buf,
                                                 size_t out_cap,
                                                 _Out_ size_t* out_len);

_Check_return_
PlContractStatus pl_vhid_core_set_feature_report(_Inout_ PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 _In_reads_bytes_opt_(len) const uint8_t* data,
                                                 size_t len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vhid_core_get_feature_report(_In_ const PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 _Out_writes_bytes_to_opt_(out_cap, *out_len) uint8_t* out_buf,
                                                 size_t out_cap,
                                                 _Out_ size_t* out_len);

_Check_return_
PlContractStatus pl_vhid_core_push_event(_Inout_ PlVHidCoreState* st,
                                         uint16_t family_id,
                                         uint16_t op_code,
                                         _In_reads_bytes_opt_(payload_len) const uint8_t* payload,
                                         size_t payload_len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vhid_core_pop_event_frame(_Inout_ PlVHidCoreState* st,
                                              uint64_t session_id,
                                              uint64_t request_id,
                                              _Out_writes_bytes_to_(out_cap, *out_written) uint8_t* out_frame,
                                              size_t out_cap,
                                              _Out_ size_t* out_written);

void pl_vhid_core_session_cleanup(_Inout_ PlVHidCoreState* st, uint64_t session_id);
void pl_vhid_core_surprise_remove(_Inout_ PlVHidCoreState* st);

/* Canonical PLK1 wire frame dispatcher */
_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vhid_core_handle_frame(_Inout_ PlVHidCoreState* st,
                                           _In_reads_bytes_(in_len) const uint8_t* in_frame,
                                           size_t in_len,
                                           _Out_writes_bytes_to_(out_cap, *out_written) uint8_t* out_frame,
                                           size_t out_cap,
                                           _Out_ size_t* out_written);

#ifdef __cplusplus
}
#endif

#endif /* PL_VHID_H */
