#ifndef PL_VNET_H
#define PL_VNET_H

/*
 * PeripheralLink Virtual Network Adapter (NetAdapterCx) — Core State & Contract Bridge.
 * Uses RFC 9542 / IEEE 802 Locally Administered MAC (02-50-4C-xx-xx-xx) exclusively.
 * Fidelity: V3 (OS-visible virtual Ethernet adapter; isolated, never bridges or adds routes).
 * Build prerequisite: WDK 10.0.26100+ with NetAdapterCx 2.x.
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

#define PL_VNET_MIN_MTU           68u
#define PL_VNET_MAX_MTU           9000u
#define PL_VNET_MIN_ETH_FRAME     14u
#define PL_VNET_MAX_FRAME_BYTES   PL_CONTRACT_MAX_ETH_FRAME
#ifndef PL_VNET_RING_SLOTS
#define PL_VNET_RING_SLOTS        256u
#endif
#define PL_VNET_MAX_EVENTS        32u
#define PL_VNET_MAX_EVENT_PAYLOAD 16u
#define PL_VNET_MAX_PING_BYTES    256u
#define PL_VNET_SDDL_CONTROL      "D:P(A;;GA;;;SY)(A;;GA;;;BA)" /* SYSTEM + Administrators only */

typedef struct PlVNetFrameSlot {
    uint32_t length;
    uint8_t  data[PL_VNET_MAX_FRAME_BYTES];
} PlVNetFrameSlot;

typedef struct PlVNetEvent {
    uint16_t family_id;
    uint16_t op_code;
    uint32_t length;
    uint8_t  payload[PL_VNET_MAX_EVENT_PAYLOAD];
} PlVNetEvent;

/*
 * Heap-allocated (NonPagedPoolNx in KMDF) bounded TX/RX frame queues and event ring.
 * Kept separate from PlVNetCoreState so pure C11 unit-test state remains compact on the stack.
 */
typedef struct PlVNetDatapath {
    PlVNetFrameSlot tx_ring[PL_VNET_RING_SLOTS];
    size_t          tx_head;
    size_t          tx_tail;
    size_t          tx_count;

    PlVNetFrameSlot rx_ring[PL_VNET_RING_SLOTS];
    size_t          rx_head;
    size_t          rx_tail;
    size_t          rx_count;

    PlVNetEvent     events[PL_VNET_MAX_EVENTS];
    size_t          event_head;
    size_t          event_tail;
    size_t          event_count;

    uint8_t         scratch_tx[PL_VNET_MAX_FRAME_BYTES];
} PlVNetDatapath;

typedef struct PlVNetCoreState {
    uint64_t device_id;
    uint32_t generation;
    uint32_t event_seq;
    bool     link_up;
    bool     surprise_removed;
    bool     started;
    bool     inject_next_io_error;
    uint64_t active_session_id;
    uint32_t speed_mbps;
    uint32_t mtu;
    uint8_t  mac_addr[6];
    PlNetImpairmentPayload impairment;
    uint64_t tx_frames;
    uint64_t rx_frames;
    uint64_t rx_delivered;
    uint64_t dropped_frames;
    uint64_t tx_dropped_full;
    uint64_t rx_dropped_full;
    uint64_t completed_frames;
    uint64_t cancelled_requests;
    PlVNetDatapath* dp;
} PlVNetCoreState;

void pl_vnet_core_init(_Out_ PlVNetCoreState* st, uint64_t device_id, uint8_t mac_last_octet);
bool pl_vnet_mac_is_valid_local_unicast(_In_reads_bytes_(6) const uint8_t mac[6]);
void pl_vnet_core_attach_datapath(_Inout_ PlVNetCoreState* st, _In_opt_ PlVNetDatapath* dp);
void pl_vnet_core_surprise_remove(_Inout_ PlVNetCoreState* st);
void pl_vnet_core_session_cleanup(_Inout_ PlVNetCoreState* st, uint64_t session_id);

_Check_return_
PlContractStatus pl_vnet_core_push_event(_Inout_ PlVNetCoreState* st,
                                         uint16_t family_id,
                                         uint16_t op_code,
                                         _In_reads_bytes_opt_(len) const uint8_t* data,
                                         size_t len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vnet_core_pop_event_frame(_Inout_ PlVNetCoreState* st,
                                              uint64_t session_id,
                                              uint64_t request_id,
                                              _Out_writes_bytes_to_(out_cap, *out_written) uint8_t* out_frame,
                                              size_t out_cap,
                                              _Out_ size_t* out_written);

_Check_return_
PlContractStatus pl_vnet_core_enqueue_tx(_Inout_ PlVNetCoreState* st,
                                         _In_reads_bytes_(len) const uint8_t* frame,
                                         size_t len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vnet_core_dequeue_rx(_Inout_ PlVNetCoreState* st,
                                         _Out_writes_bytes_to_(cap, *out_len) uint8_t* out,
                                         size_t cap,
                                         _Out_ size_t* out_len);

_Check_return_
_Success_(return == PL_CSTATUS_OK)
PlContractStatus pl_vnet_core_handle_frame(_Inout_ PlVNetCoreState* st,
                                           _In_reads_bytes_(in_len) const uint8_t* in_frame,
                                           size_t in_len,
                                           _Out_writes_bytes_to_(out_cap, *out_written) uint8_t* out_frame,
                                           size_t out_cap,
                                           _Out_ size_t* out_written);

#ifdef __cplusplus
}
#endif

#endif /* PL_VNET_H */
