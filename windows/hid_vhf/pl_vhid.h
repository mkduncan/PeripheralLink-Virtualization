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
#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PL_VHID_VID_SYNTHETIC       UINT16_C(0x1209)
#define PL_VHID_PID_DEFAULT         UINT16_C(0x0006)
#define PL_VHID_VERSION_NUMBER      UINT16_C(0x0100)

#define PL_VHID_MAX_REPORT_DESC     256u
#define PL_VHID_MAX_REPORT_BYTES    64u
#define PL_VHID_MAX_INPUT_QUEUE     16u
#define PL_VHID_MAX_OUTPUT_QUEUE    16u
#define PL_VHID_MAX_FEATURE_SLOTS   8u

#define PL_VHID_SDDL_CONTROL        "D:P(A;;GA;;;SY)(A;;GA;;;BA)"

/* Extension family ID under PeripheralLink-Contract PLK1 open extension space */
#define PL_VHID_FAMILY_ID           UINT16_C(0x8000)

typedef enum PlVHidOp {
    PL_VHID_OP_SUBMIT_INPUT  = 0x0001, /* Payload: [report_id:1][bytes...] -> queue Input report */
    PL_VHID_OP_READ_INPUT    = 0x0002, /* Empty -> pops oldest Input report: [report_id:1][bytes...] */
    PL_VHID_OP_WRITE_OUTPUT  = 0x0003, /* Payload: [report_id:1][bytes...] -> host writes Output report */
    PL_VHID_OP_READ_OUTPUT   = 0x0004, /* Empty -> device reads oldest Output report */
    PL_VHID_OP_SET_FEATURE   = 0x0005, /* Payload: [report_id:1][bytes...] -> store Feature report */
    PL_VHID_OP_GET_FEATURE   = 0x0006, /* Payload: [report_id:1] -> fetch Feature report */
    PL_VHID_OP_GET_DESC      = 0x0007, /* Empty -> returns HID Report Descriptor bytes */
    PL_VHID_OP_SET_DESC      = 0x0008  /* Payload: bounded HID Report Descriptor */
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

/* Pure VHF driver-core state shared between KMDF/VHF entry points and user-mode tests */
typedef struct PlVHidCoreState {
    uint64_t device_id;
    uint32_t generation;
    uint32_t event_seq;
    uint16_t vid;
    uint16_t pid;
    bool     started;
    bool     surprise_removed;

    uint8_t  report_desc[PL_VHID_MAX_REPORT_DESC];
    size_t   report_desc_len;

    /* Input reports (virtual device -> OS hidclass.sys) */
    PlVHidReportEntry input_queue[PL_VHID_MAX_INPUT_QUEUE];
    size_t   input_head;
    size_t   input_tail;
    size_t   input_count;

    /* Output reports (OS hidclass.sys -> virtual device) */
    PlVHidReportEntry output_queue[PL_VHID_MAX_OUTPUT_QUEUE];
    size_t   output_head;
    size_t   output_tail;
    size_t   output_count;

    /* Feature reports keyed by report_id */
    PlVHidFeatureSlot feature_slots[PL_VHID_MAX_FEATURE_SLOTS];

    /* Counters */
    uint64_t input_reports_submitted;
    uint64_t input_reports_read;
    uint64_t output_reports_written;
    uint64_t feature_sets;
    uint64_t feature_gets;
    uint64_t completed_frames;
} PlVHidCoreState;

void pl_vhid_core_init(PlVHidCoreState* st, uint64_t device_id);
PlContractStatus pl_vhid_core_set_report_descriptor(PlVHidCoreState* st,
                                                    const uint8_t* desc,
                                                    size_t len);

/* Direct report APIs */
PlContractStatus pl_vhid_core_submit_input_report(PlVHidCoreState* st,
                                                  uint8_t report_id,
                                                  const uint8_t* data,
                                                  size_t len);
PlContractStatus pl_vhid_core_read_input_report(PlVHidCoreState* st,
                                                uint8_t* out_report_id,
                                                uint8_t* out_buf,
                                                size_t out_cap,
                                                size_t* out_len);
PlContractStatus pl_vhid_core_write_output_report(PlVHidCoreState* st,
                                                  uint8_t report_id,
                                                  const uint8_t* data,
                                                  size_t len);
PlContractStatus pl_vhid_core_read_output_report(PlVHidCoreState* st,
                                                 uint8_t* out_report_id,
                                                 uint8_t* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len);
PlContractStatus pl_vhid_core_set_feature_report(PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 const uint8_t* data,
                                                 size_t len);
PlContractStatus pl_vhid_core_get_feature_report(const PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 uint8_t* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len);
void pl_vhid_core_surprise_remove(PlVHidCoreState* st);

/* Canonical PLK1 wire frame dispatcher */
PlContractStatus pl_vhid_core_handle_frame(PlVHidCoreState* st,
                                           const uint8_t* in_frame,
                                           size_t in_len,
                                           uint8_t* out_frame,
                                           size_t out_cap,
                                           size_t* out_written);

#ifdef __cplusplus
}
#endif

#endif /* PL_VHID_H */
