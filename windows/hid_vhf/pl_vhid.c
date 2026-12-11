/*
 * PeripheralLink Virtual HID Device Driver Core + KMDF/VHF Entry Points.
 *
 * Fidelity V3 (Virtual HID Framework under `hidclass.sys`).
 * Explicitly distinct from `pl_vusb` (KMDF + UdeCx, Fidelity V4 USB host controller
 * emulation): VHF bypasses the USB host controller / hub / hidusb stack and injects
 * HID reports directly into `hidclass.sys`.
 */

#include "pl_vhid.h"
#include <string.h>

/* Default synthetic HID report descriptor (31 bytes: Vendor-Defined 0xFF00, Report ID 1: 8B In/Out/Feature) */
static const uint8_t kDefaultVhfReportDesc[31] = {
    0x06u, 0x00u, 0xFFu, /* Usage Page (Vendor Defined 0xFF00) */
    0x09u, 0x01u,        /* Usage (0x01) */
    0xA1u, 0x01u,        /* Collection (Application) */
    0x85u, 0x01u,        /*   Report ID (1) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u, /*   Logical Maximum (255) */
    0x75u, 0x08u,        /*   Report Size (8 bits) */
    0x95u, 0x08u,        /*   Report Count (8 bytes) */
    0x09u, 0x02u,        /*   Usage (Vendor Usage 2) */
    0x81u, 0x02u,        /*   Input (Data, Var, Abs) */
    0x09u, 0x03u,        /*   Usage (Vendor Usage 3) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) */
    0x09u, 0x04u,        /*   Usage (Vendor Usage 4) */
    0xB1u, 0x02u,        /*   Feature (Data, Var, Abs) */
    0xC0u                /* End Collection */
};

void pl_vhid_core_init(PlVHidCoreState* st, uint64_t device_id) {
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->device_id = device_id;
    st->generation = 1u;
    st->vid = PL_VHID_VID_SYNTHETIC;
    st->pid = PL_VHID_PID_DEFAULT;
    st->started = true;
    memcpy(st->report_desc, kDefaultVhfReportDesc, sizeof(kDefaultVhfReportDesc));
    st->report_desc_len = sizeof(kDefaultVhfReportDesc);
}

PlContractStatus pl_vhid_core_set_report_descriptor(PlVHidCoreState* st,
                                                    const uint8_t* desc,
                                                    size_t len) {
    if (!st || !desc || len < 6u || len > PL_VHID_MAX_REPORT_DESC) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    /* Basic structural sanity: HID report descriptor ends with End Collection (0xC0) */
    if (desc[len - 1u] != 0xC0u) {
        return PL_CSTATUS_INVALID_ARG;
    }
    memcpy(st->report_desc, desc, len);
    st->report_desc_len = len;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vhid_core_submit_input_report(PlVHidCoreState* st,
                                                  uint8_t report_id,
                                                  const uint8_t* data,
                                                  size_t len) {
    PlVHidReportEntry* slot;
    if (!st || (len > 0u && !data) || len > PL_VHID_MAX_REPORT_BYTES) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    if (st->input_count >= PL_VHID_MAX_INPUT_QUEUE) {
        return PL_CSTATUS_NO_MEMORY;
    }
    slot = &st->input_queue[st->input_head];
    slot->report_id = report_id;
    slot->length = len;
    if (len > 0u) {
        memcpy(slot->data, data, len);
    }
    st->input_head = (st->input_head + 1u) % PL_VHID_MAX_INPUT_QUEUE;
    st->input_count++;
    st->input_reports_submitted++;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vhid_core_read_input_report(PlVHidCoreState* st,
                                                uint8_t* out_report_id,
                                                uint8_t* out_buf,
                                                size_t out_cap,
                                                size_t* out_len) {
    const PlVHidReportEntry* slot;
    if (!st || !out_len || (out_cap > 0u && !out_buf)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    *out_len = 0u;
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    if (st->input_count == 0u) {
        return PL_CSTATUS_TIMEOUT;
    }
    slot = &st->input_queue[st->input_tail];
    if (out_cap < slot->length) {
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }
    if (out_report_id) {
        *out_report_id = slot->report_id;
    }
    if (slot->length > 0u) {
        memcpy(out_buf, slot->data, slot->length);
    }
    *out_len = slot->length;
    st->input_tail = (st->input_tail + 1u) % PL_VHID_MAX_INPUT_QUEUE;
    st->input_count--;
    st->input_reports_read++;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vhid_core_write_output_report(PlVHidCoreState* st,
                                                  uint8_t report_id,
                                                  const uint8_t* data,
                                                  size_t len) {
    PlVHidReportEntry* slot;
    if (!st || (len > 0u && !data) || len > PL_VHID_MAX_REPORT_BYTES) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    if (st->output_count >= PL_VHID_MAX_OUTPUT_QUEUE) {
        return PL_CSTATUS_NO_MEMORY;
    }
    slot = &st->output_queue[st->output_head];
    slot->report_id = report_id;
    slot->length = len;
    if (len > 0u) {
        memcpy(slot->data, data, len);
    }
    st->output_head = (st->output_head + 1u) % PL_VHID_MAX_OUTPUT_QUEUE;
    st->output_count++;
    st->output_reports_written++;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vhid_core_read_output_report(PlVHidCoreState* st,
                                                 uint8_t* out_report_id,
                                                 uint8_t* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len) {
    const PlVHidReportEntry* slot;
    if (!st || !out_len || (out_cap > 0u && !out_buf)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    *out_len = 0u;
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    if (st->output_count == 0u) {
        return PL_CSTATUS_TIMEOUT;
    }
    slot = &st->output_queue[st->output_tail];
    if (out_cap < slot->length) {
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }
    if (out_report_id) {
        *out_report_id = slot->report_id;
    }
    if (slot->length > 0u) {
        memcpy(out_buf, slot->data, slot->length);
    }
    *out_len = slot->length;
    st->output_tail = (st->output_tail + 1u) % PL_VHID_MAX_OUTPUT_QUEUE;
    st->output_count--;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vhid_core_set_feature_report(PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 const uint8_t* data,
                                                 size_t len) {
    size_t i;
    PlVHidFeatureSlot* free_slot = NULL;
    if (!st || (len > 0u && !data) || len > PL_VHID_MAX_REPORT_BYTES) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    for (i = 0u; i < PL_VHID_MAX_FEATURE_SLOTS; ++i) {
        if (st->feature_slots[i].in_use && st->feature_slots[i].report_id == report_id) {
            st->feature_slots[i].length = len;
            if (len > 0u) {
                memcpy(st->feature_slots[i].data, data, len);
            }
            st->feature_sets++;
            return PL_CSTATUS_OK;
        }
        if (!st->feature_slots[i].in_use && !free_slot) {
            free_slot = &st->feature_slots[i];
        }
    }
    if (!free_slot) {
        return PL_CSTATUS_NO_MEMORY;
    }
    free_slot->in_use = true;
    free_slot->report_id = report_id;
    free_slot->length = len;
    if (len > 0u) {
        memcpy(free_slot->data, data, len);
    }
    st->feature_sets++;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vhid_core_get_feature_report(const PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 uint8_t* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len) {
    size_t i;
    if (!st || !out_len || (out_cap > 0u && !out_buf)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    *out_len = 0u;
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    for (i = 0u; i < PL_VHID_MAX_FEATURE_SLOTS; ++i) {
        if (st->feature_slots[i].in_use && st->feature_slots[i].report_id == report_id) {
            if (out_cap < st->feature_slots[i].length) {
                return PL_CSTATUS_BUFFER_TOO_SMALL;
            }
            if (st->feature_slots[i].length > 0u) {
                memcpy(out_buf, st->feature_slots[i].data, st->feature_slots[i].length);
            }
            *out_len = st->feature_slots[i].length;
            return PL_CSTATUS_OK;
        }
    }
    return PL_CSTATUS_NOT_FOUND;
}

void pl_vhid_core_surprise_remove(PlVHidCoreState* st) {
    if (!st) {
        return;
    }
    st->surprise_removed = true;
    st->started = false;
    st->generation++;
    st->input_head = st->input_tail = st->input_count = 0u;
    st->output_head = st->output_tail = st->output_count = 0u;
}

PlContractStatus pl_vhid_core_handle_frame(PlVHidCoreState* st,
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
    uint8_t reply_buf[PL_VHID_MAX_REPORT_DESC + 16u];
    size_t reply_len = 0u;

    if (!st || !in_frame || !out_frame || !out_written) {
        return PL_CSTATUS_INVALID_ARG;
    }
    *out_written = 0u;

    vst = pl_contract_validate_frame(in_frame, in_len, &req, &payload, &payload_len);
    if (vst != PL_CSTATUS_OK) {
        return vst;
    }
    if (req.device_generation != 0u && req.device_generation != st->generation) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }

    pl_contract_header_init(&resp, req.family_id, req.op_code, req.request_id, req.session_id, st->device_id);
    resp.flags = PL_CFLAG_RESPONSE;
    resp.device_generation = st->generation;
    resp.event_seq = ++st->event_seq;

    if (req.family_id == PL_FAMILY_CONTROL) {
        if (req.op_code == PL_OP_HELLO) {
            PlHelloPayload client_h, server_h, neg;
            PlContractStatus st2 = pl_hello_decode(payload, payload_len, &client_h);
            if (st2 == PL_CSTATUS_OK) {
                server_h.min_major = PL_CONTRACT_VERSION_MAJOR;
                server_h.max_major = PL_CONTRACT_VERSION_MAJOR;
                server_h.preferred_minor = PL_CONTRACT_VERSION_MINOR;
                server_h.reserved = 0u;
                server_h.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
                server_h.fidelity_level = 3u; /* V3: VHF Virtual HID (NOT V4 USB host controller) */
                server_h.capability_mask = PL_CCAP_EXTENSIONS;
                st2 = pl_contract_negotiate(&client_h, &server_h, &neg);
                if (st2 == PL_CSTATUS_OK) {
                    st2 = pl_hello_encode(&neg, reply_buf, sizeof(reply_buf));
                    if (st2 == PL_CSTATUS_OK) {
                        reply_len = PL_HELLO_PAYLOAD_SIZE;
                    }
                }
            }
            resp.status = st2;
        } else if (req.op_code == PL_OP_DEVICE_REMOVE) {
            pl_vhid_core_surprise_remove(st);
            resp.device_generation = st->generation;
            resp.status = PL_CSTATUS_OK;
        } else {
            resp.status = PL_CSTATUS_UNSUPPORTED_OP;
        }
    } else if (req.family_id == PL_VHID_FAMILY_ID) {
        switch ((PlVHidOp)req.op_code) {
            case PL_VHID_OP_SUBMIT_INPUT: {
                if (payload_len < 1u || !payload) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                } else {
                    resp.status = pl_vhid_core_submit_input_report(
                        st, payload[0], payload + 1u, payload_len - 1u);
                }
                break;
            }
            case PL_VHID_OP_READ_INPUT: {
                /* Check caller output capacity BEFORE popping input queue so undersized buffers never lose reports */
                if (st->input_count > 0u) {
                    size_t needed = PL_CONTRACT_HEADER_SIZE + 1u + st->input_queue[st->input_tail].length;
                    if (out_cap < needed) {
                        return PL_CSTATUS_BUFFER_TOO_SMALL;
                    }
                }
                uint8_t rid = 0u;
                size_t n = 0u;
                resp.status = pl_vhid_core_read_input_report(
                    st, &rid, reply_buf + 1u, PL_VHID_MAX_REPORT_BYTES, &n);
                if (resp.status == PL_CSTATUS_OK) {
                    reply_buf[0] = rid;
                    reply_len = 1u + n;
                }
                break;
            }
            case PL_VHID_OP_WRITE_OUTPUT: {
                if (payload_len < 1u || !payload) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                } else {
                    resp.status = pl_vhid_core_write_output_report(
                        st, payload[0], payload + 1u, payload_len - 1u);
                }
                break;
            }
            case PL_VHID_OP_READ_OUTPUT: {
                /* Check caller output capacity BEFORE popping output queue so undersized buffers never lose reports */
                if (st->output_count > 0u) {
                    size_t needed = PL_CONTRACT_HEADER_SIZE + 1u + st->output_queue[st->output_tail].length;
                    if (out_cap < needed) {
                        return PL_CSTATUS_BUFFER_TOO_SMALL;
                    }
                }
                uint8_t rid = 0u;
                size_t n = 0u;
                resp.status = pl_vhid_core_read_output_report(
                    st, &rid, reply_buf + 1u, PL_VHID_MAX_REPORT_BYTES, &n);
                if (resp.status == PL_CSTATUS_OK) {
                    reply_buf[0] = rid;
                    reply_len = 1u + n;
                }
                break;
            }
            case PL_VHID_OP_SET_FEATURE: {
                if (payload_len < 1u || !payload) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                } else {
                    resp.status = pl_vhid_core_set_feature_report(
                        st, payload[0], payload + 1u, payload_len - 1u);
                }
                break;
            }
            case PL_VHID_OP_GET_FEATURE: {
                if (payload_len < 1u || !payload) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                } else {
                    size_t n = 0u;
                    resp.status = pl_vhid_core_get_feature_report(
                        st, payload[0], reply_buf + 1u, PL_VHID_MAX_REPORT_BYTES, &n);
                    if (resp.status == PL_CSTATUS_OK) {
                        st->feature_gets++;
                        reply_buf[0] = payload[0];
                        reply_len = 1u + n;
                    }
                }
                break;
            }
            case PL_VHID_OP_GET_DESC: {
                memcpy(reply_buf, st->report_desc, st->report_desc_len);
                reply_len = st->report_desc_len;
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_VHID_OP_SET_DESC: {
                resp.status = pl_vhid_core_set_report_descriptor(st, payload, payload_len);
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else {
        resp.status = PL_CSTATUS_UNSUPPORTED_OP;
    }

    st->completed_frames++;
    return pl_contract_encode_frame(&resp, reply_buf, reply_len, out_frame, out_cap, out_written);
}

#if defined(PL_BUILD_WDK_KMDF)
/*
 * Windows KMDF + Virtual HID Framework (VHF) Driver Entry Points.
 * Compiled when WDK 10.0.26100+ with VHF (`vhf.h`) is installed (`PL_BUILD_WDK_KMDF`).
 *
 * IRQL & Security Invariants:
 *   - Control device enforces restrictive SDDL `D:P(A;;GA;;;SY)(A;;GA;;;BA)`.
 *   - Spinlocks are NEVER held across `VhfReadReportSubmit`, `VhfAsyncOperationComplete`,
 *     or `WdfRequestCompleteWithInformation`.
 */
#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>
#include <vhf.h>
#include <initguid.h>

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E05} — Virtual HID VHF Control Plane */
DEFINE_GUID(GUID_DEVINTERFACE_PL_VHID_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x05u);

typedef struct _PL_VHID_WDF_CTX {
    WDFSPINLOCK     Lock;
    VHFHANDLE       VhfHandle;
    BOOLEAN         VhfDeleting;
    LONG            VhfActiveCalls;
    KEVENT          VhfDrainEvent;
    PlVHidCoreState Core;
} PL_VHID_WDF_CTX, *PPL_VHID_WDF_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VHID_WDF_CTX, PlVHidGetContext)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL EvtDeviceSurpriseRemoval;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDeviceCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtCtlIoDeviceControl;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationGetFeature;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationSetFeature;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationWriteReport;

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationGetFeature(PVOID VhfClientContext,
                                           VHFOPERATIONHANDLE VhfOperationHandle,
                                           PVOID VhfOperationContext,
                                           PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    size_t outLen = 0u;
    PlContractStatus cst;

    WdfSpinLockAcquire(ctx->Lock);
    cst = pl_vhid_core_get_feature_report(&ctx->Core,
                                          HidTransferPacket->reportId,
                                          HidTransferPacket->reportBuffer,
                                          HidTransferPacket->reportBufferLen,
                                          &outLen);
    if (cst == PL_CSTATUS_OK) {
        ctx->Core.feature_gets++;
    }
    WdfSpinLockRelease(ctx->Lock);

    HidTransferPacket->reportBufferLen = (ULONG)outLen;
    VhfAsyncOperationComplete(VhfOperationHandle,
                              (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_NOT_FOUND);
}

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationSetFeature(PVOID VhfClientContext,
                                           VHFOPERATIONHANDLE VhfOperationHandle,
                                           PVOID VhfOperationContext,
                                           PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    PlContractStatus cst;

    WdfSpinLockAcquire(ctx->Lock);
    cst = pl_vhid_core_set_feature_report(&ctx->Core,
                                          HidTransferPacket->reportId,
                                          HidTransferPacket->reportBuffer,
                                          HidTransferPacket->reportBufferLen);
    WdfSpinLockRelease(ctx->Lock);

    VhfAsyncOperationComplete(VhfOperationHandle,
                              (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER);
}

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationWriteReport(PVOID VhfClientContext,
                                            VHFOPERATIONHANDLE VhfOperationHandle,
                                            PVOID VhfOperationContext,
                                            PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    PlContractStatus cst;

    WdfSpinLockAcquire(ctx->Lock);
    cst = pl_vhid_core_write_output_report(&ctx->Core,
                                           HidTransferPacket->reportId,
                                           HidTransferPacket->reportBuffer,
                                           HidTransferPacket->reportBufferLen);
    WdfSpinLockRelease(ctx->Lock);

    VhfAsyncOperationComplete(VhfOperationHandle,
                              (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES);
}

static VOID PlVHidDeleteVhfSynchronized(PPL_VHID_WDF_CTX ctx) {
    VHFHANDLE handleToDelete = NULL;

    WdfSpinLockAcquire(ctx->Lock);
    ctx->VhfDeleting = TRUE;
    handleToDelete = ctx->VhfHandle;
    ctx->VhfHandle = NULL;
    WdfSpinLockRelease(ctx->Lock);

    if (handleToDelete != NULL) {
        /* Drain any in-flight VhfReadReportSubmit calls before deleting VHF handle */
        KeWaitForSingleObject(&ctx->VhfDrainEvent, Executive, KernelMode, FALSE, NULL);
        VhfDelete(handleToDelete, TRUE);
    }
}

static NTSTATUS PlVHidSubmitQueuedInputToVhf(WDFDEVICE Device) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);
    uint8_t reportBuf[PL_VHID_MAX_REPORT_BYTES + 1u];
    uint8_t reportId = 0u;
    size_t reportLen = 0u;
    PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
    VHFHANDLE vhfHandle = NULL;
    HID_XFER_PACKET packet;
    NTSTATUS status;

    WdfSpinLockAcquire(ctx->Lock);
    if (!ctx->VhfDeleting && ctx->VhfHandle != NULL) {
        cst = pl_vhid_core_read_input_report(&ctx->Core, &reportId,
                                             reportBuf + 1u, PL_VHID_MAX_REPORT_BYTES, &reportLen);
        if (cst == PL_CSTATUS_OK) {
            vhfHandle = ctx->VhfHandle;
            ctx->VhfActiveCalls++;
            KeClearEvent(&ctx->VhfDrainEvent);
        }
    }
    WdfSpinLockRelease(ctx->Lock);

    if (cst != PL_CSTATUS_OK || vhfHandle == NULL) {
        return (cst == PL_CSTATUS_DEVICE_REMOVED) ? STATUS_DEVICE_REMOVED : STATUS_NO_MORE_ENTRIES;
    }

    reportBuf[0] = reportId;
    packet.reportBuffer = reportBuf;
    packet.reportBufferLen = (ULONG)(reportLen + 1u);
    packet.reportId = reportId;
    status = VhfReadReportSubmit(vhfHandle, &packet);

    WdfSpinLockAcquire(ctx->Lock);
    ctx->VhfActiveCalls--;
    if (ctx->VhfActiveCalls == 0) {
        KeSetEvent(&ctx->VhfDrainEvent, IO_NO_INCREMENT, FALSE);
    }
    WdfSpinLockRelease(ctx->Lock);
    return status;
}

_Use_decl_annotations_
static VOID EvtCtlIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                  size_t OutputBufferLength, size_t InputBufferLength,
                                  ULONG IoControlCode) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0u;

    if (IoControlCode == IOCTL_PL_TRANSACT) {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        PlContractHeader reqHdr;
        PlContractHeader respHdr;
        bool reqHdrOk = false;
        bool submitToVhf = false;
        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status)) {
            PlContractStatus cst;

            /*
             * METHOD_BUFFERED aliasing invariant: inBuf == outBuf (single SystemBuffer).
             * Decode the incoming request header BEFORE pl_vhid_core_handle_frame
             * overwrites outBuf with the response frame.
             */
            reqHdrOk = (pl_contract_decode_header((const uint8_t*)inBuf, InputBufferLength, &reqHdr) == PL_CSTATUS_OK);

            WdfSpinLockAcquire(ctx->Lock);
            cst = pl_vhid_core_handle_frame(&ctx->Core,
                                            (const uint8_t*)inBuf, InputBufferLength,
                                            (uint8_t*)outBuf, OutputBufferLength,
                                            &bytesReturned);
            if (cst == PL_CSTATUS_OK && reqHdrOk &&
                pl_contract_decode_header((const uint8_t*)outBuf, bytesReturned, &respHdr) == PL_CSTATUS_OK &&
                respHdr.status == PL_CSTATUS_OK &&
                reqHdr.family_id == PL_VHID_FAMILY_ID &&
                reqHdr.op_code == PL_VHID_OP_SUBMIT_INPUT) {
                submitToVhf = true;
            }
            WdfSpinLockRelease(ctx->Lock);

            if (submitToVhf) {
                (void)PlVHidSubmitQueuedInputToVhf(device);
            }
            status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        }
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static VOID EvtDeviceSurpriseRemoval(WDFDEVICE Device) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);
    WdfSpinLockAcquire(ctx->Lock);
    pl_vhid_core_surprise_remove(&ctx->Core);
    WdfSpinLockRelease(ctx->Lock);

    PlVHidDeleteVhfSynchronized(ctx);
}

_Use_decl_annotations_
static VOID EvtDeviceCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    if (ctx->Lock != NULL) {
        PlVHidDeleteVhfSynchronized(ctx);
    }
}

_Use_decl_annotations_
static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    UNREFERENCED_PARAMETER(Driver);
    static const UNICODE_STRING sddlControl = RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device = NULL;
    PPL_VHID_WDF_CTX ctx;
    VHF_CONFIG vhfCfg;
    WDF_IO_QUEUE_CONFIG qCfg;
    NTSTATUS status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceSurpriseRemoval = EvtDeviceSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    status = WdfDeviceInitAssignSDDLString(DeviceInit, &sddlControl);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PL_VHID_WDF_CTX);
    attrs.EvtCleanupCallback = EvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = PlVHidGetContext(device);
    ctx->Lock = NULL;
    ctx->VhfHandle = NULL;
    ctx->VhfDeleting = FALSE;
    ctx->VhfActiveCalls = 0;
    KeInitializeEvent(&ctx->VhfDrainEvent, NotificationEvent, TRUE);
    pl_vhid_core_init(&ctx->Core, 1u);

    {
        WDF_OBJECT_ATTRIBUTES lockAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
        lockAttrs.ParentObject = device;
        status = WdfSpinLockCreate(&lockAttrs, &ctx->Lock);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    VHF_CONFIG_INIT(&vhfCfg,
                    WdfDeviceWdmGetDeviceObject(device),
                    (USHORT)ctx->Core.report_desc_len,
                    ctx->Core.report_desc);
    vhfCfg.VendorID = ctx->Core.vid;
    vhfCfg.ProductID = ctx->Core.pid;
    vhfCfg.VersionNumber = PL_VHID_VERSION_NUMBER;
    vhfCfg.VhfClientContext = device;
    vhfCfg.EvtVhfAsyncOperationGetFeature = EvtVhfAsyncOperationGetFeature;
    vhfCfg.EvtVhfAsyncOperationSetFeature = EvtVhfAsyncOperationSetFeature;
    vhfCfg.EvtVhfAsyncOperationWriteReport = EvtVhfAsyncOperationWriteReport;

    status = VhfCreate(&vhfCfg, &ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = VhfStart(ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        PlVHidDeleteVhfSynchronized(ctx);
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_PL_VHID_CTL, NULL);
    if (!NT_SUCCESS(status)) {
        PlVHidDeleteVhfSynchronized(ctx);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = EvtCtlIoDeviceControl;
    status = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        PlVHidDeleteVhfSynchronized(ctx);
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
