#include "pl_vnet.h"
#include <string.h>

static void pl_vnet_dp_reset(_Inout_ PlVNetDatapath* dp) {
    memset(dp, 0, sizeof(*dp));
}

_Use_decl_annotations_
void pl_vnet_core_init(PlVNetCoreState* st, uint64_t device_id, uint8_t mac_last_octet) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->device_id = device_id;
    st->generation = 1u;
    st->link_up = true;
    st->speed_mbps = 1000u;
    st->mtu = 1500u;
    /* Locally Administered Unicast MAC: 02-50-4C-00-00-xx (IEEE 802 / RFC 9542 compliant) */
    st->mac_addr[0] = 0x02u;
    st->mac_addr[1] = 0x50u;
    st->mac_addr[2] = 0x4Cu;
    st->mac_addr[3] = 0x00u;
    st->mac_addr[4] = 0x00u;
    st->mac_addr[5] = mac_last_octet;
}

_Use_decl_annotations_
bool pl_vnet_mac_is_valid_local_unicast(const uint8_t mac[6]) {
    if (!mac) return false;
    if ((mac[0] & 0x01u) != 0u) return false; /* reject multicast/broadcast */
    if ((mac[0] & 0x02u) == 0u) return false; /* require locally administered */
    if (mac[0] == 0x02u && mac[1] == 0u && mac[2] == 0u &&
        mac[3] == 0u && mac[4] == 0u && mac[5] == 0u) {
        return false;
    }
    return true;
}

_Use_decl_annotations_
void pl_vnet_core_attach_datapath(PlVNetCoreState* st, PlVNetDatapath* dp) {
    if (!st) return;
    st->dp = dp;
    if (dp) {
        pl_vnet_dp_reset(dp);
    }
}

_Use_decl_annotations_
PlContractStatus pl_vnet_core_push_event(PlVNetCoreState* st,
                                         uint16_t family_id,
                                         uint16_t op_code,
                                         const uint8_t* data,
                                         size_t len) {
    PlVNetDatapath* dp;
    PlVNetEvent* ev;
    if (!st) return PL_CSTATUS_INVALID_ARG;
    dp = st->dp;
    if (!dp) return PL_CSTATUS_OK;
    if (len > PL_VNET_MAX_EVENT_PAYLOAD || (len > 0u && !data)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (dp->event_count >= PL_VNET_MAX_EVENTS) {
        /* Drop oldest unread notification so datapath producers never block. */
        dp->event_tail = (dp->event_tail + 1u) % PL_VNET_MAX_EVENTS;
        dp->event_count--;
    }
    ev = &dp->events[dp->event_head];
    ev->family_id = family_id;
    ev->op_code = op_code;
    ev->length = (uint32_t)len;
    if (len > 0u) {
        memcpy(ev->payload, data, len);
    }
    dp->event_head = (dp->event_head + 1u) % PL_VNET_MAX_EVENTS;
    dp->event_count++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vnet_core_pop_event_frame(PlVNetCoreState* st,
                                              uint64_t session_id,
                                              uint64_t request_id,
                                              uint8_t* out_frame,
                                              size_t out_cap,
                                              size_t* out_written) {
    PlVNetDatapath* dp;
    PlVNetEvent ev;
    PlContractHeader hdr;
    size_t needed;
    PlContractStatus enc;

    if (!st || !out_frame || !out_written) return PL_CSTATUS_INVALID_ARG;
    *out_written = 0u;
    dp = st->dp;
    if (!dp || dp->event_count == 0u) {
        return st->surprise_removed ? PL_CSTATUS_DEVICE_REMOVED : PL_CSTATUS_BUSY;
    }

    ev = dp->events[dp->event_tail];
    needed = PL_CONTRACT_HEADER_SIZE + (size_t)ev.length;
    if (out_cap < needed) {
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }

    pl_contract_header_init(&hdr, ev.family_id, ev.op_code, request_id, session_id, st->device_id);
    hdr.flags = PL_CFLAG_EVENT;
    hdr.device_generation = st->generation;
    hdr.event_seq = ++st->event_seq;
    hdr.status = PL_CSTATUS_OK;

    enc = pl_contract_encode_frame(
        &hdr, (ev.length > 0u) ? ev.payload : NULL, (size_t)ev.length,
        out_frame, out_cap, out_written);
    if (enc == PL_CSTATUS_OK) {
        dp->event_tail = (dp->event_tail + 1u) % PL_VNET_MAX_EVENTS;
        dp->event_count--;
    }
    return enc;
}

_Use_decl_annotations_
void pl_vnet_core_surprise_remove(PlVNetCoreState* st) {
    if (!st) return;
    st->surprise_removed = true;
    st->link_up = false;
    st->generation++;
    if (st->dp) {
        st->dp->tx_head = 0u;
        st->dp->tx_tail = 0u;
        st->dp->tx_count = 0u;
        st->dp->rx_head = 0u;
        st->dp->rx_tail = 0u;
        st->dp->rx_count = 0u;
        (void)pl_vnet_core_push_event(st, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, NULL, 0u);
    }
}

_Use_decl_annotations_
void pl_vnet_core_session_cleanup(PlVNetCoreState* st, uint64_t session_id) {
    if (!st) return;
    if (session_id != 0u && st->active_session_id != 0u && st->active_session_id != session_id) {
        return;
    }
    st->inject_next_io_error = false;
    if (session_id == 0u || st->active_session_id == session_id) {
        st->active_session_id = 0u;
    }
    if (st->dp) {
        st->dp->event_head = 0u;
        st->dp->event_tail = 0u;
        st->dp->event_count = 0u;
        st->dp->tx_head = 0u;
        st->dp->tx_tail = 0u;
        st->dp->tx_count = 0u;
    }
}

_Use_decl_annotations_
PlContractStatus pl_vnet_core_enqueue_tx(PlVNetCoreState* st,
                                         const uint8_t* frame,
                                         size_t len) {
    PlVNetDatapath* dp;
    PlVNetFrameSlot* slot;
    uint8_t ev_len_buf[4];

    if (!st || !frame) return PL_CSTATUS_INVALID_ARG;
    if (len == 0u || len > PL_VNET_MAX_FRAME_BYTES) return PL_CSTATUS_OVERFLOW;
    if (st->surprise_removed) return PL_CSTATUS_DEVICE_REMOVED;
    if (!st->link_up) {
        st->dropped_frames++;
        return PL_CSTATUS_DISCONNECTED;
    }
    dp = st->dp;
    if (!dp) {
        st->tx_frames++;
        return PL_CSTATUS_OK;
    }
    if (dp->tx_count >= PL_VNET_RING_SLOTS) {
        /* Drop oldest unread TX frame so guest TX rings never stall without a broker. */
        dp->tx_tail = (dp->tx_tail + 1u) % PL_VNET_RING_SLOTS;
        dp->tx_count--;
        st->tx_dropped_full++;
        st->dropped_frames++;
    }
    slot = &dp->tx_ring[dp->tx_head];
    slot->length = (uint32_t)len;
    memcpy(slot->data, frame, len);
    dp->tx_head = (dp->tx_head + 1u) % PL_VNET_RING_SLOTS;
    dp->tx_count++;
    st->tx_frames++;

    pl_le32_write(ev_len_buf, (uint32_t)len);
    (void)pl_vnet_core_push_event(st, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, ev_len_buf, sizeof(ev_len_buf));
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vnet_core_dequeue_rx(PlVNetCoreState* st,
                                         uint8_t* out,
                                         size_t cap,
                                         size_t* out_len) {
    PlVNetDatapath* dp;
    PlVNetFrameSlot* slot;
    size_t flen;

    if (!st || !out || !out_len) return PL_CSTATUS_INVALID_ARG;
    *out_len = 0u;
    if (st->surprise_removed) return PL_CSTATUS_DEVICE_REMOVED;
    dp = st->dp;
    if (!dp || dp->rx_count == 0u) return PL_CSTATUS_BUSY;

    slot = &dp->rx_ring[dp->rx_tail];
    flen = (size_t)slot->length;
    if (flen > PL_VNET_MAX_FRAME_BYTES) {
        dp->rx_tail = (dp->rx_tail + 1u) % PL_VNET_RING_SLOTS;
        dp->rx_count--;
        st->dropped_frames++;
        return PL_CSTATUS_OVERFLOW;
    }
    if (cap < flen) {
        /* Drop oversized RX frame so smaller subsequent frames can still be delivered. */
        dp->rx_tail = (dp->rx_tail + 1u) % PL_VNET_RING_SLOTS;
        dp->rx_count--;
        st->dropped_frames++;
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }
    if (flen > 0u) {
        memcpy(out, slot->data, flen);
    }
    dp->rx_tail = (dp->rx_tail + 1u) % PL_VNET_RING_SLOTS;
    dp->rx_count--;
    st->rx_delivered++;
    *out_len = flen;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vnet_core_handle_frame(PlVNetCoreState* st,
                                           const uint8_t* in_frame,
                                           size_t in_len,
                                           uint8_t* out_frame,
                                           size_t out_cap,
                                           size_t* out_written) {
    PlContractHeader req;
    const uint8_t* payload = NULL;
    size_t payload_len = 0u;
    PlContractStatus vst;
    PlContractHeader resp;
    uint8_t reply_buf[PL_VNET_MAX_PING_BYTES];
    const uint8_t* reply_ptr = reply_buf;
    size_t reply_len = 0u;
    bool pop_tx_after_encode = false;

    if (!st || !in_frame || !out_frame || !out_written) return PL_CSTATUS_INVALID_ARG;
    *out_written = 0u;

    vst = pl_contract_validate_frame(in_frame, in_len, &req, &payload, &payload_len);
    if (vst != PL_CSTATUS_OK) return vst;

    if (req.device_generation != 0u && req.device_generation != st->generation) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    if (req.session_id != 0u && st->active_session_id == 0u) {
        st->active_session_id = req.session_id;
    }

    pl_contract_header_init(&resp, req.family_id, req.op_code, req.request_id, req.session_id, st->device_id);
    resp.flags = PL_CFLAG_RESPONSE;
    resp.device_generation = st->generation;
    resp.event_seq = ++st->event_seq;

    if (req.family_id == PL_FAMILY_CONTROL) {
        switch (req.op_code) {
            case PL_OP_HELLO: {
                PlHelloPayload client_h, server_h, neg;
                PlContractStatus st2 = pl_hello_decode(payload, payload_len, &client_h);
                if (st2 == PL_CSTATUS_OK) {
                    server_h.min_major = PL_CONTRACT_VERSION_MAJOR;
                    server_h.max_major = PL_CONTRACT_VERSION_MAJOR;
                    server_h.preferred_minor = PL_CONTRACT_VERSION_MINOR;
                    server_h.reserved = 0u;
                    server_h.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
                    server_h.fidelity_level = 3u; /* V3: NetAdapterCx Virtual Ethernet */
                    server_h.capability_mask =
                        PL_CCAP_NETWORK | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS;
                    st2 = pl_contract_negotiate(&client_h, &server_h, &neg);
                    if (st2 == PL_CSTATUS_OK) {
                        st2 = pl_hello_encode(&neg, reply_buf, sizeof(reply_buf));
                        if (st2 == PL_CSTATUS_OK) {
                            reply_len = PL_HELLO_PAYLOAD_SIZE;
                        }
                    }
                }
                resp.status = st2;
                break;
            }
            case PL_OP_PING: {
                if (payload_len > sizeof(reply_buf)) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                } else {
                    if (payload_len > 0u && payload) {
                        memcpy(reply_buf, payload, payload_len);
                    }
                    reply_len = payload_len;
                    resp.status = PL_CSTATUS_OK;
                }
                break;
            }
            case PL_OP_CANCEL: {
                if (payload_len == 0u) {
                    st->cancelled_requests++;
                    resp.status = PL_CSTATUS_OK;
                } else {
                    PlCancelPayload cancel;
                    PlContractStatus st2 = pl_cancel_decode(payload, payload_len, &cancel);
                    if (st2 == PL_CSTATUS_OK) {
                        st->cancelled_requests++;
                    }
                    resp.status = st2;
                }
                break;
            }
            case PL_OP_SESSION_CLOSE: {
                pl_vnet_core_session_cleanup(st, req.session_id);
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_OP_FAULT_INJECT: {
                PlFaultInjectPayload fi;
                PlContractStatus st2 = pl_fault_inject_decode(payload, payload_len, &fi);
                if (st2 == PL_CSTATUS_OK) {
                    st->inject_next_io_error = (fi.fault_code == 1u && fi.probability_ppm > 0u);
                }
                resp.status = st2;
                break;
            }
            case PL_OP_DEVICE_REMOVE: {
                if (payload_len > 0u) {
                    PlDeviceRemoveReq rem;
                    PlContractStatus st2 = pl_device_remove_decode(payload, payload_len, &rem);
                    if (st2 != PL_CSTATUS_OK) {
                        resp.status = st2;
                        break;
                    }
                }
                pl_vnet_core_surprise_remove(st);
                resp.device_generation = st->generation;
                resp.status = PL_CSTATUS_OK;
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else if (req.family_id == PL_FAMILY_NETWORK) {
        if (st->surprise_removed) {
            resp.status = PL_CSTATUS_DEVICE_REMOVED;
        } else if (st->inject_next_io_error) {
            st->inject_next_io_error = false;
            resp.status = PL_CSTATUS_IO_ERROR;
        } else if (req.op_code == PL_NET_OP_SET_IMPAIRMENT) {
            PlNetImpairmentPayload imp;
            PlContractStatus dec = pl_net_impairment_decode(payload, payload_len, &imp);
            if (dec == PL_CSTATUS_OK) st->impairment = imp;
            resp.status = dec;
        } else if (req.op_code == PL_NET_OP_SET_LINK_STATE) {
            if (!payload || payload_len < 8u) {
                resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
            } else {
                uint32_t mtu = pl_le32_read(payload + 4u);
                if (mtu < PL_VNET_MIN_MTU || mtu > PL_VNET_MAX_MTU) {
                    resp.status = PL_CSTATUS_INVALID_ARG;
                } else {
                    st->link_up = (payload[0] != 0u);
                    st->mtu = mtu;
                    if (payload_len >= 12u) {
                        st->speed_mbps = pl_le32_read(payload + 8u);
                    }
                    resp.status = PL_CSTATUS_OK;
                }
            }
        } else if (req.op_code == PL_NET_OP_FRAME_TX) {
            if (payload_len == 0u) {
                /* Empty TX request pops the next queued guest-transmitted Ethernet frame for the broker. */
                PlVNetDatapath* dp = st->dp;
                if (dp && dp->tx_count > 0u) {
                    const PlVNetFrameSlot* slot = &dp->tx_ring[dp->tx_tail];
                    size_t flen = (size_t)slot->length;
                    if (flen > PL_VNET_MAX_FRAME_BYTES) {
                        dp->tx_tail = (dp->tx_tail + 1u) % PL_VNET_RING_SLOTS;
                        dp->tx_count--;
                        st->dropped_frames++;
                        resp.status = PL_CSTATUS_OVERFLOW;
                    } else if (out_cap < PL_CONTRACT_HEADER_SIZE + flen) {
                        return PL_CSTATUS_BUFFER_TOO_SMALL;
                    } else {
                        reply_ptr = slot->data;
                        reply_len = flen;
                        pop_tx_after_encode = true;
                        resp.status = PL_CSTATUS_OK;
                    }
                } else {
                    resp.status = PL_CSTATUS_OK;
                }
            } else if (payload_len > PL_VNET_MAX_FRAME_BYTES) {
                resp.status = PL_CSTATUS_OVERFLOW;
            } else if (!st->link_up) {
                st->dropped_frames++;
                resp.status = PL_CSTATUS_DISCONNECTED;
            } else {
                resp.status = pl_vnet_core_enqueue_tx(st, payload, payload_len);
            }
        } else if (req.op_code == PL_NET_OP_FRAME_RX) {
            if (payload_len > PL_VNET_MAX_FRAME_BYTES) {
                resp.status = PL_CSTATUS_OVERFLOW;
            } else if (!st->link_up) {
                st->dropped_frames++;
                resp.status = PL_CSTATUS_DISCONNECTED;
            } else if (st->dp && payload_len >= PL_VNET_MIN_ETH_FRAME && payload) {
                PlVNetDatapath* dp = st->dp;
                if (dp->rx_count >= PL_VNET_RING_SLOTS) {
                    st->rx_dropped_full++;
                    st->dropped_frames++;
                    resp.status = PL_CSTATUS_BUSY;
                } else {
                    PlVNetFrameSlot* slot = &dp->rx_ring[dp->rx_head];
                    slot->length = (uint32_t)payload_len;
                    /* Copy before pl_contract_encode_frame overwrites aliased METHOD_BUFFERED out_frame. */
                    memcpy(slot->data, payload, payload_len);
                    dp->rx_head = (dp->rx_head + 1u) % PL_VNET_RING_SLOTS;
                    dp->rx_count++;
                    st->rx_frames++;
                    resp.status = PL_CSTATUS_OK;
                }
            } else {
                st->rx_frames++;
                resp.status = PL_CSTATUS_OK;
            }
        } else {
            resp.status = PL_CSTATUS_UNSUPPORTED_OP;
        }
    } else {
        resp.status = PL_CSTATUS_UNSUPPORTED_OP;
    }

    st->completed_frames++;
    vst = pl_contract_encode_frame(&resp, (reply_len > 0u) ? reply_ptr : NULL, reply_len,
                                   out_frame, out_cap, out_written);
    if (vst == PL_CSTATUS_OK && pop_tx_after_encode && st->dp && st->dp->tx_count > 0u) {
        st->dp->tx_tail = (st->dp->tx_tail + 1u) % PL_VNET_RING_SLOTS;
        st->dp->tx_count--;
    }
    return vst;
}

#if defined(PL_BUILD_WDK_KMDF)
/*
 * Windows KMDF + NetAdapterCx 2.x Virtual Ethernet Adapter Entry Points.
 * Compiled when WDK 10.0.26100+ with NetAdapterCx is installed (`PL_BUILD_WDK_KMDF`).
 *
 * IRQL, Lock & Security Invariants:
 *   - Control plane lives on a separate WDF control device protected with
 *     `SDDL_DEVOBJ_SYS_ALL_ADM_ALL` (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`), with a
 *     monotonic NT device name (`\Device\PeripheralLinkNetCtl_<seq>`) and
 *     symbolic link `\DosDevices\PeripheralLinkNetCtl` so surprise-remove +
 *     restart never collides on an older open control handle.
 *   - `Datapath` is allocated from NonPagedPoolNx (`POOL_FLAG_NON_PAGED`, tag `'nLPu'`)
 *     to hold the bounded TX/RX Ethernet frame rings and event ring, and freed in
 *     `EvtDeviceDestroy` after the control device releases its adapter reference.
 *   - `Lock` is parented to `WDFDRIVER` so it stays valid across child disposal and
 *     `EvtDeviceCleanup`, and is deleted in `EvtDeviceDestroy`.
 *   - Adapter uses Locally Administered Unicast MAC (`02-50-4C-00-00-xx`) and
 *     never bridges onto physical NICs or adds routes.
 *   - Spinlocks are NEVER held across `NetAdapterSetLinkState`,
 *     `NetRxQueueNotifyMoreReceivedPacketsAvailable`, `WdfRequestCompleteWithInformation`,
 *     `WdfIoQueuePurgeSynchronously`, `WdfObjectDelete`, or `WdfDeviceSetFailed`.
 */
#include <ntddk.h>
#include <ntstrsafe.h>
#include <evntprov.h>
#include <wdf.h>
#include <wdmsec.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <initguid.h>

#define PL_VNET_POOL_TAG ((ULONG)'nLPu')

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E04} — PL_GUID_VNET_STR */
DEFINE_GUID(GUID_DEVINTERFACE_PL_VNET_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x04u);

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E14} — ETW Trace Provider (pl_vnet) */
DEFINE_GUID(GUID_PL_VNET_ETW_PROVIDER,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x14u);

typedef enum PL_VNET_TRACE_EVENT_ID {
    PL_VNET_TRACE_DRIVER    = 1,
    PL_VNET_TRACE_PNP_POWER = 2,
    PL_VNET_TRACE_SESSION   = 3,
    PL_VNET_TRACE_IOCTL     = 4,
    PL_VNET_TRACE_DATAPATH  = 5
} PL_VNET_TRACE_EVENT_ID;

typedef struct _PL_VNET_WDF_CTX {
    WDFSPINLOCK      Lock;
    NETADAPTER       Adapter;
    WDFDEVICE        ControlDevice;
    WDFQUEUE         PollQueue;
    BOOLEAN          PollQueueActive;
    BOOLEAN          InD0;
    NETPACKETQUEUE   RxQueue;
    BOOLEAN          RxQueueStarted;
    BOOLEAN          RxNotifyArmed;
    ULONG            PacketFilter;
    LONG             RxNotifyActive;
    KEVENT           RxNotifyDrainEvent;
    PlVNetDatapath*  Datapath;
    PlVNetCoreState  Core;
} PL_VNET_WDF_CTX, *PPL_VNET_WDF_CTX;

typedef struct _PL_VNET_CTL_CTX {
    WDFDEVICE AdapterDevice;
} PL_VNET_CTL_CTX, *PPL_VNET_CTL_CTX;

typedef struct _PL_VNET_ADAPTER_CTX {
    WDFDEVICE AdapterDevice;
} PL_VNET_ADAPTER_CTX, *PPL_VNET_ADAPTER_CTX;

typedef struct _PL_VNET_FILE_CTX {
    uint64_t SessionId;
} PL_VNET_FILE_CTX, *PPL_VNET_FILE_CTX;

typedef struct _PL_VNET_REQ_CTX {
    uint64_t RequestId;
    uint64_t SessionId;
} PL_VNET_REQ_CTX, *PPL_VNET_REQ_CTX;

typedef struct _PL_VNET_QUEUE_CTX {
    WDFDEVICE                  AdapterDevice;
    const NET_RING_COLLECTION* Rings;
    NET_EXTENSION              VirtualAddressExt;
} PL_VNET_QUEUE_CTX, *PPL_VNET_QUEUE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_WDF_CTX, PlVNetGetContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_CTL_CTX, PlVNetGetCtlContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_ADAPTER_CTX, PlVNetGetAdapterContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_FILE_CTX, PlVNetGetFileContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_REQ_CTX, PlVNetGetRequestContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_QUEUE_CTX, PlVNetGetQueueContext)

static REGHANDLE g_PlVNetEtwRegHandle = 0;
static volatile LONG g_PlVNetCtlSeq = 0;

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDriverContextCleanup;
static EVT_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE EvtDeviceReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY EvtDeviceD0Entry;
static EVT_WDF_DEVICE_D0_EXIT EvtDeviceD0Exit;
static EVT_WDF_DEVICE_QUERY_REMOVE EvtDeviceQueryRemove;
static EVT_WDF_DEVICE_QUERY_STOP EvtDeviceQueryStop;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL EvtDeviceSurpriseRemoval;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDeviceCleanup;
static EVT_WDF_OBJECT_CONTEXT_DESTROY EvtDeviceDestroy;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtCtlDeviceCleanup;
static EVT_WDF_DEVICE_FILE_CREATE EvtFileCreate;
static EVT_WDF_FILE_CLEANUP EvtFileCleanup;
static EVT_WDF_FILE_CLOSE EvtFileClose;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtCtlIoDeviceControl;
static EVT_NET_ADAPTER_CREATE_TXQUEUE EvtAdapterCreateTxQueue;
static EVT_NET_ADAPTER_CREATE_RXQUEUE EvtAdapterCreateRxQueue;
static EVT_NET_ADAPTER_SET_RECEIVE_FILTER EvtAdapterSetReceiveFilter;
static EVT_PACKET_QUEUE_ADVANCE EvtTxQueueAdvance;
static EVT_PACKET_QUEUE_ADVANCE EvtRxQueueAdvance;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED EvtTxQueueSetNotificationEnabled;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED EvtRxQueueSetNotificationEnabled;
static EVT_PACKET_QUEUE_CANCEL EvtTxQueueCancel;
static EVT_PACKET_QUEUE_CANCEL EvtRxQueueCancel;
static EVT_PACKET_QUEUE_START EvtRxQueueStart;
static EVT_PACKET_QUEUE_STOP EvtRxQueueStop;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtRxQueueCleanup;

static VOID PlVNetTraceEmit(USHORT EventId,
                            UCHAR Level,
                            uint64_t SessionId,
                            uint64_t RequestId,
                            uint64_t DeviceId,
                            uint32_t Generation,
                            uint32_t Code,
                            LONG Status) {
    EVENT_DESCRIPTOR desc;
    EVENT_DATA_DESCRIPTOR data[6];

    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "pl_vnet: ev=%u sid=%llu rid=%llu did=%llu gen=%u code=0x%08x st=0x%08x\n",
               (unsigned)EventId,
               (unsigned long long)SessionId,
               (unsigned long long)RequestId,
               (unsigned long long)DeviceId,
               (unsigned)Generation,
               (unsigned)Code,
               (unsigned)Status));

    if (g_PlVNetEtwRegHandle == 0) {
        return;
    }

    memset(&desc, 0, sizeof(desc));
    EventDescCreate(&desc, EventId, 0u, 0u, Level, 0u, 0u, 0x1ULL);
    memset(data, 0, sizeof(data));
    EventDataDescCreate(&data[0], &SessionId, sizeof(SessionId));
    EventDataDescCreate(&data[1], &RequestId, sizeof(RequestId));
    EventDataDescCreate(&data[2], &DeviceId, sizeof(DeviceId));
    EventDataDescCreate(&data[3], &Generation, sizeof(Generation));
    EventDataDescCreate(&data[4], &Code, sizeof(Code));
    EventDataDescCreate(&data[5], &Status, sizeof(Status));
    (void)EtwWrite(g_PlVNetEtwRegHandle, &desc, NULL, 6u, data);
}

static ULONG PlVNetCancelPollRequests(_In_ PPL_VNET_WDF_CTX ctx,
                                      _In_opt_ WDFFILEOBJECT MatchFileObject,
                                      uint64_t MatchRequestId,
                                      uint64_t MatchSessionId) {
    WDFQUEUE pollQueue = NULL;
    WDFREQUEST req = NULL;
    WDFREQUEST prevReq = NULL;
    ULONG cancelled = 0u;

    if (ctx->Lock == NULL) {
        return 0u;
    }

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->PollQueueActive) {
        pollQueue = ctx->PollQueue;
    }
    WdfSpinLockRelease(ctx->Lock);
    if (pollQueue == NULL) {
        return 0u;
    }

    for (;;) {
        NTSTATUS findSt = WdfIoQueueFindRequest(
            pollQueue, prevReq, MatchFileObject, NULL, &req);
        if (prevReq != NULL) {
            WdfObjectDereference(prevReq);
            prevReq = NULL;
        }
        if (findSt == STATUS_NO_MORE_ENTRIES || !NT_SUCCESS(findSt) || req == NULL) {
            break;
        }

        BOOLEAN match = TRUE;
        if (MatchRequestId != 0u || MatchSessionId != 0u) {
            PPL_VNET_REQ_CTX rctx = PlVNetGetRequestContext(req);
            if (MatchRequestId != 0u && rctx->RequestId != MatchRequestId) {
                match = FALSE;
            }
            if (MatchSessionId != 0u && rctx->SessionId != MatchSessionId) {
                match = FALSE;
            }
        }

        if (match) {
            WDFREQUEST retrieved = NULL;
            NTSTATUS retSt = WdfIoQueueRetrieveFoundRequest(pollQueue, req, &retrieved);
            WdfObjectDereference(req);
            if (NT_SUCCESS(retSt) && retrieved != NULL) {
                WdfRequestCompleteWithInformation(retrieved, STATUS_CANCELLED, 0u);
                cancelled++;
            }
            prevReq = NULL;
        } else {
            prevReq = req;
        }
    }

    return cancelled;
}

static VOID PlVNetDrainPollQueue(_In_ PPL_VNET_WDF_CTX ctx) {
    if (ctx->Lock == NULL) {
        return;
    }

    for (;;) {
        WDFQUEUE pollQueue = NULL;
        WDFREQUEST req = NULL;
        PVOID outBuf = NULL;
        size_t outLen = 0u;
        size_t written = 0u;
        PlContractStatus cst = PL_CSTATUS_BUSY;
        NTSTATUS st;

        WdfSpinLockAcquire(ctx->Lock);
        if (ctx->PollQueueActive && ctx->Core.dp != NULL && ctx->Core.dp->event_count > 0u) {
            pollQueue = ctx->PollQueue;
        }
        WdfSpinLockRelease(ctx->Lock);
        if (pollQueue == NULL) {
            break;
        }

        st = WdfIoQueueRetrieveNextRequest(pollQueue, &req);
        if (!NT_SUCCESS(st) || req == NULL) {
            break;
        }

        PPL_VNET_REQ_CTX rctx = PlVNetGetRequestContext(req);
        WDFFILEOBJECT fobj = WdfRequestGetFileObject(req);
        uint64_t sessId = rctx->SessionId;
        if (sessId == 0u && fobj != NULL) {
            sessId = PlVNetGetFileContext(fobj)->SessionId;
        }

        st = WdfRequestRetrieveOutputBuffer(req, PL_CONTRACT_HEADER_SIZE, &outBuf, &outLen);
        if (!NT_SUCCESS(st)) {
            WdfRequestCompleteWithInformation(req, st, 0u);
            continue;
        }

        WdfSpinLockAcquire(ctx->Lock);
        cst = pl_vnet_core_pop_event_frame(
            &ctx->Core, sessId, rctx->RequestId, (uint8_t*)outBuf, outLen, &written);
        if (cst == PL_CSTATUS_OK) {
            WdfSpinLockRelease(ctx->Lock);
            WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, written);
        } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
            WdfSpinLockRelease(ctx->Lock);
            WdfRequestCompleteWithInformation(req, STATUS_DEVICE_REMOVED, 0u);
        } else if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) {
            WdfSpinLockRelease(ctx->Lock);
            WdfRequestCompleteWithInformation(req, STATUS_BUFFER_TOO_SMALL, 0u);
        } else {
            /* Queue emptied concurrently: return retrieved request via WdfRequestRequeue. */
            if (!ctx->Core.surprise_removed && ctx->PollQueueActive && ctx->PollQueue == pollQueue) {
                st = WdfRequestRequeue(req);
                WdfSpinLockRelease(ctx->Lock);
                if (!NT_SUCCESS(st)) {
                    WdfRequestCompleteWithInformation(req, st, 0u);
                }
            } else {
                WdfSpinLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(req, STATUS_CANCELLED, 0u);
            }
            break;
        }
    }
}

static VOID PlVNetNotifyRxIfArmed(_In_ PPL_VNET_WDF_CTX ctx) {
    NETPACKETQUEUE rxQueue = NULL;

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->RxQueueStarted && ctx->RxQueue != NULL && ctx->RxNotifyArmed) {
        ctx->RxNotifyArmed = FALSE;
        ctx->RxNotifyActive++;
        KeClearEvent(&ctx->RxNotifyDrainEvent);
        rxQueue = ctx->RxQueue;
    }
    WdfSpinLockRelease(ctx->Lock);

    if (rxQueue != NULL) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQueue);
        WdfSpinLockAcquire(ctx->Lock);
        ctx->RxNotifyActive--;
        if (ctx->RxNotifyActive == 0) {
            KeSetEvent(&ctx->RxNotifyDrainEvent, IO_NO_INCREMENT, FALSE);
        }
        WdfSpinLockRelease(ctx->Lock);
    }
}

static VOID PlVNetDetachRxQueue(_In_ PPL_VNET_WDF_CTX ctx, _In_ NETPACKETQUEUE Queue, BOOLEAN WaitDrain) {
    BOOLEAN detached = FALSE;
    if (ctx->Lock == NULL) {
        return;
    }
    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->RxQueue == Queue) {
        ctx->RxQueue = NULL;
        ctx->RxQueueStarted = FALSE;
        ctx->RxNotifyArmed = FALSE;
        detached = TRUE;
    }
    WdfSpinLockRelease(ctx->Lock);

    if (detached && WaitDrain && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeWaitForSingleObject(&ctx->RxNotifyDrainEvent, Executive, KernelMode, FALSE, NULL);
    }
}

static VOID PlVNetApplyLinkState(NETADAPTER Adapter, bool LinkUp, uint32_t SpeedMbps) {
    NET_ADAPTER_LINK_STATE linkState;
    if (LinkUp) {
        ULONG64 linkBps = (ULONG64)SpeedMbps * 1000000ULL;
        if (linkBps == 0ULL) {
            linkBps = 1000000000ULL;
        }
        NET_ADAPTER_LINK_STATE_INIT(&linkState,
                                    linkBps,
                                    MediaConnectStateConnected,
                                    MediaDuplexStateFull,
                                    NetAdapterPauseFunctionTypeUnsupported,
                                    NetAdapterAutoNegotiationFlagNone);
    } else {
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&linkState);
    }
    NetAdapterSetLinkState(Adapter, &linkState);
}

static VOID PlVNetTeardownControlDevice(_In_ PPL_VNET_WDF_CTX ctx) {
    WDFDEVICE ctlDevice = NULL;
    WDFQUEUE pollQueue = NULL;

    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->PollQueueActive = FALSE;
        pollQueue = ctx->PollQueue;
        ctx->PollQueue = NULL;
        WdfSpinLockRelease(ctx->Lock);
    }

    ctlDevice = (WDFDEVICE)InterlockedExchangePointer((PVOID volatile*)&ctx->ControlDevice, NULL);
    if (ctlDevice != NULL) {
        if (pollQueue != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
            WdfIoQueuePurgeSynchronously(pollQueue);
        }
        WdfObjectDelete(ctlDevice);
    }
}

/*
 * NetAdapterCx datapath handlers:
 *   - TX: reassemble non-ignored packets via NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME
 *     into ctx->Datapath->tx_ring, always advancing rings so guest TX never stalls when
 *     no broker is attached. Packet/fragment fields on TX remain strictly read-only.
 *   - RX: dequeue frames from ctx->Datapath->rx_ring into system-managed fragment virtual
 *     addresses, advancing BeginIndex and keeping NextIndex == BeginIndex.
 */
_Use_decl_annotations_
static VOID EvtTxQueueAdvance(NETPACKETQUEUE PacketQueue) {
    PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(PacketQueue);
    const NET_RING_COLLECTION* rings = qCtx->Rings;
    PPL_VNET_WDF_CTX ctx;
    NET_RING* pr;
    NET_RING* fr;
    UINT32 idx;
    BOOLEAN enqueuedAny = FALSE;

    if (rings == NULL || qCtx->AdapterDevice == NULL) {
        return;
    }
    ctx = PlVNetGetContext(qCtx->AdapterDevice);
    pr = NetRingCollectionGetPacketRing(rings);
    fr = NetRingCollectionGetFragmentRing(rings);
    idx = pr->BeginIndex;

    while (idx != pr->EndIndex) {
        const NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, idx);
        if (!pkt->Ignore && pkt->FragmentCount > 0u) {
            if (ctx->Lock != NULL) {
                WdfSpinLockAcquire(ctx->Lock);
                if (ctx->Datapath != NULL && ctx->Core.link_up && !ctx->Core.surprise_removed) {
                    size_t total = 0u;
                    BOOLEAN tooBig = FALSE;
                    UINT32 fIdx = pkt->FragmentIndex;
                    UINT16 fCount = pkt->FragmentCount;
                    for (UINT16 fi = 0u; fi < fCount; ++fi) {
                        const NET_FRAGMENT* frag = NetRingGetFragmentAtIndex(fr, fIdx);
                        const NET_FRAGMENT_VIRTUAL_ADDRESS* va =
                            NetExtensionGetFragmentVirtualAddress(&qCtx->VirtualAddressExt, fIdx);
                        size_t flen = (size_t)frag->ValidLength;
                        if (va == NULL || va->VirtualAddress == NULL ||
                            flen > PL_VNET_MAX_FRAME_BYTES - total) {
                            tooBig = TRUE;
                            break;
                        }
                        if (flen > 0u) {
                            memcpy(ctx->Datapath->scratch_tx + total,
                                   (const uint8_t*)va->VirtualAddress + (size_t)frag->Offset,
                                   flen);
                            total += flen;
                        }
                        fIdx = NetRingIncrementIndex(fr, fIdx);
                    }
                    if (!tooBig && total >= PL_VNET_MIN_ETH_FRAME) {
                        if (pl_vnet_core_enqueue_tx(&ctx->Core, ctx->Datapath->scratch_tx, total) == PL_CSTATUS_OK) {
                            enqueuedAny = TRUE;
                        }
                    } else if (tooBig) {
                        ctx->Core.dropped_frames++;
                    }
                }
                WdfSpinLockRelease(ctx->Lock);
            }
            fr->BeginIndex = NetRingAdvanceIndex(fr, pkt->FragmentIndex, (INT32)pkt->FragmentCount);
        }
        idx = NetRingIncrementIndex(pr, idx);
    }
    pr->BeginIndex = pr->EndIndex;
    pr->NextIndex = pr->EndIndex;
    fr->BeginIndex = fr->EndIndex;
    fr->NextIndex = fr->EndIndex;

    if (enqueuedAny) {
        PlVNetDrainPollQueue(ctx);
    }
}

_Use_decl_annotations_
static VOID EvtRxQueueAdvance(NETPACKETQUEUE PacketQueue) {
    PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(PacketQueue);
    const NET_RING_COLLECTION* rings = qCtx->Rings;
    PPL_VNET_WDF_CTX ctx;
    NET_RING* pr;
    NET_RING* fr;

    if (rings == NULL || qCtx->AdapterDevice == NULL) {
        return;
    }
    ctx = PlVNetGetContext(qCtx->AdapterDevice);
    if (ctx->Lock == NULL) {
        return;
    }

    pr = NetRingCollectionGetPacketRing(rings);
    fr = NetRingCollectionGetFragmentRing(rings);

    WdfSpinLockAcquire(ctx->Lock);
    while (pr->BeginIndex != pr->EndIndex &&
           fr->BeginIndex != fr->EndIndex &&
           ctx->Datapath != NULL &&
           ctx->Datapath->rx_count > 0u &&
           !ctx->Core.surprise_removed) {
        UINT32 pIdx = pr->BeginIndex;
        UINT32 fIdx = fr->BeginIndex;
        NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pIdx);
        NET_FRAGMENT* frag = NetRingGetFragmentAtIndex(fr, fIdx);
        const NET_FRAGMENT_VIRTUAL_ADDRESS* va =
            NetExtensionGetFragmentVirtualAddress(&qCtx->VirtualAddressExt, fIdx);
        size_t frameLen = 0u;
        PlContractStatus dst;

        if (va == NULL || va->VirtualAddress == NULL || frag->Capacity == 0u) {
            break;
        }

        dst = pl_vnet_core_dequeue_rx(
            &ctx->Core, (uint8_t*)va->VirtualAddress, (size_t)frag->Capacity, &frameLen);
        if (dst == PL_CSTATUS_BUSY || dst == PL_CSTATUS_DEVICE_REMOVED) {
            break;
        }
        if (dst != PL_CSTATUS_OK || frameLen < PL_VNET_MIN_ETH_FRAME) {
            /* Undersized/oversized frame was already dropped by dequeue_rx; try next. */
            continue;
        }

        frag->Offset = 0u;
        frag->ValidLength = (UINT64)frameLen;
        pkt->FragmentIndex = fIdx;
        pkt->FragmentCount = 1u;
        pkt->Ignore = 0u;
        memset(&pkt->Layout, 0, sizeof(pkt->Layout));
        pkt->Layout.Layer2Type = NetPacketLayer2TypeEthernet;
        pkt->Layout.Layer2HeaderLength = 14u;

        fr->BeginIndex = NetRingIncrementIndex(fr, fIdx);
        fr->NextIndex = fr->BeginIndex;
        pr->BeginIndex = NetRingIncrementIndex(pr, pIdx);
        pr->NextIndex = pr->BeginIndex;
    }
    WdfSpinLockRelease(ctx->Lock);
}

_Use_decl_annotations_
static VOID EvtTxQueueSetNotificationEnabled(NETPACKETQUEUE PacketQueue, BOOLEAN NotificationEnabled) {
    UNREFERENCED_PARAMETER(PacketQueue);
    UNREFERENCED_PARAMETER(NotificationEnabled);
}

_Use_decl_annotations_
static VOID EvtRxQueueSetNotificationEnabled(NETPACKETQUEUE PacketQueue, BOOLEAN NotificationEnabled) {
    PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(PacketQueue);
    PPL_VNET_WDF_CTX ctx;
    BOOLEAN notifyNow = FALSE;

    if (qCtx->AdapterDevice == NULL) {
        return;
    }
    ctx = PlVNetGetContext(qCtx->AdapterDevice);
    if (ctx->Lock == NULL) {
        return;
    }

    WdfSpinLockAcquire(ctx->Lock);
    ctx->RxNotifyArmed = NotificationEnabled;
    if (NotificationEnabled && ctx->Datapath != NULL && ctx->Datapath->rx_count > 0u) {
        notifyNow = TRUE;
    }
    WdfSpinLockRelease(ctx->Lock);

    if (notifyNow) {
        PlVNetNotifyRxIfArmed(ctx);
    }
}

_Use_decl_annotations_
static VOID EvtTxQueueCancel(NETPACKETQUEUE PacketQueue) {
    UNREFERENCED_PARAMETER(PacketQueue);
}

_Use_decl_annotations_
static VOID EvtRxQueueCancel(NETPACKETQUEUE PacketQueue) {
    const NET_RING_COLLECTION* rings = PlVNetGetQueueContext(PacketQueue)->Rings;
    NET_RING* pr;
    NET_RING* fr;
    if (rings == NULL) {
        return;
    }
    pr = NetRingCollectionGetPacketRing(rings);
    fr = NetRingCollectionGetFragmentRing(rings);
    while (pr->BeginIndex != pr->EndIndex) {
        NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        pkt->Ignore = 1u;
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
    pr->NextIndex = pr->BeginIndex;
    fr->BeginIndex = fr->EndIndex;
    fr->NextIndex = fr->EndIndex;
}

_Use_decl_annotations_
static VOID EvtRxQueueStart(NETPACKETQUEUE PacketQueue) {
    PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(PacketQueue);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(qCtx->AdapterDevice);
    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->RxQueue = PacketQueue;
        ctx->RxQueueStarted = TRUE;
        WdfSpinLockRelease(ctx->Lock);
    }
    PlVNetTraceEmit(PL_VNET_TRACE_DATAPATH, 4u, 0u, 0u, 1u, 0u, 0x0100u, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtRxQueueStop(NETPACKETQUEUE PacketQueue) {
    PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(PacketQueue);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(qCtx->AdapterDevice);
    PlVNetDetachRxQueue(ctx, PacketQueue, TRUE);
    PlVNetTraceEmit(PL_VNET_TRACE_DATAPATH, 4u, 0u, 0u, 1u, 0u, 0x0101u, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtRxQueueCleanup(WDFOBJECT QueueObject) {
    NETPACKETQUEUE queue = (NETPACKETQUEUE)QueueObject;
    PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(queue);
    if (qCtx->AdapterDevice != NULL) {
        PPL_VNET_WDF_CTX ctx = PlVNetGetContext(qCtx->AdapterDevice);
        PlVNetDetachRxQueue(ctx, queue, FALSE);
    }
}

_Use_decl_annotations_
static NTSTATUS EvtAdapterCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT* TxQueueInit) {
    WDFDEVICE device = PlVNetGetAdapterContext(Adapter)->AdapterDevice;
    NET_PACKET_QUEUE_CONFIG qCfg;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    NETPACKETQUEUE txQueue = NULL;
    NET_EXTENSION_QUERY extQuery;
    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(&qCfg,
                                 EvtTxQueueAdvance,
                                 EvtTxQueueSetNotificationEnabled,
                                 EvtTxQueueCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, PL_VNET_QUEUE_CTX);
    status = NetTxQueueCreate(TxQueueInit, &qAttrs, &qCfg, &txQueue);
    if (NT_SUCCESS(status)) {
        PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(txQueue);
        qCtx->AdapterDevice = device;
        qCtx->Rings = NetTxQueueGetRingCollection(txQueue);
        NET_EXTENSION_QUERY_INIT(&extQuery,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                                 NetExtensionTypeFragment);
        NetTxQueueGetExtension(txQueue, &extQuery, &qCtx->VirtualAddressExt);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS EvtAdapterCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT* RxQueueInit) {
    WDFDEVICE device = PlVNetGetAdapterContext(Adapter)->AdapterDevice;
    NET_PACKET_QUEUE_CONFIG qCfg;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    NETPACKETQUEUE rxQueue = NULL;
    NET_EXTENSION_QUERY extQuery;
    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(&qCfg,
                                 EvtRxQueueAdvance,
                                 EvtRxQueueSetNotificationEnabled,
                                 EvtRxQueueCancel);
    qCfg.EvtStart = EvtRxQueueStart;
    qCfg.EvtStop = EvtRxQueueStop;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, PL_VNET_QUEUE_CTX);
    qAttrs.EvtCleanupCallback = EvtRxQueueCleanup;
    status = NetRxQueueCreate(RxQueueInit, &qAttrs, &qCfg, &rxQueue);
    if (NT_SUCCESS(status)) {
        PPL_VNET_QUEUE_CTX qCtx = PlVNetGetQueueContext(rxQueue);
        qCtx->AdapterDevice = device;
        qCtx->Rings = NetRxQueueGetRingCollection(rxQueue);
        NET_EXTENSION_QUERY_INIT(&extQuery,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                                 NetExtensionTypeFragment);
        NetRxQueueGetExtension(rxQueue, &extQuery, &qCtx->VirtualAddressExt);
    }
    return status;
}

_Use_decl_annotations_
static VOID EvtFileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject) {
    PPL_VNET_CTL_CTX ctlCtx = PlVNetGetCtlContext(Device);
    if (FileObject != NULL) {
        PlVNetGetFileContext(FileObject)->SessionId = 0u;
    }
    if (ctlCtx->AdapterDevice == NULL) {
        WdfRequestComplete(Request, STATUS_DEVICE_REMOVED);
        return;
    }
    {
        PPL_VNET_WDF_CTX ctx = PlVNetGetContext(ctlCtx->AdapterDevice);
        uint32_t gen = 0u;
        uint64_t did = 1u;
        if (ctx->Lock != NULL) {
            WdfSpinLockAcquire(ctx->Lock);
            gen = ctx->Core.generation;
            did = ctx->Core.device_id;
            WdfSpinLockRelease(ctx->Lock);
        }
        PlVNetTraceEmit(PL_VNET_TRACE_SESSION, 4u, 0u, 0u, did, gen, 0x0001u, STATUS_SUCCESS);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtFileCleanup(WDFFILEOBJECT FileObject) {
    if (FileObject == NULL) {
        return;
    }
    WDFDEVICE ctlDevice = WdfFileObjectGetDevice(FileObject);
    PPL_VNET_CTL_CTX ctlCtx = PlVNetGetCtlContext(ctlDevice);
    WDFDEVICE adapterDevice = ctlCtx->AdapterDevice;
    uint64_t sessId = PlVNetGetFileContext(FileObject)->SessionId;
    ULONG cancelled = 0u;

    if (adapterDevice == NULL) {
        return;
    }
    {
        PPL_VNET_WDF_CTX ctx = PlVNetGetContext(adapterDevice);
        cancelled = PlVNetCancelPollRequests(ctx, FileObject, 0u, 0u);
        if (ctx->Lock != NULL) {
            WdfSpinLockAcquire(ctx->Lock);
            pl_vnet_core_session_cleanup(&ctx->Core, sessId);
            ctx->Core.cancelled_requests += cancelled;
            WdfSpinLockRelease(ctx->Lock);
        }
    }
    PlVNetTraceEmit(PL_VNET_TRACE_SESSION, 4u, sessId, cancelled, 1u, 0u, 0x0002u, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtFileClose(WDFFILEOBJECT FileObject) {
    uint64_t sessId = 0u;
    if (FileObject != NULL) {
        sessId = PlVNetGetFileContext(FileObject)->SessionId;
    }
    PlVNetTraceEmit(PL_VNET_TRACE_SESSION, 4u, sessId, 0u, 1u, 0u, 0x0003u, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtCtlIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                  size_t OutputBufferLength, size_t InputBufferLength,
                                  ULONG IoControlCode) {
    WDFDEVICE ctlDevice = WdfIoQueueGetDevice(Queue);
    PPL_VNET_CTL_CTX ctlCtx = PlVNetGetCtlContext(ctlDevice);
    WDFDEVICE adapterDevice = ctlCtx->AdapterDevice;
    PPL_VNET_WDF_CTX ctx;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0u;

    if (adapterDevice == NULL) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
        return;
    }
    ctx = PlVNetGetContext(adapterDevice);
    if (ctx->Lock == NULL) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
        return;
    }

    if (IoControlCode == IOCTL_PL_TRANSACT) {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        PlContractHeader reqHdr;
        PlContractHeader respHdr;
        PlCancelPayload cancelPay;
        PlDeviceRemoveReq removeReq;
        const uint8_t* reqPay = NULL;
        size_t reqPayLen = 0u;
        bool reqValid = false;
        bool hasCancelPay = false;
        bool hasSurpriseRemoveFlag = false;
        bool applyLink = false;
        bool notifyRx = false;
        bool drainPoll = false;
        bool triggerSurpriseRemoval = false;
        bool linkUp = false;
        uint32_t speedMbps = 0u;
        uint64_t cancelTargetReqId = 0u;
        uint64_t closeSessId = 0u;
        NETADAPTER adapter = NULL;

        memset(&reqHdr, 0, sizeof(reqHdr));
        memset(&respHdr, 0, sizeof(respHdr));
        memset(&cancelPay, 0, sizeof(cancelPay));
        memset(&removeReq, 0, sizeof(removeReq));

        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status)) {
            PlContractStatus cst;
            WDFFILEOBJECT fobj = WdfRequestGetFileObject(Request);

            /* Validate incoming request BEFORE pl_vnet_core_handle_frame overwrites aliased METHOD_BUFFERED buffer. */
            reqValid = (pl_contract_validate_frame(
                (const uint8_t*)inBuf, InputBufferLength, &reqHdr, &reqPay, &reqPayLen) == PL_CSTATUS_OK);
            if (reqValid) {
                if (fobj != NULL && reqHdr.session_id != 0u) {
                    PlVNetGetFileContext(fobj)->SessionId = reqHdr.session_id;
                }
                if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_CANCEL &&
                    reqPay != NULL && reqPayLen == PL_CANCEL_PAYLOAD_SIZE) {
                    if (pl_cancel_decode(reqPay, reqPayLen, &cancelPay) == PL_CSTATUS_OK) {
                        hasCancelPay = true;
                        cancelTargetReqId = cancelPay.target_request_id;
                    }
                } else if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_SESSION_CLOSE) {
                    closeSessId = reqHdr.session_id;
                } else if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_DEVICE_REMOVE &&
                           reqPay != NULL && reqPayLen == PL_DEVICE_REMOVE_SIZE) {
                    if (pl_device_remove_decode(reqPay, reqPayLen, &removeReq) == PL_CSTATUS_OK &&
                        (removeReq.flags & PL_DEVICE_REMOVE_FLAG_SURPRISE) != 0u) {
                        hasSurpriseRemoveFlag = true;
                    }
                }
            }

            WdfSpinLockAcquire(ctx->Lock);
            cst = pl_vnet_core_handle_frame(&ctx->Core,
                                            (const uint8_t*)inBuf, InputBufferLength,
                                            (uint8_t*)outBuf, OutputBufferLength,
                                            &bytesReturned);
            if (cst == PL_CSTATUS_OK && reqValid &&
                pl_contract_decode_header((const uint8_t*)outBuf, bytesReturned, &respHdr) == PL_CSTATUS_OK &&
                respHdr.status == PL_CSTATUS_OK) {
                if (reqHdr.family_id == PL_FAMILY_NETWORK) {
                    if (reqHdr.op_code == PL_NET_OP_SET_LINK_STATE && ctx->Adapter != NULL) {
                        applyLink = true;
                        linkUp = ctx->Core.link_up;
                        speedMbps = ctx->Core.speed_mbps;
                        adapter = ctx->Adapter;
                    } else if (reqHdr.op_code == PL_NET_OP_FRAME_RX) {
                        notifyRx = true;
                    } else if (reqHdr.op_code == PL_NET_OP_FRAME_TX && reqPayLen > 0u) {
                        drainPoll = true;
                    }
                } else if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_DEVICE_REMOVE) {
                    drainPoll = true;
                    if (ctx->Adapter != NULL) {
                        applyLink = true;
                        linkUp = false;
                        speedMbps = 0u;
                        adapter = ctx->Adapter;
                    }
                    if (hasSurpriseRemoveFlag) {
                        triggerSurpriseRemoval = true;
                    }
                }
            }
            WdfSpinLockRelease(ctx->Lock);

            if (reqValid && reqHdr.family_id == PL_FAMILY_CONTROL && cst == PL_CSTATUS_OK) {
                if (reqHdr.op_code == PL_OP_CANCEL) {
                    (void)PlVNetCancelPollRequests(
                        ctx, hasCancelPay ? NULL : fobj,
                        hasCancelPay ? cancelTargetReqId : 0u, 0u);
                } else if (reqHdr.op_code == PL_OP_SESSION_CLOSE) {
                    (void)PlVNetCancelPollRequests(ctx, fobj, 0u, closeSessId);
                } else if (reqHdr.op_code == PL_OP_DEVICE_REMOVE) {
                    PlVNetDrainPollQueue(ctx);
                    (void)PlVNetCancelPollRequests(ctx, NULL, 0u, 0u);
                    drainPoll = false;
                }
            }

            if (drainPoll) {
                PlVNetDrainPollQueue(ctx);
            }
            if (notifyRx) {
                PlVNetNotifyRxIfArmed(ctx);
            }
            if (applyLink && adapter != NULL) {
                PlVNetApplyLinkState(adapter, linkUp, speedMbps);
            }

            if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
                status = STATUS_DEVICE_REMOVED;
            } else if (cst == PL_CSTATUS_OK) {
                status = STATUS_SUCCESS;
            } else {
                status = STATUS_INVALID_PARAMETER;
            }

            PlVNetTraceEmit(PL_VNET_TRACE_IOCTL, 4u,
                            reqValid ? reqHdr.session_id : 0u,
                            reqValid ? reqHdr.request_id : 0u,
                            1u,
                            respHdr.device_generation,
                            ((ULONG)reqHdr.family_id << 16) | reqHdr.op_code,
                            status);

            WdfRequestCompleteWithInformation(Request, status, bytesReturned);
            if (triggerSurpriseRemoval) {
                PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 3u, reqHdr.session_id, reqHdr.request_id,
                                1u, respHdr.device_generation, PL_OP_DEVICE_REMOVE, STATUS_SUCCESS);
                WdfDeviceSetFailed(adapterDevice, WdfDeviceFailedAttemptRestart);
            }
            return;
        }
    } else if (IoControlCode == IOCTL_PL_POLL_EVENT) {
        PVOID outBuf = NULL;
        PVOID inBuf = NULL;
        size_t inLen = 0u;
        PlContractHeader reqHdr;
        uint64_t sessId = 0u;
        uint64_t reqId = 0u;
        WDFFILEOBJECT fobj = WdfRequestGetFileObject(Request);
        PPL_VNET_REQ_CTX rctx = PlVNetGetRequestContext(Request);

        memset(&reqHdr, 0, sizeof(reqHdr));
        if (fobj != NULL) {
            sessId = PlVNetGetFileContext(fobj)->SessionId;
        }
        if (InputBufferLength > 0u) {
            status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, &inLen);
            if (!NT_SUCCESS(status) ||
                pl_contract_validate_frame((const uint8_t*)inBuf, inLen, &reqHdr, NULL, NULL) != PL_CSTATUS_OK) {
                WdfRequestCompleteWithInformation(Request, STATUS_INVALID_PARAMETER, 0u);
                return;
            }
            reqId = reqHdr.request_id;
            if (reqHdr.session_id != 0u) {
                sessId = reqHdr.session_id;
                if (fobj != NULL) {
                    PlVNetGetFileContext(fobj)->SessionId = sessId;
                }
            }
        }
        rctx->RequestId = reqId;
        rctx->SessionId = sessId;

        status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        if (NT_SUCCESS(status)) {
            WdfSpinLockAcquire(ctx->Lock);
            if (!ctx->PollQueueActive || ctx->PollQueue == NULL || ctx->Core.dp == NULL) {
                WdfSpinLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
                return;
            }
            if (ctx->Core.dp->event_count > 0u) {
                PlContractStatus cst = pl_vnet_core_pop_event_frame(
                    &ctx->Core, sessId, reqId, (uint8_t*)outBuf, OutputBufferLength, &bytesReturned);
                WdfSpinLockRelease(ctx->Lock);
                status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS
                    : (cst == PL_CSTATUS_BUFFER_TOO_SMALL ? STATUS_BUFFER_TOO_SMALL : STATUS_DEVICE_REMOVED);
                WdfRequestCompleteWithInformation(Request, status, bytesReturned);
                return;
            }
            if (ctx->Core.surprise_removed) {
                WdfSpinLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
                return;
            }
            status = WdfRequestForwardToIoQueue(Request, ctx->PollQueue);
            WdfSpinLockRelease(ctx->Lock);
            if (NT_SUCCESS(status)) {
                PlVNetTraceEmit(PL_VNET_TRACE_IOCTL, 4u, sessId, reqId, 1u, 0u,
                                IOCTL_PL_POLL_EVENT, STATUS_PENDING);
                return;
            }
        }
    } else if (IoControlCode == IOCTL_PL_CANCEL_ALL) {
        WDFFILEOBJECT fobj = WdfRequestGetFileObject(Request);
        PlContractHeader reqHdr;
        const uint8_t* reqPay = NULL;
        size_t reqPayLen = 0u;
        bool hasReqFrame = false;
        uint64_t sessId = 0u;
        ULONG cancelled = 0u;

        memset(&reqHdr, 0, sizeof(reqHdr));
        if (fobj != NULL) {
            sessId = PlVNetGetFileContext(fobj)->SessionId;
        }
        if (InputBufferLength > 0u) {
            PVOID inBuf = NULL;
            size_t inLen = 0u;
            status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, &inLen);
            if (!NT_SUCCESS(status) ||
                pl_contract_validate_frame((const uint8_t*)inBuf, inLen, &reqHdr, &reqPay, &reqPayLen) != PL_CSTATUS_OK) {
                WdfRequestCompleteWithInformation(Request, STATUS_INVALID_PARAMETER, 0u);
                return;
            }
            hasReqFrame = true;
            if (reqHdr.session_id != 0u) {
                sessId = reqHdr.session_id;
            }
        }

        cancelled = PlVNetCancelPollRequests(ctx, hasReqFrame ? NULL : fobj, 0u, hasReqFrame ? sessId : 0u);
        uint32_t gen = 1u;
        uint64_t did = 1u;
        WdfSpinLockAcquire(ctx->Lock);
        ctx->Core.cancelled_requests += cancelled;
        gen = ctx->Core.generation;
        did = ctx->Core.device_id;
        WdfSpinLockRelease(ctx->Lock);

        status = STATUS_SUCCESS;
        if (hasReqFrame && OutputBufferLength >= PL_CONTRACT_HEADER_SIZE + 4u) {
            PVOID outBuf = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE + 4u, &outBuf, NULL))) {
                PlContractHeader resp;
                uint8_t cntBuf[4];
                memset(&resp, 0, sizeof(resp));
                pl_le32_write(cntBuf, (uint32_t)cancelled);
                pl_contract_header_init(&resp, reqHdr.family_id, reqHdr.op_code,
                                        reqHdr.request_id, sessId, did);
                resp.flags = PL_CFLAG_RESPONSE;
                resp.device_generation = gen;
                resp.status = PL_CSTATUS_OK;
                if (pl_contract_encode_frame(&resp, cntBuf, 4u, (uint8_t*)outBuf, OutputBufferLength, &bytesReturned) != PL_CSTATUS_OK) {
                    status = STATUS_BUFFER_TOO_SMALL;
                    bytesReturned = 0u;
                }
            }
        } else if (!hasReqFrame && OutputBufferLength >= 4u) {
            PVOID outBuf = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, 4u, &outBuf, NULL))) {
                pl_le32_write((uint8_t*)outBuf, (uint32_t)cancelled);
                bytesReturned = 4u;
            }
        }
        PlVNetTraceEmit(PL_VNET_TRACE_IOCTL, 4u, sessId, cancelled, did, gen, IOCTL_PL_CANCEL_ALL, status);
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static VOID EvtAdapterSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER ReceiveFilter) {
    WDFDEVICE device = PlVNetGetAdapterContext(Adapter)->AdapterDevice;
    if (device != NULL) {
        PPL_VNET_WDF_CTX ctx = PlVNetGetContext(device);
        ULONG flags = (ULONG)NetReceiveFilterGetPacketFilter(ReceiveFilter);
        if (ctx->Lock != NULL) {
            WdfSpinLockAcquire(ctx->Lock);
            ctx->PacketFilter = flags;
            WdfSpinLockRelease(ctx->Lock);
        }
        PlVNetTraceEmit(PL_VNET_TRACE_DATAPATH, 4u, 0u, 0u, 1u, 0u, flags, STATUS_SUCCESS);
    }
}

_Use_decl_annotations_
static NTSTATUS EvtDevicePrepareHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesRaw,
                                         WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCaps;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES rxFilterCaps;
    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NET_ADAPTER_LINK_LAYER_ADDRESS permMac;
    NET_ADAPTER_LINK_LAYER_ADDRESS curMac;
    NETCONFIGURATION netCfg = NULL;
    uint32_t mtu;
    bool linkUp;
    uint32_t speedMbps;
    NTSTATUS status;

    WdfSpinLockAcquire(ctx->Lock);
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&permMac, 6u, ctx->Core.mac_addr);
    curMac = permMac;
    mtu = ctx->Core.mtu;
    linkUp = ctx->Core.link_up;
    speedMbps = ctx->Core.speed_mbps;
    WdfSpinLockRelease(ctx->Lock);

    if (NT_SUCCESS(NetAdapterOpenConfiguration(ctx->Adapter, WDF_NO_OBJECT_ATTRIBUTES, &netCfg))) {
        NET_ADAPTER_LINK_LAYER_ADDRESS overrideMac;
        if (NT_SUCCESS(NetConfigurationQueryLinkLayerAddress(netCfg, &overrideMac)) &&
            overrideMac.Length == 6u &&
            pl_vnet_mac_is_valid_local_unicast(overrideMac.Address)) {
            WdfSpinLockAcquire(ctx->Lock);
            memcpy(ctx->Core.mac_addr, overrideMac.Address, 6u);
            WdfSpinLockRelease(ctx->Lock);
            NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&curMac, 6u, overrideMac.Address);
        }
        NetConfigurationClose(netCfg);
    }

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCaps, 1000000000ULL, 1000000000ULL);
    NetAdapterSetLinkLayerCapabilities(ctx->Adapter, &linkCaps);
    NetAdapterSetLinkLayerMtuSize(ctx->Adapter, mtu);
    NetAdapterSetPermanentLinkLayerAddress(ctx->Adapter, &permMac);
    NetAdapterSetCurrentLinkLayerAddress(ctx->Adapter, &curMac);
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&rxFilterCaps, EvtAdapterSetReceiveFilter);
    rxFilterCaps.SupportedPacketFilters = (NET_PACKET_FILTER_FLAGS)(
        NetPacketFilterFlagDirected |
        NetPacketFilterFlagMulticast |
        NetPacketFilterFlagAllMulticast |
        NetPacketFilterFlagBroadcast |
        NetPacketFilterFlagPromiscuous);
    rxFilterCaps.MaximumMulticastAddresses = 32u;
    NetAdapterSetReceiveFilterCapabilities(ctx->Adapter, &rxFilterCaps);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 1u);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, (SIZE_T)(mtu + 22u), 1u);
    NetAdapterSetDataPathCapabilities(ctx->Adapter, &txCaps, &rxCaps);
    PlVNetApplyLinkState(ctx->Adapter, linkUp, speedMbps);

    status = NetAdapterStart(ctx->Adapter);
    if (NT_SUCCESS(status)) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->Core.started = true;
        WdfSpinLockRelease(ctx->Lock);
    }
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, ctx->Core.generation, 0x0010u, status);
    return status;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceReleaseHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->Core.started = false;
        WdfSpinLockRelease(ctx->Lock);
    }
    PlVNetTeardownControlDevice(ctx);
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, ctx->Core.generation, 0x0011u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState) {
    UNREFERENCED_PARAMETER(PreviousState);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->InD0 = TRUE;
        WdfSpinLockRelease(ctx->Lock);
    }
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 4u, 0u, (uint64_t)PreviousState, 1u,
                    ctx->Core.generation, 0x0020u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState) {
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->InD0 = FALSE;
        WdfSpinLockRelease(ctx->Lock);
    }
    if (TargetState == WdfPowerDeviceD3Final) {
        PlVNetTeardownControlDevice(ctx);
    }
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 4u, 0u, (uint64_t)TargetState, 1u,
                    ctx->Core.generation, 0x0021u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceQueryRemove(WDFDEVICE Device) {
    UNREFERENCED_PARAMETER(Device);
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, 0u, 0x0030u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceQueryStop(WDFDEVICE Device) {
    UNREFERENCED_PARAMETER(Device);
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, 0u, 0x0031u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtDeviceSurpriseRemoval(WDFDEVICE Device) {
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    NETADAPTER adapter = NULL;

    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        if (!ctx->Core.surprise_removed) {
            pl_vnet_core_surprise_remove(&ctx->Core);
        }
        adapter = ctx->Adapter;
        WdfSpinLockRelease(ctx->Lock);
    }
    PlVNetTeardownControlDevice(ctx);
    if (adapter != NULL) {
        PlVNetApplyLinkState(adapter, false, 0u);
    }
    PlVNetTraceEmit(PL_VNET_TRACE_PNP_POWER, 3u, 0u, 0u, 1u, ctx->Core.generation, 0x0040u, STATUS_DEVICE_REMOVED);
}

_Use_decl_annotations_
static VOID EvtCtlDeviceCleanup(WDFOBJECT ControlDeviceObject) {
    WDFDEVICE ctlDevice = (WDFDEVICE)ControlDeviceObject;
    PPL_VNET_CTL_CTX ctlCtx = PlVNetGetCtlContext(ctlDevice);
    WDFDEVICE adapterDevice =
        (WDFDEVICE)InterlockedExchangePointer((PVOID volatile*)&ctlCtx->AdapterDevice, NULL);
    if (adapterDevice != NULL) {
        PPL_VNET_WDF_CTX ctx = PlVNetGetContext(adapterDevice);
        if (ctx->Lock != NULL) {
            WdfSpinLockAcquire(ctx->Lock);
            ctx->PollQueueActive = FALSE;
            ctx->PollQueue = NULL;
            WdfSpinLockRelease(ctx->Lock);
        }
        WdfObjectDereference(adapterDevice);
    }
}

_Use_decl_annotations_
static VOID EvtDeviceCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(device);
    PlVNetTeardownControlDevice(ctx);
}

_Use_decl_annotations_
static VOID EvtDeviceDestroy(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(device);
    PlVNetDatapath* dpToFree =
        (PlVNetDatapath*)InterlockedExchangePointer((PVOID volatile*)&ctx->Datapath, NULL);
    WDFSPINLOCK spinLock =
        (WDFSPINLOCK)InterlockedExchangePointer((PVOID volatile*)&ctx->Lock, NULL);
    ctx->Core.dp = NULL;
    if (dpToFree != NULL) {
        ExFreePoolWithTag(dpToFree, PL_VNET_POOL_TAG);
    }
    if (spinLock != NULL) {
        WdfObjectDelete(spinLock);
    }
}

static NTSTATUS PlVNetCreateControlDevice(_In_ WDFDRIVER Driver,
                                          _In_ WDFDEVICE AdapterDevice,
                                          _Inout_ PPL_VNET_WDF_CTX ctx) {
    static const UNICODE_STRING ctlSymLink = RTL_CONSTANT_STRING(L"\\DosDevices\\PeripheralLinkNetCtl");
    WCHAR nameBuf[64];
    UNICODE_STRING ctlDeviceName;
    LONG seq;
    PWDFDEVICE_INIT ctlInit = NULL;
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_OBJECT_ATTRIBUTES fileAttrs;
    WDF_OBJECT_ATTRIBUTES reqAttrs;
    WDF_OBJECT_ATTRIBUTES ctlAttrs;
    WDF_IO_QUEUE_CONFIG ctlQueueCfg;
    WDF_IO_QUEUE_CONFIG pollQueueCfg;
    WDFDEVICE ctlDevice = NULL;
    WDFQUEUE pollQueue = NULL;
    PPL_VNET_CTL_CTX ctlCtx;
    NTSTATUS status;

    seq = InterlockedIncrement(&g_PlVNetCtlSeq);
    RtlInitEmptyUnicodeString(&ctlDeviceName, nameBuf, sizeof(nameBuf));
    status = RtlUnicodeStringPrintf(&ctlDeviceName, L"\\Device\\PeripheralLinkNetCtl_%ld", seq);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctlInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!ctlInit) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfDeviceInitAssignSDDLString(ctlInit, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (NT_SUCCESS(status)) {
        status = WdfDeviceInitAssignName(ctlInit, &ctlDeviceName);
    }
    if (NT_SUCCESS(status)) {
        WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, EvtFileCreate, EvtFileClose, EvtFileCleanup);
        fileCfg.FileObjectClass = WdfFileObjectWdfCannotUseFsContexts | WdfFileObjectCanBeOptional;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttrs, PL_VNET_FILE_CTX);
        WdfDeviceInitSetFileObjectConfig(ctlInit, &fileCfg, &fileAttrs);

        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&reqAttrs, PL_VNET_REQ_CTX);
        WdfDeviceInitSetRequestAttributes(ctlInit, &reqAttrs);

        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&ctlAttrs, PL_VNET_CTL_CTX);
        ctlAttrs.EvtCleanupCallback = EvtCtlDeviceCleanup;
        status = WdfDeviceCreate(&ctlInit, &ctlAttrs, &ctlDevice);
    }
    if (!NT_SUCCESS(status)) {
        if (ctlInit) {
            WdfDeviceInitFree(ctlInit);
        }
        return status;
    }

    ctlCtx = PlVNetGetCtlContext(ctlDevice);
    ctlCtx->AdapterDevice = AdapterDevice;
    WdfObjectReference(AdapterDevice);

    status = WdfDeviceCreateSymbolicLink(ctlDevice, &ctlSymLink);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctlDevice);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&pollQueueCfg, WdfIoQueueDispatchManual);
    pollQueueCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(ctlDevice, &pollQueueCfg, WDF_NO_OBJECT_ATTRIBUTES, &pollQueue);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctlDevice);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ctlQueueCfg, WdfIoQueueDispatchParallel);
    ctlQueueCfg.PowerManaged = WdfFalse;
    ctlQueueCfg.EvtIoDeviceControl = EvtCtlIoDeviceControl;
    status = WdfIoQueueCreate(ctlDevice, &ctlQueueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctlDevice);
        return status;
    }

    WdfSpinLockAcquire(ctx->Lock);
    ctx->PollQueue = pollQueue;
    ctx->PollQueueActive = TRUE;
    ctx->ControlDevice = ctlDevice;
    WdfSpinLockRelease(ctx->Lock);

    WdfControlFinishInitializing(ctlDevice);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES adapterAttrs;
    WDFDEVICE device = NULL;
    PPL_VNET_WDF_CTX ctx;
    PlVNetDatapath* dp = NULL;
    NETADAPTER_INIT* adapterInit = NULL;
    NET_ADAPTER_DATAPATH_CALLBACKS datapathCbs;
    NTSTATUS status;

    status = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtDeviceD0Entry;
    pnp.EvtDeviceD0Exit = EvtDeviceD0Exit;
    pnp.EvtDeviceQueryRemove = EvtDeviceQueryRemove;
    pnp.EvtDeviceQueryStop = EvtDeviceQueryStop;
    pnp.EvtDeviceSurpriseRemoval = EvtDeviceSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PL_VNET_WDF_CTX);
    attrs.EvtCleanupCallback = EvtDeviceCleanup;
    attrs.EvtDestroyCallback = EvtDeviceDestroy;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = PlVNetGetContext(device);
    memset(ctx, 0, sizeof(*ctx));
    KeInitializeEvent(&ctx->RxNotifyDrainEvent, NotificationEvent, TRUE);
    pl_vnet_core_init(&ctx->Core, 1u, 0x01u);

    dp = (PlVNetDatapath*)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PlVNetDatapath), PL_VNET_POOL_TAG);
    if (dp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(dp, 0, sizeof(*dp));
    ctx->Datapath = dp;
    pl_vnet_core_attach_datapath(&ctx->Core, dp);

    /* Parent spinlock to WDFDRIVER (default parent) so it outlives child/control disposal until EvtDeviceDestroy. */
    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    adapterInit = NetAdapterInitAllocate(device);
    if (!adapterInit) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&datapathCbs, EvtAdapterCreateTxQueue, EvtAdapterCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(adapterInit, &datapathCbs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adapterAttrs, PL_VNET_ADAPTER_CTX);
    status = NetAdapterCreate(adapterInit, &adapterAttrs, &ctx->Adapter);
    NetAdapterInitFree(adapterInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    PlVNetGetAdapterContext(ctx->Adapter)->AdapterDevice = device;

    status = PlVNetCreateControlDevice(Driver, device, ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PlVNetTraceEmit(PL_VNET_TRACE_DRIVER, 4u, 0u, 0u, 1u, 1u, 0x0001u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtDriverContextCleanup(WDFOBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    PlVNetTraceEmit(PL_VNET_TRACE_DRIVER, 4u, 0u, 0u, 0u, 0u, 0x0002u, STATUS_SUCCESS);
    if (g_PlVNetEtwRegHandle != 0) {
        (void)EtwUnregister(g_PlVNetEtwRegHandle);
        g_PlVNetEtwRegHandle = 0;
    }
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    NTSTATUS status;

    if (!NT_SUCCESS(EtwRegister(&GUID_PL_VNET_ETW_PROVIDER, NULL, NULL, &g_PlVNetEtwRegHandle))) {
        g_PlVNetEtwRegHandle = 0;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.EvtCleanupCallback = EvtDriverContextCleanup;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDriverDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, &attrs, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status) && g_PlVNetEtwRegHandle != 0) {
        (void)EtwUnregister(g_PlVNetEtwRegHandle);
        g_PlVNetEtwRegHandle = 0;
    }
    return status;
}
#endif /* PL_BUILD_WDK_KMDF */
