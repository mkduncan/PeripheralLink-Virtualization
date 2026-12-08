/*
 * PeripheralLink Virtual Serial Port Driver Core + UMDF 2.0 Entry Points.
 *
 * The core state machine (`pl_vserial_core_*`) is currently compiled and unit-tested
 * directly in user-mode host tests; the UMDF 2.0 WDK build path (`PL_BUILD_WDK_UMDF`)
 * has not yet been compiled with the WDK and remains blocked pending WDK build setup.
 */

#include "pl_vserial.h"
#include <string.h>

static size_t ring_push(uint8_t* ring, size_t* head, size_t* count, const uint8_t* src, size_t len) {
    size_t pushed = 0;
    if (!src || len == 0u) {
        return 0u;
    }
    while (pushed < len && *count < PL_VSERIAL_MAX_RING_BYTES) {
        ring[*head] = src[pushed++];
        *head = (*head + 1u) % PL_VSERIAL_MAX_RING_BYTES;
        (*count)++;
    }
    return pushed;
}

static size_t ring_pop(const uint8_t* ring, size_t* tail, size_t* count, uint8_t* dst, size_t cap) {
    size_t popped = 0;
    if (!dst || cap == 0u) {
        return 0u;
    }
    while (popped < cap && *count > 0u) {
        dst[popped++] = ring[*tail];
        *tail = (*tail + 1u) % PL_VSERIAL_MAX_RING_BYTES;
        (*count)--;
    }
    return popped;
}

void pl_vserial_core_init(PlVSerialCoreState* st, uint64_t device_id) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->device_id = device_id;
    st->generation = 1u;
    st->line_coding.baud_rate = 115200u;
    st->line_coding.data_bits = 8u;
    st->line_coding.stop_bits = 0u;
    st->line_coding.parity = 0u;
    st->line_coding.flow_control = 0u;
    st->modem.lines_mask = PL_MODEM_CTS | PL_MODEM_DSR | PL_MODEM_DTR | PL_MODEM_RTS;
}

size_t pl_vserial_core_app_write(PlVSerialCoreState* st, const uint8_t* data, size_t len, PlContractStatus* out_st) {
    if (!st || (len > 0 && !data)) {
        if (out_st) *out_st = PL_CSTATUS_INVALID_ARG;
        return 0u;
    }
    if (st->surprise_removed) {
        if (out_st) *out_st = PL_CSTATUS_DEVICE_REMOVED;
        return 0u;
    }
    /* Flow control deadlock fidelity: RTS/CTS enabled with CTS unasserted blocks writes */
    if (st->line_coding.flow_control == 1u && (st->modem.lines_mask & PL_MODEM_CTS) == 0u) {
        if (out_st) *out_st = PL_CSTATUS_BUSY;
        return 0u;
    }
    size_t n = ring_push(st->tx_ring, &st->tx_head, &st->tx_count, data, len);
    if (out_st) *out_st = (n == len) ? PL_CSTATUS_OK : PL_CSTATUS_NO_MEMORY;
    return n;
}

size_t pl_vserial_core_app_read(PlVSerialCoreState* st, uint8_t* buf, size_t cap, PlContractStatus* out_st) {
    if (!st || (cap > 0 && !buf)) {
        if (out_st) *out_st = PL_CSTATUS_INVALID_ARG;
        return 0u;
    }
    if (st->surprise_removed) {
        if (out_st) *out_st = PL_CSTATUS_DEVICE_REMOVED;
        return 0u;
    }
    size_t n = ring_pop(st->rx_ring, &st->rx_tail, &st->rx_count, buf, cap);
    if (out_st) *out_st = (n > 0u) ? PL_CSTATUS_OK : PL_CSTATUS_TIMEOUT;
    return n;
}

void pl_vserial_core_cancel_pending(PlVSerialCoreState* st) {
    if (!st) return;
    if (st->has_pending_read) {
        st->has_pending_read = false;
        st->pending_read_req_id = 0u;
        st->cancelled_count++;
    }
}

void pl_vserial_core_surprise_remove(PlVSerialCoreState* st) {
    if (!st) return;
    st->surprise_removed = true;
    st->open = false;
    st->generation++;
    pl_vserial_core_cancel_pending(st);
}

PlContractStatus pl_vserial_core_handle_frame(PlVSerialCoreState* st,
                                              const uint8_t* in_frame,
                                              size_t in_len,
                                              uint8_t* out_frame,
                                              size_t out_cap,
                                              size_t* out_written) {
    PlContractHeader req;
    const uint8_t* payload = NULL;
    size_t payload_len = 0;
    PlContractStatus vst;

    if (!st || !in_frame || !out_frame || !out_written) return PL_CSTATUS_INVALID_ARG;
    *out_written = 0;

    vst = pl_contract_validate_frame(in_frame, in_len, &req, &payload, &payload_len);
    if (vst != PL_CSTATUS_OK) {
        return vst;
    }
    if (req.device_generation != 0u && req.device_generation != st->generation) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }

    PlContractHeader resp;
    pl_contract_header_init(&resp, req.family_id, req.op_code, req.request_id, req.session_id, st->device_id);
    resp.flags = PL_CFLAG_RESPONSE;
    resp.device_generation = st->generation;
    resp.event_seq = ++st->event_seq;

    uint8_t* reply_buf = st->scratch_reply;
    size_t reply_len = 0;

    if (req.family_id == PL_FAMILY_CONTROL && req.op_code == PL_OP_CANCEL) {
        pl_vserial_core_cancel_pending(st);
        resp.status = PL_CSTATUS_OK;
    } else if (req.family_id == PL_FAMILY_CONTROL && req.op_code == PL_OP_DEVICE_REMOVE) {
        pl_vserial_core_surprise_remove(st);
        resp.device_generation = st->generation;
        resp.status = PL_CSTATUS_OK;
    } else if (req.family_id == PL_FAMILY_SERIAL) {
        switch (req.op_code) {
            case PL_SERIAL_OP_SET_LINE_CODING: {
                PlSerialLineCoding lc;
                PlContractStatus st2 = pl_serial_line_coding_decode(payload, payload_len, &lc);
                if (st2 == PL_CSTATUS_OK) st->line_coding = lc;
                resp.status = st2;
                break;
            }
            case PL_SERIAL_OP_GET_LINE_CODING: {
                resp.status = pl_serial_line_coding_encode(&st->line_coding, reply_buf, PL_VSERIAL_MAX_REPLY_BYTES);
                if (resp.status == PL_CSTATUS_OK) reply_len = PL_SERIAL_LINE_CODING_SIZE;
                break;
            }
            case PL_SERIAL_OP_SET_MODEM_LINES: {
                PlSerialModemLines ml;
                PlContractStatus st2 = pl_serial_modem_decode(payload, payload_len, &ml);
                if (st2 == PL_CSTATUS_OK) st->modem = ml;
                resp.status = st2;
                break;
            }
            case PL_SERIAL_OP_GET_MODEM_LINES: {
                resp.status = pl_serial_modem_encode(&st->modem, reply_buf, PL_VSERIAL_MAX_REPLY_BYTES);
                if (resp.status == PL_CSTATUS_OK) reply_len = PL_SERIAL_MODEM_SIZE;
                break;
            }
            case PL_SERIAL_OP_RX_DATA: {
                /* Virtual device simulator injects bytes for OS application ReadFile() */
                size_t pushed = ring_push(st->rx_ring, &st->rx_head, &st->rx_count, payload, payload_len);
                resp.status = (pushed == payload_len) ? PL_CSTATUS_OK : PL_CSTATUS_NO_MEMORY;
                break;
            }
            case PL_SERIAL_OP_TX_DATA: {
                /* Check caller output capacity BEFORE popping TX ring so undersized buffers never lose data */
                size_t to_pop = (st->tx_count < PL_VSERIAL_MAX_REPLY_BYTES) ? st->tx_count : PL_VSERIAL_MAX_REPLY_BYTES;
                if (out_cap < PL_CONTRACT_HEADER_SIZE + to_pop) {
                    return PL_CSTATUS_BUFFER_TOO_SMALL;
                }
                /* Virtual device simulator drains bytes written by OS application WriteFile() */
                reply_len = ring_pop(st->tx_ring, &st->tx_tail, &st->tx_count, reply_buf, to_pop);
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_SERIAL_OP_PURGE: {
                st->rx_head = st->rx_tail = st->rx_count = 0u;
                st->tx_head = st->tx_tail = st->tx_count = 0u;
                resp.status = PL_CSTATUS_OK;
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else {
        resp.status = PL_CSTATUS_UNSUPPORTED_OP;
    }

    st->completed_count++;
    return pl_contract_encode_frame(&resp, reply_buf, reply_len, out_frame, out_cap, out_written);
}

#if defined(PL_BUILD_WDK_UMDF)
/*
 * Windows UMDF 2.0 Driver Entry Points (compiled when WDK 10.0.26100+ is installed).
 * Implements WDF PnP/Power, GUID_DEVINTERFACE_COMPORT registration, restrictive SDDL
 * control device isolation (`SDDL_DEVOBJ_SYS_ALL_ADM_ALL`), serial IOCTLs (`ntddser.h`),
 * UMDF-compatible `WDFWAITLOCK` synchronization, and WDF request cancellation.
 */
#include <windows.h>
#include <wdf.h>
#include <wdmsec.h>
#include <ntddser.h>
#include <initguid.h>

typedef struct _PL_VSERIAL_WDF_CTX {
    WDFWAITLOCK        Lock;
    WDFDEVICE          ControlDevice;
    PlVSerialCoreState Core;
} PL_VSERIAL_WDF_CTX, *PPL_VSERIAL_WDF_CTX;

typedef struct _PL_VSERIAL_CTL_CTX {
    WDFDEVICE PortDevice;
} PL_VSERIAL_CTL_CTX, *PPL_VSERIAL_CTL_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VSERIAL_WDF_CTX, PlVSerialGetContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VSERIAL_CTL_CTX, PlVSerialGetCtlContext)

/* Dedicated privileged control-device IOCTL handler (SYSTEM + Administrators only) */
static VOID EvtCtlIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                  size_t OutputBufferLength, size_t InputBufferLength,
                                  ULONG IoControlCode) {
    WDFDEVICE ctlDevice = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_CTL_CTX ctlCtx = PlVSerialGetCtlContext(ctlDevice);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(ctlCtx->PortDevice);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0;

    if (IoControlCode == IOCTL_PL_TRANSACT) {
        PVOID inBuf = NULL, outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status)) {
            PlContractStatus cst;
            WdfWaitLockAcquire(ctx->Lock, NULL);
            cst = pl_vserial_core_handle_frame(
                &ctx->Core, (const uint8_t*)inBuf, InputBufferLength,
                (uint8_t*)outBuf, OutputBufferLength, &bytesReturned);
            WdfWaitLockRelease(ctx->Lock);
            status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        }
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

/* Standard COM port queue: ONLY serial IOCTLs are permitted; IOCTL_PL_TRANSACT is never exposed here */
static VOID EvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                               size_t OutputBufferLength, size_t InputBufferLength,
                               ULONG IoControlCode) {
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    NTSTATUS status = STATUS_SUCCESS;
    size_t bytesReturned = 0;

    switch (IoControlCode) {
        case IOCTL_SERIAL_SET_BAUD_RATE: {
            PSERIAL_BAUD_RATE br = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_BAUD_RATE), (PVOID*)&br, NULL);
            if (NT_SUCCESS(status)) {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                ctx->Core.line_coding.baud_rate = br->BaudRate;
                WdfWaitLockRelease(ctx->Lock);
            }
            break;
        }
        case IOCTL_SERIAL_GET_BAUD_RATE: {
            PSERIAL_BAUD_RATE br = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_BAUD_RATE), (PVOID*)&br, NULL);
            if (NT_SUCCESS(status)) {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                br->BaudRate = ctx->Core.line_coding.baud_rate;
                WdfWaitLockRelease(ctx->Lock);
                bytesReturned = sizeof(SERIAL_BAUD_RATE);
            }
            break;
        }
        case IOCTL_SERIAL_GET_MODEMSTATUS: {
            PULONG ms = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID*)&ms, NULL);
            if (NT_SUCCESS(status)) {
                ULONG outMask = 0;
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Core.modem.lines_mask & PL_MODEM_CTS) outMask |= SERIAL_CTS_STATE;
                if (ctx->Core.modem.lines_mask & PL_MODEM_DSR) outMask |= SERIAL_DSR_STATE;
                if (ctx->Core.modem.lines_mask & PL_MODEM_RI)  outMask |= SERIAL_RI_STATE;
                if (ctx->Core.modem.lines_mask & PL_MODEM_DCD) outMask |= SERIAL_DCD_STATE;
                *ms = outMask;
                WdfWaitLockRelease(ctx->Lock);
                bytesReturned = sizeof(ULONG);
            }
            break;
        }
        case IOCTL_SERIAL_PURGE:
            WdfWaitLockAcquire(ctx->Lock, NULL);
            ctx->Core.rx_head = ctx->Core.rx_tail = ctx->Core.rx_count = 0;
            ctx->Core.tx_head = ctx->Core.tx_tail = ctx->Core.tx_count = 0;
            WdfWaitLockRelease(ctx->Lock);
            break;
        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }
    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

static VOID EvtIoRead(WDFQUEUE Queue, WDFREQUEST Request, size_t Length) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request, Length, &outBuf, NULL);
    size_t n = 0;
    if (NT_SUCCESS(status)) {
        PlContractStatus cst = PL_CSTATUS_OK;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        n = pl_vserial_core_app_read(&ctx->Core, (uint8_t*)outBuf, Length, &cst);
        WdfWaitLockRelease(ctx->Lock);
        if (cst == PL_CSTATUS_DEVICE_REMOVED) status = STATUS_DEVICE_REMOVED;
    }
    WdfRequestCompleteWithInformation(Request, status, n);
}

static VOID EvtIoWrite(WDFQUEUE Queue, WDFREQUEST Request, size_t Length) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PVOID inBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(Request, Length, &inBuf, NULL);
    size_t n = 0;
    if (NT_SUCCESS(status)) {
        PlContractStatus cst = PL_CSTATUS_OK;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        n = pl_vserial_core_app_write(&ctx->Core, (const uint8_t*)inBuf, Length, &cst);
        WdfWaitLockRelease(ctx->Lock);
        if (cst == PL_CSTATUS_BUSY) status = STATUS_DEVICE_BUSY;
        else if (cst == PL_CSTATUS_DEVICE_REMOVED) status = STATUS_DEVICE_REMOVED;
    }
    WdfRequestCompleteWithInformation(Request, status, n);
}

static VOID EvtDeviceSurpriseRemoval(WDFDEVICE Device) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    WdfWaitLockAcquire(ctx->Lock, NULL);
    pl_vserial_core_surprise_remove(&ctx->Core);
    WdfWaitLockRelease(ctx->Lock);
}

static VOID EvtDeviceCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    if (ctx->ControlDevice != NULL) {
        WDFDEVICE ctlDevice = ctx->ControlDevice;
        ctx->ControlDevice = NULL;
        WdfObjectDelete(ctlDevice);
    }
}

static NTSTATUS PlVSerialCreateControlDevice(WDFDRIVER Driver, WDFDEVICE PortDevice, WDFDEVICE* OutCtlDevice) {
    DECLARE_CONST_UNICODE_STRING(ctlDeviceName, L"\\Device\\PeripheralLinkSerialCtl");
    DECLARE_CONST_UNICODE_STRING(ctlSymLink, L"\\DosDevices\\PeripheralLinkSerialCtl");
    PWDFDEVICE_INIT ctlInit = NULL;
    WDF_OBJECT_ATTRIBUTES ctlAttrs;
    WDF_IO_QUEUE_CONFIG ctlQueueCfg;
    WDFDEVICE ctlDevice = NULL;
    PPL_VSERIAL_CTL_CTX ctlCtx;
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
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&ctlAttrs, PL_VSERIAL_CTL_CTX);
        status = WdfDeviceCreate(&ctlInit, &ctlAttrs, &ctlDevice);
    }
    if (!NT_SUCCESS(status)) {
        if (ctlInit) {
            WdfDeviceInitFree(ctlInit);
        }
        return status;
    }

    ctlCtx = PlVSerialGetCtlContext(ctlDevice);
    ctlCtx->PortDevice = PortDevice;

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

static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceSurpriseRemoval = EvtDeviceSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PL_VSERIAL_WDF_CTX);
    attrs.EvtCleanupCallback = EvtDeviceCleanup;
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    ctx->ControlDevice = NULL;
    pl_vserial_core_init(&ctx->Core, 1u);
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttrs, &ctx->Lock);
    if (!NT_SUCCESS(status)) return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_COMPORT, NULL);
    if (!NT_SUCCESS(status)) return status;

    status = PlVSerialCreateControlDevice(Driver, device, &ctx->ControlDevice);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = EvtIoDeviceControl;
    qcfg.EvtIoRead = EvtIoRead;
    qcfg.EvtIoWrite = EvtIoWrite;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status) && ctx->ControlDevice != NULL) {
        WDFDEVICE ctlDevice = ctx->ControlDevice;
        ctx->ControlDevice = NULL;
        WdfObjectDelete(ctlDevice);
    }
    return status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDriverDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
#endif /* PL_BUILD_WDK_UMDF */
