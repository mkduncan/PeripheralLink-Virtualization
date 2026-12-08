#ifndef PL_VNET_H
#define PL_VNET_H

/*
 * PeripheralLink Virtual Network Adapter (NetAdapterCx) — Core State & Contract Bridge.
 * Uses RFC 9542 / IEEE 802 Locally Administered MAC (02-50-4C-xx-xx-xx) exclusively.
 * Build prerequisite: WDK 10.0.26100+ with NetAdapterCx 2.x.
 */

#include <stdint.h>
#include <stdbool.h>
#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PL_VNET_MIN_MTU      68u
#define PL_VNET_MAX_MTU      9000u
#define PL_VNET_SDDL_CONTROL "D:P(A;;GA;;;SY)(A;;GA;;;BA)" /* SYSTEM + Administrators only */

typedef struct PlVNetCoreState {
    uint64_t device_id;
    uint32_t generation;
    uint32_t event_seq;
    bool     link_up;
    bool     surprise_removed;
    uint32_t speed_mbps;
    uint32_t mtu;
    uint8_t  mac_addr[6];
    PlNetImpairmentPayload impairment;
    uint64_t tx_frames;
    uint64_t rx_frames;
    uint64_t dropped_frames;
    uint64_t completed_frames;
    uint64_t cancelled_requests;
} PlVNetCoreState;

void pl_vnet_core_init(PlVNetCoreState* st, uint64_t device_id, uint8_t mac_last_octet);
void pl_vnet_core_surprise_remove(PlVNetCoreState* st);
PlContractStatus pl_vnet_core_handle_frame(PlVNetCoreState* st,
                                           const uint8_t* in_frame,
                                           size_t in_len,
                                           uint8_t* out_frame,
                                           size_t out_cap,
                                           size_t* out_written);

#ifdef __cplusplus
}
#endif

#endif /* PL_VNET_H */
