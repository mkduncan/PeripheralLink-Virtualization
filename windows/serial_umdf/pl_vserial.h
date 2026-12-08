#ifndef PL_VSERIAL_H
#define PL_VSERIAL_H

/*
 * PeripheralLink Virtual Serial Port Driver (UMDF 2.0) — Header
 *
 * Pre-1.0 driver skeleton and pure C11 state-machine core intended to consume
 * canonical PeripheralLink-Contract wire frames (`PLK1`) over a restrictive-ACL
 * control interface and present a virtual COM port (`GUID_DEVINTERFACE_COMPORT`).
 * Status: NOT YET BUILDABLE under WDK (the in-process C11 state machine is
 * unit-tested; full UMDF 2.x COM port IOCTLs, COMx naming, and WDK project
 * integration are pending).
 *
 * Build prerequisite: Windows Driver Kit (WDK) 10.0.26100+ with UMDF 2.33.
 * Testing prerequisite: Disposable Windows VM with test-signing enabled.
 */

#include <stdint.h>
#include <stdbool.h>
#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PL_VSERIAL_MAX_RING_BYTES  65536u
#define PL_VSERIAL_MAX_REPLY_BYTES 4096u
#define PL_VSERIAL_SDDL_CONTROL    "D:P(A;;GA;;;SY)(A;;GA;;;BA)" /* SYSTEM + Administrators only */

/* Pure driver-core state shared between UMDF2 entry points and user-mode unit/contract tests */
typedef struct PlVSerialCoreState {
    uint64_t device_id;
    uint32_t generation;
    uint32_t event_seq;
    bool     open;
    bool     surprise_removed;
    bool     break_on;
    PlSerialLineCoding line_coding;
    PlSerialModemLines modem;

    uint8_t  rx_ring[PL_VSERIAL_MAX_RING_BYTES];
    size_t   rx_head;
    size_t   rx_tail;
    size_t   rx_count;

    uint8_t  tx_ring[PL_VSERIAL_MAX_RING_BYTES];
    size_t   tx_head;
    size_t   tx_tail;
    size_t   tx_count;

    uint64_t pending_read_req_id;
    bool     has_pending_read;
    uint64_t completed_count;
    uint64_t cancelled_count;
    uint8_t  scratch_reply[PL_VSERIAL_MAX_REPLY_BYTES];
} PlVSerialCoreState;

void pl_vserial_core_init(PlVSerialCoreState* st, uint64_t device_id);
PlContractStatus pl_vserial_core_handle_frame(PlVSerialCoreState* st,
                                              const uint8_t* in_frame,
                                              size_t in_len,
                                              uint8_t* out_frame,
                                              size_t out_cap,
                                              size_t* out_written);
size_t pl_vserial_core_app_write(PlVSerialCoreState* st, const uint8_t* data, size_t len, PlContractStatus* out_st);
size_t pl_vserial_core_app_read(PlVSerialCoreState* st, uint8_t* buf, size_t cap, PlContractStatus* out_st);
void   pl_vserial_core_cancel_pending(PlVSerialCoreState* st);
void   pl_vserial_core_surprise_remove(PlVSerialCoreState* st);

#ifdef __cplusplus
}
#endif

#endif /* PL_VSERIAL_H */
