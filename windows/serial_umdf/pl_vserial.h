#ifndef PL_VSERIAL_H
#define PL_VSERIAL_H

/*
 * PeripheralLink Virtual Serial Port Driver (UMDF 2.0) — Header
 *
 * Pre-1.0 pure C11 state-machine core and UMDF 2.x driver consuming canonical
 * PeripheralLink-Contract wire frames (`PLK1`) over a restrictive-ACL control
 * interface (`GUID_DEVINTERFACE_PL_VSERIAL_CTL`, reference string `\Control`)
 * and presenting a virtual COM port (`GUID_DEVINTERFACE_COMPORT`, symbolic link
 * `\DosDevices\Global\COMx`, and `DEVICEMAP\SERIALCOMM` registration).
 *
 * Fidelity: V3 (OS-visible virtual serial COM port in `WUDFHost.exe`; software
 * timing precision is bounded by Windows user-mode scheduler ticks, not exact
 * microsecond UART electrical waveforms).
 *
 * Build prerequisite: Windows Driver Kit (WDK) 10.0.26100+ with UMDF 2.33.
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

#define PL_VSERIAL_MAX_RING_BYTES    65536u
#define PL_VSERIAL_MAX_REPLY_BYTES   4096u
#define PL_VSERIAL_MAX_EVENTS        32u
#define PL_VSERIAL_MAX_EVENT_PAYLOAD 32u
#define PL_VSERIAL_DEFAULT_QUEUE_SZ  4096u
#define PL_VSERIAL_SDDL_CONTROL      "D:P(A;;GA;;;SY)(A;;GA;;;BA)" /* SYSTEM + Administrators only */

/* Wait-mask bits matching Windows <ntddser.h> SERIAL_EV_* (asserted under PL_BUILD_WDK_UMDF) */
#define PL_SERIAL_EV_RXCHAR          UINT32_C(0x0001)
#define PL_SERIAL_EV_RXFLAG          UINT32_C(0x0002)
#define PL_SERIAL_EV_TXEMPTY         UINT32_C(0x0004)
#define PL_SERIAL_EV_CTS             UINT32_C(0x0008)
#define PL_SERIAL_EV_DSR             UINT32_C(0x0010)
#define PL_SERIAL_EV_RLSD            UINT32_C(0x0020)
#define PL_SERIAL_EV_BREAK           UINT32_C(0x0040)
#define PL_SERIAL_EV_ERR             UINT32_C(0x0080)
#define PL_SERIAL_EV_RING            UINT32_C(0x0100)
#define PL_SERIAL_EV_VALID_MASK      UINT32_C(0x01FF)

/* Handflow bits matching Windows <ntddser.h> SERIAL_* (asserted under PL_BUILD_WDK_UMDF) */
#define PL_SERIAL_DTR_MASK           UINT32_C(0x00000003)
#define PL_SERIAL_DTR_CONTROL        UINT32_C(0x00000001)
#define PL_SERIAL_DTR_HANDSHAKE      UINT32_C(0x00000002)
#define PL_SERIAL_CTS_HANDSHAKE      UINT32_C(0x00000008)
#define PL_SERIAL_DSR_HANDSHAKE      UINT32_C(0x00000010)
#define PL_SERIAL_AUTO_TRANSMIT      UINT32_C(0x00000001)
#define PL_SERIAL_AUTO_RECEIVE       UINT32_C(0x00000002)
#define PL_SERIAL_RTS_CONTROL        UINT32_C(0x00000040)
#define PL_SERIAL_RTS_HANDSHAKE      UINT32_C(0x00000080)
#define PL_SERIAL_TRANSMIT_TOGGLE    UINT32_C(0x000000C0)
#define PL_SERIAL_RTS_MASK           UINT32_C(0x000000C0)

/* Async event entry delivered to the user-mode broker via IOCTL_PL_POLL_EVENT */
typedef struct PlVSerialEventEntry {
    uint16_t family_id;
    uint16_t op_code;
    uint32_t event_seq;
    size_t   payload_len;
    uint8_t  payload[PL_VSERIAL_MAX_EVENT_PAYLOAD];
} PlVSerialEventEntry;

/* Pure driver-core state shared between UMDF2 entry points and user-mode unit/contract tests */
typedef struct PlVSerialCoreState {
    uint64_t device_id;
    uint32_t generation;
    uint32_t event_seq;
    uint64_t active_session_id;
    bool     open;
    bool     surprise_removed;
    bool     break_on;
    bool     tx_paused_xoff;
    bool     eof_received;
    bool     inject_next_io_error;
    uint64_t fault_activation_limit;
    PlSerialLineCoding line_coding;
    PlSerialModemLines modem;

    /* Win32 serial configuration state (SERIAL_TIMEOUTS / HANDFLOW / CHARS / WAIT_MASK / STATS) */
    uint32_t in_queue_size;
    uint32_t out_queue_size;
    uint32_t read_interval_timeout;
    uint32_t read_total_timeout_mult;
    uint32_t read_total_timeout_const;
    uint32_t write_total_timeout_mult;
    uint32_t write_total_timeout_const;
    uint32_t control_handshake;
    uint32_t flow_replace;
    int32_t  xon_limit;
    int32_t  xoff_limit;
    uint8_t  eof_char;
    uint8_t  error_char;
    uint8_t  break_char;
    uint8_t  event_char;
    uint8_t  xon_char;
    uint8_t  xoff_char;
    uint8_t  lsrmst_escape;
    uint8_t  reserved_pad;
    uint32_t wait_mask;
    uint32_t event_history_mask;

    uint32_t rx_bytes_total;
    uint32_t tx_bytes_total;
    uint32_t frame_errors;
    uint32_t parity_errors;
    uint32_t overrun_errors;

    uint8_t  rx_ring[PL_VSERIAL_MAX_RING_BYTES];
    size_t   rx_head;
    size_t   rx_tail;
    size_t   rx_count;

    uint8_t  tx_ring[PL_VSERIAL_MAX_RING_BYTES];
    size_t   tx_head;
    size_t   tx_tail;
    size_t   tx_count;

    PlVSerialEventEntry event_queue[PL_VSERIAL_MAX_EVENTS];
    size_t   event_head;
    size_t   event_tail;
    size_t   event_count;
    uint64_t events_pushed;
    uint64_t events_popped;

    uint64_t pending_read_req_id;
    bool     has_pending_read;
    uint64_t completed_count;
    uint64_t cancelled_count;
    uint64_t session_cleanups;
    uint8_t  scratch_reply[PL_VSERIAL_MAX_REPLY_BYTES];
} PlVSerialCoreState;

void pl_vserial_core_init(_Out_ PlVSerialCoreState* st, uint64_t device_id);

_Check_return_
PlContractStatus pl_vserial_core_handle_frame(_Inout_ PlVSerialCoreState* st,
                                              _In_reads_bytes_(in_len) const uint8_t* in_frame,
                                              size_t in_len,
                                              _Out_writes_bytes_to_(out_cap, *out_written) uint8_t* out_frame,
                                              size_t out_cap,
                                              _Out_ size_t* out_written);

bool   pl_vserial_core_is_tx_blocked(_In_ const PlVSerialCoreState* st);
void   pl_vserial_core_sync_handflow_from_line_coding(_Inout_ PlVSerialCoreState* st);
void   pl_vserial_core_apply_handflow(_Inout_ PlVSerialCoreState* st,
                                      uint32_t control_handshake,
                                      uint32_t flow_replace,
                                      int32_t xon_limit,
                                      int32_t xoff_limit);

size_t pl_vserial_core_app_write(_Inout_ PlVSerialCoreState* st,
                                 _In_reads_bytes_opt_(len) const uint8_t* data,
                                 size_t len,
                                 _Out_opt_ PlContractStatus* out_st);

_Check_return_
PlContractStatus pl_vserial_core_app_write_immediate(_Inout_ PlVSerialCoreState* st, uint8_t ch);

size_t pl_vserial_core_app_read(_Inout_ PlVSerialCoreState* st,
                                _Out_writes_bytes_to_opt_(cap, return) uint8_t* buf,
                                size_t cap,
                                _Out_opt_ PlContractStatus* out_st);

_Check_return_
PlContractStatus pl_vserial_core_push_event(_Inout_ PlVSerialCoreState* st,
                                            uint16_t family_id,
                                            uint16_t op_code,
                                            _In_reads_bytes_opt_(payload_len) const uint8_t* payload,
                                            size_t payload_len);

_Check_return_
PlContractStatus pl_vserial_core_pop_event_frame(_Inout_ PlVSerialCoreState* st,
                                                 uint64_t session_id,
                                                 uint64_t request_id,
                                                 _Out_writes_bytes_to_(out_cap, *out_written) uint8_t* out_frame,
                                                 size_t out_cap,
                                                 _Out_ size_t* out_written);

void   pl_vserial_core_inject_errors(_Inout_ PlVSerialCoreState* st, uint32_t error_mask);
void   pl_vserial_core_cancel_pending(_Inout_ PlVSerialCoreState* st);
void   pl_vserial_core_session_cleanup(_Inout_ PlVSerialCoreState* st, uint64_t session_id);
void   pl_vserial_core_surprise_remove(_Inout_ PlVSerialCoreState* st);

#ifdef __cplusplus
}
#endif

#endif /* PL_VSERIAL_H */
