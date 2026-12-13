#include "pl_vnet.h"
#include <string.h>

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

void pl_vnet_core_surprise_remove(PlVNetCoreState* st) {
    if (!st) return;
    st->surprise_removed = true;
    st->link_up = false;
    st->generation++;
}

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
    uint8_t reply_buf[PL_HELLO_PAYLOAD_SIZE];
    size_t reply_len = 0u;

    if (!st || !in_frame || !out_frame || !out_written) return PL_CSTATUS_INVALID_ARG;
    *out_written = 0u;

    vst = pl_contract_validate_frame(in_frame, in_len, &req, &payload, &payload_len);
    if (vst != PL_CSTATUS_OK) return vst;

    if (req.device_generation != 0u && req.device_generation != st->generation) {
        return PL_CSTATUS_DEVICE_REMOVED;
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
                    server_h.capability_mask = PL_CCAP_NETWORK | PL_CCAP_FAULT_INJECT;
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
            case PL_OP_CANCEL: {
                PlCancelPayload cancel;
                PlContractStatus st2 = pl_cancel_decode(payload, payload_len, &cancel);
                if (st2 == PL_CSTATUS_OK) {
                    st->cancelled_requests++;
                }
                resp.status = st2;
                break;
            }
            case PL_OP_DEVICE_REMOVE: {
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
        } else if (req.op_code == PL_NET_OP_FRAME_TX || req.op_code == PL_NET_OP_FRAME_RX) {
            if (payload_len > PL_CONTRACT_MAX_ETH_FRAME) {
                resp.status = PL_CSTATUS_OVERFLOW;
            } else if (!st->link_up) {
                st->dropped_frames++;
                resp.status = PL_CSTATUS_DISCONNECTED;
            } else {
                if (req.op_code == PL_NET_OP_FRAME_TX) st->tx_frames++;
                else st->rx_frames++;
                resp.status = PL_CSTATUS_OK;
            }
        } else {
            resp.status = PL_CSTATUS_UNSUPPORTED_OP;
        }
    } else {
        resp.status = PL_CSTATUS_UNSUPPORTED_OP;
    }

    st->completed_frames++;
    return pl_contract_encode_frame(&resp, reply_buf, reply_len, out_frame, out_cap, out_written);
}

#if defined(PL_BUILD_WDK_KMDF)
/*
 * Windows KMDF + NetAdapterCx 2.x Virtual Ethernet Adapter Entry Points.
 * Compiled when WDK 10.0.26100+ with NetAdapterCx is installed (`PL_BUILD_WDK_KMDF`).
 *
 * IRQL & Security Invariants:
 *   - Control plane lives on a separate WDF control device protected with
 *     `SDDL_DEVOBJ_SYS_ALL_ADM_ALL` (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`).
 *   - Adapter uses Locally Administered Unicast MAC (`02-50-4C-00-00-xx`) and
 *     never bridges onto physical NICs automatically.
 *   - Spinlocks are NEVER held across `NetAdapterSetLinkState` or `WdfRequestCompleteWithInformation`.
 */
#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>
#include <netadaptercx.h>
#include <initguid.h>

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E04} — PL_GUID_VNET_STR */
DEFINE_GUID(GUID_DEVINTERFACE_PL_VNET_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x04u);

#define PL_VNET_POOL_TAG 0x74656E56UL /* 'Vnet' */

typedef struct _PL_VNET_WDF_CTX {
    WDFSPINLOCK      Lock;
    NETADAPTER       Adapter;
    WDFDEVICE        ControlDevice;
    PlVNetCoreState* Core;
} PL_VNET_WDF_CTX, *PPL_VNET_WDF_CTX;

typedef struct _PL_VNET_CTL_CTX {
    WDFDEVICE AdapterDevice;
} PL_VNET_CTL_CTX, *PPL_VNET_CTL_CTX;

typedef struct _PL_VNET_QUEUE_CTX {
    const NET_RING_COLLECTION* Rings;
} PL_VNET_QUEUE_CTX, *PPL_VNET_QUEUE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_WDF_CTX, PlVNetGetContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_CTL_CTX, PlVNetGetCtlContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VNET_QUEUE_CTX, PlVNetGetQueueContext)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL EvtDeviceSurpriseRemoval;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDeviceCleanup;
static EVT_WDF_OBJECT_CONTEXT_DESTROY EvtDeviceDestroy;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtCtlDeviceCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtCtlIoDeviceControl;
static EVT_NET_ADAPTER_CREATE_TXQUEUE EvtAdapterCreateTxQueue;
static EVT_NET_ADAPTER_CREATE_RXQUEUE EvtAdapterCreateRxQueue;
static EVT_PACKET_QUEUE_ADVANCE EvtTxQueueAdvance;
static EVT_PACKET_QUEUE_ADVANCE EvtRxQueueAdvance;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED EvtPacketQueueSetNotificationEnabled;
static EVT_PACKET_QUEUE_CANCEL EvtTxQueueCancel;
static EVT_PACKET_QUEUE_CANCEL EvtRxQueueCancel;

/*
 * NetAdapterCx datapath handlers matching RtEthSample and NxQueueVerifier:
 *   - TX queues: packet/fragment fields (including Ignore) are read-only except
 *     Scratch. Walk pending TX packets, advance FragmentRing BeginIndex for
 *     non-ignored packets with fragments, and advance PacketRing BeginIndex/NextIndex
 *     to EndIndex. EvtTxQueueCancel is a no-op so NetAdapterCx drains via Advance.
 *   - RX queues: leave rings untouched while idle in EvtRxQueueAdvance; in
 *     EvtRxQueueCancel, mark remaining packets Ignore = 1 and advance BeginIndex
 *     to EndIndex on both packet and fragment rings.
 */
_Use_decl_annotations_
static VOID EvtTxQueueAdvance(NETPACKETQUEUE PacketQueue) {
    const NET_RING_COLLECTION* rings = PlVNetGetQueueContext(PacketQueue)->Rings;
    NET_RING* pr;
    NET_RING* fr;
    UINT32 idx;
    if (rings == NULL) {
        return;
    }
    pr = NetRingCollectionGetPacketRing(rings);
    fr = NetRingCollectionGetFragmentRing(rings);
    idx = pr->BeginIndex;
    while (idx != pr->EndIndex) {
        const NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, idx);
        if (!pkt->Ignore && pkt->FragmentCount > 0u) {
            fr->BeginIndex = NetRingAdvanceIndex(fr, pkt->FragmentIndex, (INT32)pkt->FragmentCount);
        }
        idx = NetRingIncrementIndex(pr, idx);
    }
    pr->BeginIndex = pr->EndIndex;
    pr->NextIndex = pr->EndIndex;
    fr->NextIndex = fr->BeginIndex;
}

_Use_decl_annotations_
static VOID EvtRxQueueAdvance(NETPACKETQUEUE PacketQueue) {
    UNREFERENCED_PARAMETER(PacketQueue);
}

_Use_decl_annotations_
static VOID EvtPacketQueueSetNotificationEnabled(NETPACKETQUEUE PacketQueue, BOOLEAN NotificationEnabled) {
    UNREFERENCED_PARAMETER(PacketQueue);
    UNREFERENCED_PARAMETER(NotificationEnabled);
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
        pkt->Ignore = 1;
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
    fr->BeginIndex = fr->EndIndex;
}

_Use_decl_annotations_
static NTSTATUS EvtAdapterCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT* TxQueueInit) {
    UNREFERENCED_PARAMETER(Adapter);
    NET_PACKET_QUEUE_CONFIG qCfg;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    NETPACKETQUEUE txQueue = NULL;
    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(&qCfg,
                                 EvtTxQueueAdvance,
                                 EvtPacketQueueSetNotificationEnabled,
                                 EvtTxQueueCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, PL_VNET_QUEUE_CTX);
    status = NetTxQueueCreate(TxQueueInit, &qAttrs, &qCfg, &txQueue);
    if (NT_SUCCESS(status)) {
        PlVNetGetQueueContext(txQueue)->Rings = NetTxQueueGetRingCollection(txQueue);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS EvtAdapterCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT* RxQueueInit) {
    UNREFERENCED_PARAMETER(Adapter);
    NET_PACKET_QUEUE_CONFIG qCfg;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    NETPACKETQUEUE rxQueue = NULL;
    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(&qCfg,
                                 EvtRxQueueAdvance,
                                 EvtPacketQueueSetNotificationEnabled,
                                 EvtRxQueueCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, PL_VNET_QUEUE_CTX);
    status = NetRxQueueCreate(RxQueueInit, &qAttrs, &qCfg, &rxQueue);
    if (NT_SUCCESS(status)) {
        PlVNetGetQueueContext(rxQueue)->Rings = NetRxQueueGetRingCollection(rxQueue);
    }
    return status;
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

_Use_decl_annotations_
static VOID EvtCtlIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                  size_t OutputBufferLength, size_t InputBufferLength,
                                  ULONG IoControlCode) {
    WDFDEVICE ctlDevice = WdfIoQueueGetDevice(Queue);
    PPL_VNET_CTL_CTX ctlCtx = PlVNetGetCtlContext(ctlDevice);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(ctlCtx->AdapterDevice);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0u;

    if (IoControlCode == IOCTL_PL_TRANSACT) {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        PlContractHeader reqHdr;
        PlContractHeader respHdr;
        bool reqHdrOk = false;
        bool applyLink = false;
        bool linkUp = false;
        uint32_t speedMbps = 0u;
        NETADAPTER adapter = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status)) {
            PlContractStatus cst;

            /* Decode request header BEFORE handle_frame overwrites aliased METHOD_BUFFERED buffer */
            reqHdrOk = (pl_contract_decode_header((const uint8_t*)inBuf, InputBufferLength, &reqHdr) == PL_CSTATUS_OK);

            WdfSpinLockAcquire(ctx->Lock);
            if (ctx->Core == NULL) {
                cst = PL_CSTATUS_DEVICE_REMOVED;
            } else {
                cst = pl_vnet_core_handle_frame(ctx->Core,
                                                (const uint8_t*)inBuf, InputBufferLength,
                                                (uint8_t*)outBuf, OutputBufferLength,
                                                &bytesReturned);
                if (cst == PL_CSTATUS_OK && reqHdrOk &&
                    pl_contract_decode_header((const uint8_t*)outBuf, bytesReturned, &respHdr) == PL_CSTATUS_OK &&
                    respHdr.status == PL_CSTATUS_OK &&
                    reqHdr.family_id == PL_FAMILY_NETWORK &&
                    reqHdr.op_code == PL_NET_OP_SET_LINK_STATE &&
                    ctx->Adapter != NULL) {
                    applyLink = true;
                    linkUp = ctx->Core->link_up;
                    speedMbps = ctx->Core->speed_mbps;
                    adapter = ctx->Adapter;
                }
            }
            WdfSpinLockRelease(ctx->Lock);

            if (applyLink) {
                PlVNetApplyLinkState(adapter, linkUp, speedMbps);
            }
            status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        }
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static NTSTATUS EvtDevicePrepareHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesRaw,
                                         WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCaps;
    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NET_ADAPTER_LINK_LAYER_ADDRESS macAddr;
    uint32_t mtu;
    bool linkUp;
    uint32_t speedMbps;

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core == NULL) {
        WdfSpinLockRelease(ctx->Lock);
        return STATUS_INVALID_DEVICE_STATE;
    }
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&macAddr, 6u, ctx->Core->mac_addr);
    mtu = ctx->Core->mtu;
    linkUp = ctx->Core->link_up;
    speedMbps = ctx->Core->speed_mbps;
    WdfSpinLockRelease(ctx->Lock);

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCaps, 1000000000ULL, 1000000000ULL);
    NetAdapterSetLinkLayerCapabilities(ctx->Adapter, &linkCaps);
    NetAdapterSetLinkLayerMtuSize(ctx->Adapter, mtu);
    NetAdapterSetPermanentLinkLayerAddress(ctx->Adapter, &macAddr);
    NetAdapterSetCurrentLinkLayerAddress(ctx->Adapter, &macAddr);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 1u);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, (SIZE_T)(mtu + 22u), 1u);
    NetAdapterSetDataPathCapabilities(ctx->Adapter, &txCaps, &rxCaps);
    PlVNetApplyLinkState(ctx->Adapter, linkUp, speedMbps);

    return NetAdapterStart(ctx->Adapter);
}

_Use_decl_annotations_
static VOID EvtDeviceSurpriseRemoval(WDFDEVICE Device) {
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(Device);
    NETADAPTER adapter = NULL;

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core != NULL) {
        pl_vnet_core_surprise_remove(ctx->Core);
    }
    adapter = ctx->Adapter;
    WdfSpinLockRelease(ctx->Lock);

    if (adapter != NULL) {
        PlVNetApplyLinkState(adapter, false, 0u);
    }
}

_Use_decl_annotations_
static VOID EvtCtlDeviceCleanup(WDFOBJECT ControlDeviceObject) {
    WDFDEVICE ctlDevice = (WDFDEVICE)ControlDeviceObject;
    PPL_VNET_CTL_CTX ctlCtx = PlVNetGetCtlContext(ctlDevice);
    WDFDEVICE adapterDevice =
        (WDFDEVICE)InterlockedExchangePointer((PVOID volatile*)&ctlCtx->AdapterDevice, NULL);
    if (adapterDevice != NULL) {
        WdfObjectDereference(adapterDevice);
    }
}

_Use_decl_annotations_
static VOID EvtDeviceCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(device);
    if (ctx->ControlDevice != NULL) {
        WDFDEVICE ctlDevice = ctx->ControlDevice;
        ctx->ControlDevice = NULL;
        WdfObjectDelete(ctlDevice);
    }
}

_Use_decl_annotations_
static VOID EvtDeviceDestroy(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VNET_WDF_CTX ctx = PlVNetGetContext(device);
    PlVNetCoreState* coreToFree =
        (PlVNetCoreState*)InterlockedExchangePointer((PVOID volatile*)&ctx->Core, NULL);
    if (coreToFree != NULL) {
        ExFreePoolWithTag(coreToFree, PL_VNET_POOL_TAG);
    }
}

static NTSTATUS PlVNetCreateControlDevice(WDFDRIVER Driver, WDFDEVICE AdapterDevice, WDFDEVICE* OutCtlDevice) {
    static const UNICODE_STRING ctlDeviceName = RTL_CONSTANT_STRING(L"\\Device\\PeripheralLinkNetCtl");
    static const UNICODE_STRING ctlSymLink = RTL_CONSTANT_STRING(L"\\DosDevices\\PeripheralLinkNetCtl");
    PWDFDEVICE_INIT ctlInit = NULL;
    WDF_OBJECT_ATTRIBUTES ctlAttrs;
    WDF_IO_QUEUE_CONFIG ctlQueueCfg;
    WDFDEVICE ctlDevice = NULL;
    PPL_VNET_CTL_CTX ctlCtx;
    NTSTATUS status;

    ctlInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!ctlInit) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfDeviceInitAssignSDDLString(ctlInit, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (NT_SUCCESS(status)) {
        status = WdfDeviceInitAssignName(ctlInit, &ctlDeviceName);
    }
    if (NT_SUCCESS(status)) {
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

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ctlQueueCfg, WdfIoQueueDispatchParallel);
    ctlQueueCfg.EvtIoDeviceControl = EvtCtlIoDeviceControl;
    status = WdfIoQueueCreate(ctlDevice, &ctlQueueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctlDevice);
        return status;
    }

    WdfControlFinishInitializing(ctlDevice);
    *OutCtlDevice = ctlDevice;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device = NULL;
    PPL_VNET_WDF_CTX ctx;
    PlVNetCoreState* core = NULL;
    NETADAPTER_INIT* adapterInit = NULL;
    NET_ADAPTER_DATAPATH_CALLBACKS datapathCbs;
    NTSTATUS status;

    status = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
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
    ctx->Lock = NULL;
    ctx->Adapter = NULL;
    ctx->ControlDevice = NULL;
    ctx->Core = NULL;
    core = (PlVNetCoreState*)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PlVNetCoreState), PL_VNET_POOL_TAG);
    if (core == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(core, 0, sizeof(*core));
    pl_vnet_core_init(core, 1u, 0x01u);
    ctx->Core = core;
    {
        WDF_OBJECT_ATTRIBUTES lockAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
        lockAttrs.ParentObject = device;
        status = WdfSpinLockCreate(&lockAttrs, &ctx->Lock);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    adapterInit = NetAdapterInitAllocate(device);
    if (!adapterInit) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&datapathCbs, EvtAdapterCreateTxQueue, EvtAdapterCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(adapterInit, &datapathCbs);

    status = NetAdapterCreate(adapterInit, WDF_NO_OBJECT_ATTRIBUTES, &ctx->Adapter);
    NetAdapterInitFree(adapterInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = PlVNetCreateControlDevice(Driver, device, &ctx->ControlDevice);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDriverDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
#endif /* PL_BUILD_WDK_KMDF */
