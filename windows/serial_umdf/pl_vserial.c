/*
 * PeripheralLink Virtual Serial Port Driver Core + UMDF 2.0 Entry Points.
 *
 * The pure C11 state machine (`pl_vserial_core_*`) is compiled and unit-tested
 * directly in host CTest/fuzz targets and linked into the UMDF 2.x driver DLL
 * when compiled with `PL_BUILD_WDK_UMDF=1` under WDK 10.0.26100+.
 */

#include "pl_vserial.h"
#include <string.h>

static size_t ring_push(uint8_t* ring, size_t* head, size_t* count, const uint8_t* src, size_t len) {
    size_t pushed = 0u;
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

static size_t ring_pop(_In_ const uint8_t* ring, _Inout_ size_t* tail, _Inout_ size_t* count,
                       _Out_writes_bytes_to_opt_(cap, return) uint8_t* dst, size_t cap) {
    size_t popped = 0u;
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

static void record_serial_event(PlVSerialCoreState* st, uint32_t ev_bits) {
    if (!st) {
        return;
    }
    st->event_history_mask |= (ev_bits & st->wait_mask & PL_SERIAL_EV_VALID_MASK);
}

static bool consume_injected_error(PlVSerialCoreState* st) {
    if (!st || !st->inject_next_io_error) {
        return false;
    }
    if (st->fault_activation_limit > 0u) {
        st->fault_activation_limit--;
        if (st->fault_activation_limit == 0u) {
            st->inject_next_io_error = false;
        }
    }
    return true;
}

_Use_decl_annotations_
void pl_vserial_core_sync_handflow_from_line_coding(PlVSerialCoreState* st) {
    if (!st) {
        return;
    }
    st->control_handshake &= ~(PL_SERIAL_CTS_HANDSHAKE | PL_SERIAL_DSR_HANDSHAKE);
    st->flow_replace &= ~(PL_SERIAL_AUTO_TRANSMIT | PL_SERIAL_AUTO_RECEIVE | PL_SERIAL_RTS_MASK);
    if (st->line_coding.flow_control == 1u) {
        st->control_handshake |= PL_SERIAL_CTS_HANDSHAKE;
        st->flow_replace |= PL_SERIAL_RTS_HANDSHAKE;
        st->modem.lines_mask |= PL_MODEM_RTS;
    } else if (st->line_coding.flow_control == 2u) {
        st->control_handshake &= ~PL_SERIAL_DTR_MASK;
        st->control_handshake |= (PL_SERIAL_DSR_HANDSHAKE | PL_SERIAL_DTR_HANDSHAKE);
        st->flow_replace |= PL_SERIAL_RTS_CONTROL;
        st->modem.lines_mask |= (PL_MODEM_DTR | PL_MODEM_RTS);
    } else if (st->line_coding.flow_control == 3u) {
        st->flow_replace |= (PL_SERIAL_AUTO_TRANSMIT | PL_SERIAL_AUTO_RECEIVE | PL_SERIAL_RTS_CONTROL);
    } else {
        st->flow_replace |= PL_SERIAL_RTS_CONTROL;
    }
}

_Use_decl_annotations_
void pl_vserial_core_apply_handflow(PlVSerialCoreState* st,
                                    uint32_t control_handshake,
                                    uint32_t flow_replace,
                                    int32_t xon_limit,
                                    int32_t xoff_limit) {
    uint32_t dtr_mode;
    uint32_t rts_mode;
    if (!st) {
        return;
    }
    st->control_handshake = control_handshake;
    st->flow_replace = flow_replace;
    st->xon_limit = xon_limit;
    st->xoff_limit = xoff_limit;

    dtr_mode = control_handshake & PL_SERIAL_DTR_MASK;
    if (dtr_mode == PL_SERIAL_DTR_CONTROL || dtr_mode == PL_SERIAL_DTR_HANDSHAKE) {
        st->modem.lines_mask |= PL_MODEM_DTR;
    } else if (dtr_mode == 0u) {
        st->modem.lines_mask &= ~PL_MODEM_DTR;
    }

    rts_mode = flow_replace & PL_SERIAL_RTS_MASK;
    if (rts_mode == PL_SERIAL_RTS_CONTROL || rts_mode == PL_SERIAL_RTS_HANDSHAKE) {
        st->modem.lines_mask |= PL_MODEM_RTS;
    } else if (rts_mode == 0u) {
        st->modem.lines_mask &= ~PL_MODEM_RTS;
    }

    if ((control_handshake & PL_SERIAL_CTS_HANDSHAKE) != 0u) {
        st->line_coding.flow_control = 1u;
    } else if ((control_handshake & PL_SERIAL_DSR_HANDSHAKE) != 0u) {
        st->line_coding.flow_control = 2u;
    } else if ((flow_replace & (PL_SERIAL_AUTO_TRANSMIT | PL_SERIAL_AUTO_RECEIVE)) != 0u) {
        st->line_coding.flow_control = 3u;
    } else {
        st->line_coding.flow_control = 0u;
    }
}

_Use_decl_annotations_
void pl_vserial_core_init(PlVSerialCoreState* st, uint64_t device_id) {
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->device_id = device_id;
    st->generation = 1u;
    st->line_coding.baud_rate = 115200u;
    st->line_coding.data_bits = 8u;
    st->line_coding.stop_bits = 0u;
    st->line_coding.parity = 0u;
    st->line_coding.flow_control = 0u;
    st->modem.lines_mask = PL_MODEM_CTS | PL_MODEM_DSR | PL_MODEM_DTR | PL_MODEM_RTS;
    st->in_queue_size = PL_VSERIAL_DEFAULT_QUEUE_SZ;
    st->out_queue_size = PL_VSERIAL_DEFAULT_QUEUE_SZ;
    st->control_handshake = PL_SERIAL_DTR_CONTROL;
    st->flow_replace = PL_SERIAL_RTS_CONTROL;
    st->xon_limit = 1024;
    st->xoff_limit = 1024;
    st->xon_char = 0x11u;
    st->xoff_char = 0x13u;
}

_Use_decl_annotations_
bool pl_vserial_core_is_tx_blocked(const PlVSerialCoreState* st) {
    if (!st) {
        return false;
    }
    if (st->break_on || st->tx_paused_xoff) {
        return true;
    }
    if (((st->control_handshake & PL_SERIAL_CTS_HANDSHAKE) != 0u || st->line_coding.flow_control == 1u) &&
        (st->modem.lines_mask & PL_MODEM_CTS) == 0u) {
        return true;
    }
    if (((st->control_handshake & PL_SERIAL_DSR_HANDSHAKE) != 0u || st->line_coding.flow_control == 2u) &&
        (st->modem.lines_mask & PL_MODEM_DSR) == 0u) {
        return true;
    }
    return false;
}

_Use_decl_annotations_
size_t pl_vserial_core_app_write(PlVSerialCoreState* st, const uint8_t* data, size_t len, PlContractStatus* out_st) {
    size_t n;
    if (!st || (len > 0u && !data)) {
        if (out_st) *out_st = PL_CSTATUS_INVALID_ARG;
        return 0u;
    }
    if (st->surprise_removed) {
        if (out_st) *out_st = PL_CSTATUS_DEVICE_REMOVED;
        return 0u;
    }
    /* Flow control deadlock fidelity: unasserted CTS/DSR, XOFF pause, or break blocks writes */
    if (pl_vserial_core_is_tx_blocked(st)) {
        if (out_st) *out_st = PL_CSTATUS_BUSY;
        return 0u;
    }
    n = ring_push(st->tx_ring, &st->tx_head, &st->tx_count, data, len);
    st->tx_bytes_total += (uint32_t)n;
    if (out_st) *out_st = (n == len) ? PL_CSTATUS_OK : PL_CSTATUS_NO_MEMORY;
    return n;
}

_Use_decl_annotations_
PlContractStatus pl_vserial_core_app_write_immediate(PlVSerialCoreState* st, uint8_t ch) {
    if (!st) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    if (st->tx_count >= PL_VSERIAL_MAX_RING_BYTES) {
        return PL_CSTATUS_NO_MEMORY;
    }
    /* Place immediate byte ahead of queued TX bytes (per IOCTL_SERIAL_IMMEDIATE_CHAR) */
    st->tx_tail = (st->tx_tail + PL_VSERIAL_MAX_RING_BYTES - 1u) % PL_VSERIAL_MAX_RING_BYTES;
    st->tx_ring[st->tx_tail] = ch;
    st->tx_count++;
    st->tx_bytes_total++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
size_t pl_vserial_core_app_read(PlVSerialCoreState* st, uint8_t* buf, size_t cap, PlContractStatus* out_st) {
    size_t n;
    if (!st || (cap > 0u && !buf)) {
        if (out_st) *out_st = PL_CSTATUS_INVALID_ARG;
        return 0u;
    }
    if (st->surprise_removed) {
        if (out_st) *out_st = PL_CSTATUS_DEVICE_REMOVED;
        return 0u;
    }
    n = ring_pop(st->rx_ring, &st->rx_tail, &st->rx_count, buf, cap);
    if (out_st) *out_st = (n > 0u) ? PL_CSTATUS_OK : PL_CSTATUS_TIMEOUT;
    return n;
}

_Use_decl_annotations_
PlContractStatus pl_vserial_core_push_event(PlVSerialCoreState* st,
                                            uint16_t family_id,
                                            uint16_t op_code,
                                            const uint8_t* payload,
                                            size_t payload_len) {
    PlVSerialEventEntry* slot;
    if (!st || (payload_len > 0u && !payload)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (payload_len > PL_VSERIAL_MAX_EVENT_PAYLOAD) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->event_count >= PL_VSERIAL_MAX_EVENTS) {
        /* Evict oldest unread event so fresh TX/disconnect notifications are never stalled */
        st->event_tail = (st->event_tail + 1u) % PL_VSERIAL_MAX_EVENTS;
        st->event_count--;
    }
    slot = &st->event_queue[st->event_head];
    memset(slot, 0, sizeof(*slot));
    slot->family_id = family_id;
    slot->op_code = op_code;
    slot->event_seq = ++st->event_seq;
    slot->payload_len = payload_len;
    if (payload_len > 0u && payload != NULL) {
        memcpy(slot->payload, payload, payload_len);
    }
    st->event_head = (st->event_head + 1u) % PL_VSERIAL_MAX_EVENTS;
    st->event_count++;
    st->events_pushed++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vserial_core_pop_event_frame(PlVSerialCoreState* st,
                                                 uint64_t session_id,
                                                 uint64_t request_id,
                                                 uint8_t* out_frame,
                                                 size_t out_cap,
                                                 size_t* out_written) {
    const PlVSerialEventEntry* slot;
    PlContractHeader ev_hdr;
    PlContractStatus enc_st;
    if (out_written) {
        *out_written = 0u;
    }
    if (!st || !out_frame || !out_written) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->event_count == 0u) {
        return st->surprise_removed ? PL_CSTATUS_DEVICE_REMOVED : PL_CSTATUS_NOT_FOUND;
    }
    slot = &st->event_queue[st->event_tail];
    if (out_cap < PL_CONTRACT_HEADER_SIZE + slot->payload_len) {
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }
    memset(&ev_hdr, 0, sizeof(ev_hdr));
    pl_contract_header_init(&ev_hdr, slot->family_id, slot->op_code, request_id, session_id, st->device_id);
    ev_hdr.flags = PL_CFLAG_EVENT;
    ev_hdr.device_generation = st->generation;
    ev_hdr.event_seq = slot->event_seq;
    ev_hdr.status = (slot->family_id == PL_FAMILY_CONTROL && slot->op_code == PL_OP_DEVICE_REMOVE)
        ? PL_CSTATUS_DEVICE_REMOVED
        : PL_CSTATUS_OK;

    enc_st = pl_contract_encode_frame(
        &ev_hdr, slot->payload, slot->payload_len, out_frame, out_cap, out_written);
    if (enc_st == PL_CSTATUS_OK) {
        st->event_tail = (st->event_tail + 1u) % PL_VSERIAL_MAX_EVENTS;
        st->event_count--;
        st->events_popped++;
    }
    return enc_st;
}

_Use_decl_annotations_
void pl_vserial_core_inject_errors(PlVSerialCoreState* st, uint32_t error_mask) {
    uint32_t masked;
    if (!st) {
        return;
    }
    masked = error_mask & (PL_SERERR_FRAMING | PL_SERERR_PARITY | PL_SERERR_OVERRUN | PL_SERERR_BREAK);
    if (masked == 0u) {
        return;
    }
    st->modem.error_mask |= masked;
    if ((masked & PL_SERERR_FRAMING) != 0u) st->frame_errors++;
    if ((masked & PL_SERERR_PARITY) != 0u)  st->parity_errors++;
    if ((masked & PL_SERERR_OVERRUN) != 0u) st->overrun_errors++;
    if ((masked & (PL_SERERR_FRAMING | PL_SERERR_PARITY | PL_SERERR_OVERRUN)) != 0u) {
        record_serial_event(st, PL_SERIAL_EV_ERR);
    }
    if ((masked & PL_SERERR_BREAK) != 0u) {
        record_serial_event(st, PL_SERIAL_EV_BREAK);
    }
}

_Use_decl_annotations_
void pl_vserial_core_cancel_pending(PlVSerialCoreState* st) {
    if (!st) {
        return;
    }
    if (st->has_pending_read) {
        st->has_pending_read = false;
        st->pending_read_req_id = 0u;
        st->cancelled_count++;
    }
}

_Use_decl_annotations_
void pl_vserial_core_session_cleanup(PlVSerialCoreState* st, uint64_t session_id) {
    if (!st) {
        return;
    }
    if (session_id == 0u || st->active_session_id == 0u || st->active_session_id == session_id) {
        st->event_head = st->event_tail = st->event_count = 0u;
        st->inject_next_io_error = false;
        st->fault_activation_limit = 0u;
        if (st->active_session_id == session_id) {
            st->active_session_id = 0u;
        }
    }
    st->session_cleanups++;
}

_Use_decl_annotations_
void pl_vserial_core_surprise_remove(PlVSerialCoreState* st) {
    if (!st) {
        return;
    }
    st->surprise_removed = true;
    st->open = false;
    st->generation++;
    pl_vserial_core_cancel_pending(st);
}

_Use_decl_annotations_
PlContractStatus pl_vserial_core_handle_frame(PlVSerialCoreState* st,
                                              const uint8_t* in_frame,
                                              size_t in_len,
                                              uint8_t* out_frame,
                                              size_t out_cap,
                                              size_t* out_written) {
    PlContractHeader req;
    PlContractHeader resp;
    const uint8_t* payload = NULL;
    size_t payload_len = 0u;
    PlContractStatus vst;
    uint8_t* reply_buf;
    size_t reply_len = 0u;

    if (out_written) {
        *out_written = 0u;
    }
    if (!st || !in_frame || !out_frame || !out_written) {
        return PL_CSTATUS_INVALID_ARG;
    }
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));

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
    reply_buf = st->scratch_reply;

    if (req.family_id == PL_FAMILY_CONTROL) {
        switch (req.op_code) {
            case PL_OP_HELLO: {
                PlHelloPayload client_h, server_h, neg;
                PlContractStatus st2;
                memset(&client_h, 0, sizeof(client_h));
                memset(&server_h, 0, sizeof(server_h));
                memset(&neg, 0, sizeof(neg));
                st2 = pl_hello_decode(payload, payload_len, &client_h);
                if (st2 == PL_CSTATUS_OK) {
                    server_h.min_major = PL_CONTRACT_VERSION_MAJOR;
                    server_h.max_major = PL_CONTRACT_VERSION_MAJOR;
                    server_h.preferred_minor = PL_CONTRACT_VERSION_MINOR;
                    server_h.reserved = 0u;
                    server_h.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
                    server_h.fidelity_level = 3u; /* V3: UMDF 2 Virtual Serial COM Port */
                    server_h.capability_mask = PL_CCAP_SERIAL | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS;
                    st2 = pl_contract_negotiate(&client_h, &server_h, &neg);
                    if (st2 == PL_CSTATUS_OK) {
                        st2 = pl_hello_encode(&neg, reply_buf, PL_VSERIAL_MAX_REPLY_BYTES);
                        if (st2 == PL_CSTATUS_OK) {
                            reply_len = PL_HELLO_PAYLOAD_SIZE;
                            if (req.session_id != 0u) {
                                st->active_session_id = req.session_id;
                            }
                        }
                    }
                }
                resp.status = st2;
                break;
            }
            case PL_OP_PING: {
                size_t echo_len = (payload_len < PL_VSERIAL_MAX_REPLY_BYTES) ? payload_len : PL_VSERIAL_MAX_REPLY_BYTES;
                if (echo_len > 0u && payload != NULL) {
                    memcpy(reply_buf, payload, echo_len);
                }
                reply_len = echo_len;
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_OP_CANCEL: {
                PlContractStatus st2 = PL_CSTATUS_OK;
                if (payload_len > 0u) {
                    PlCancelPayload cp;
                    memset(&cp, 0, sizeof(cp));
                    st2 = pl_cancel_decode(payload, payload_len, &cp);
                }
                if (st2 == PL_CSTATUS_OK) {
                    pl_vserial_core_cancel_pending(st);
                    if (payload_len == PL_CANCEL_PAYLOAD_SIZE) {
                        st->cancelled_count++;
                    }
                }
                resp.status = st2;
                break;
            }
            case PL_OP_FAULT_INJECT: {
                PlFaultInjectPayload fi;
                PlContractStatus st2;
                memset(&fi, 0, sizeof(fi));
                st2 = pl_fault_inject_decode(payload, payload_len, &fi);
                if (st2 == PL_CSTATUS_OK) {
                    if (fi.probability_ppm == 0u || fi.fault_code == 0u) {
                        st->inject_next_io_error = false;
                        st->fault_activation_limit = 0u;
                    } else if (fi.fault_code == 1u) {
                        st->inject_next_io_error = true;
                        st->fault_activation_limit = fi.activation_limit;
                    } else {
                        st2 = PL_CSTATUS_INVALID_ARG;
                    }
                }
                resp.status = st2;
                break;
            }
            case PL_OP_SESSION_CLOSE:
                pl_vserial_core_session_cleanup(st, req.session_id);
                resp.status = PL_CSTATUS_OK;
                break;
            case PL_OP_DEVICE_REMOVE: {
                PlContractStatus st2 = PL_CSTATUS_OK;
                if (payload_len > 0u) {
                    PlDeviceRemoveReq rem;
                    memset(&rem, 0, sizeof(rem));
                    st2 = pl_device_remove_decode(payload, payload_len, &rem);
                }
                if (st2 == PL_CSTATUS_OK) {
                    pl_vserial_core_surprise_remove(st);
                    (void)pl_vserial_core_push_event(st, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, NULL, 0u);
                    resp.device_generation = st->generation;
                }
                resp.status = st2;
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else if (req.family_id == PL_FAMILY_SERIAL) {
        if (consume_injected_error(st)) {
            resp.status = PL_CSTATUS_IO_ERROR;
            st->completed_count++;
            return pl_contract_encode_frame(&resp, reply_buf, 0u, out_frame, out_cap, out_written);
        }
        switch (req.op_code) {
            case PL_SERIAL_OP_SET_LINE_CODING: {
                PlSerialLineCoding lc;
                PlContractStatus st2;
                memset(&lc, 0, sizeof(lc));
                st2 = pl_serial_line_coding_decode(payload, payload_len, &lc);
                if (st2 == PL_CSTATUS_OK) {
                    st->line_coding = lc;
                    pl_vserial_core_sync_handflow_from_line_coding(st);
                }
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
                PlContractStatus st2;
                memset(&ml, 0, sizeof(ml));
                st2 = pl_serial_modem_decode(payload, payload_len, &ml);
                if (st2 == PL_CSTATUS_OK) {
                    uint32_t prev = st->modem.lines_mask;
                    uint32_t diff = prev ^ ml.lines_mask;
                    uint32_t ev = 0u;
                    if ((diff & PL_MODEM_CTS) != 0u) ev |= PL_SERIAL_EV_CTS;
                    if ((diff & PL_MODEM_DSR) != 0u) ev |= PL_SERIAL_EV_DSR;
                    if ((diff & PL_MODEM_DCD) != 0u) ev |= PL_SERIAL_EV_RLSD;
                    if ((ml.lines_mask & PL_MODEM_RI) != 0u && (prev & PL_MODEM_RI) == 0u) ev |= PL_SERIAL_EV_RING;
                    if ((diff & PL_MODEM_BREAK) != 0u && (ml.lines_mask & PL_MODEM_BREAK) != 0u) ev |= PL_SERIAL_EV_BREAK;
                    st->modem.lines_mask = ml.lines_mask;
                    st->break_on = (ml.lines_mask & PL_MODEM_BREAK) != 0u;
                    if (ev != 0u) {
                        record_serial_event(st, ev);
                    }
                    if (ml.error_mask != 0u) {
                        pl_vserial_core_inject_errors(st, ml.error_mask);
                    }
                }
                resp.status = st2;
                break;
            }
            case PL_SERIAL_OP_GET_MODEM_LINES: {
                resp.status = pl_serial_modem_encode(&st->modem, reply_buf, PL_VSERIAL_MAX_REPLY_BYTES);
                if (resp.status == PL_CSTATUS_OK) reply_len = PL_SERIAL_MODEM_SIZE;
                break;
            }
            case PL_SERIAL_OP_RX_DATA: {
                /* Virtual device broker injects bytes for OS application ReadFile() */
                size_t pushed = ring_push(st->rx_ring, &st->rx_head, &st->rx_count, payload, payload_len);
                if (pushed > 0u) {
                    size_t i;
                    st->rx_bytes_total += (uint32_t)pushed;
                    record_serial_event(st, PL_SERIAL_EV_RXCHAR);
                    if (st->event_char != 0u && payload != NULL) {
                        for (i = 0u; i < pushed; ++i) {
                            if (payload[i] == st->event_char) {
                                record_serial_event(st, PL_SERIAL_EV_RXFLAG);
                                break;
                            }
                        }
                    }
                    if (st->eof_char != 0u && payload != NULL) {
                        for (i = 0u; i < pushed; ++i) {
                            if (payload[i] == st->eof_char) {
                                st->eof_received = true;
                                break;
                            }
                        }
                    }
                }
                if (pushed < payload_len) {
                    pl_vserial_core_inject_errors(st, PL_SERERR_OVERRUN);
                }
                resp.status = (pushed == payload_len) ? PL_CSTATUS_OK : PL_CSTATUS_NO_MEMORY;
                break;
            }
            case PL_SERIAL_OP_TX_DATA: {
                /* Check caller output capacity BEFORE popping TX ring so undersized buffers never lose data */
                size_t to_pop = (st->tx_count < PL_VSERIAL_MAX_REPLY_BYTES) ? st->tx_count : PL_VSERIAL_MAX_REPLY_BYTES;
                if (out_cap < PL_CONTRACT_HEADER_SIZE + to_pop) {
                    return PL_CSTATUS_BUFFER_TOO_SMALL;
                }
                reply_len = ring_pop(st->tx_ring, &st->tx_tail, &st->tx_count, reply_buf, to_pop);
                if (reply_len > 0u && st->tx_count == 0u) {
                    record_serial_event(st, PL_SERIAL_EV_TXEMPTY);
                }
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_SERIAL_OP_INJECT_ERROR: {
                if (payload_len == 4u && payload != NULL) {
                    uint32_t err_mask = pl_le32_read(payload);
                    pl_vserial_core_inject_errors(st, err_mask);
                    resp.status = PL_CSTATUS_OK;
                } else if (payload_len == PL_SERIAL_MODEM_SIZE && payload != NULL) {
                    PlSerialModemLines ml;
                    memset(&ml, 0, sizeof(ml));
                    resp.status = pl_serial_modem_decode(payload, payload_len, &ml);
                    if (resp.status == PL_CSTATUS_OK) {
                        pl_vserial_core_inject_errors(st, ml.error_mask);
                    }
                } else {
                    resp.status = PL_CSTATUS_INVALID_ARG;
                }
                break;
            }
            case PL_SERIAL_OP_DRAIN:
                resp.status = PL_CSTATUS_OK;
                break;
            case PL_SERIAL_OP_PURGE:
                st->rx_head = st->rx_tail = st->rx_count = 0u;
                st->tx_head = st->tx_tail = st->tx_count = 0u;
                st->modem.error_mask = 0u;
                st->eof_received = false;
                resp.status = PL_CSTATUS_OK;
                break;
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
 * Windows UMDF 2.x Driver Entry Points (`PL_BUILD_WDK_UMDF=1`).
 *
 * Invariants:
 *   - `Core` is heap-allocated (`GetProcessHeap()`, zero-initialized) and freed
 *     atomically in `EvtDeviceDestroy`.
 *   - `Lock` (`WDFWAITLOCK`) is parented to `WDFDRIVER` (default parent) so it
 *     remains valid throughout `EvtDeviceCleanup` after UMDF disposes child
 *     queues, and is deleted atomically in `EvtDeviceDestroy`.
 *   - `WdfRequestCompleteWithInformation` is NEVER called while holding `Lock`.
 *   - `IOCTL_PL_TRANSACT`, `IOCTL_PL_POLL_EVENT`, and `IOCTL_PL_CANCEL_ALL` are
 *     strictly gated to the `\Control` reference-string interface.
 *   - The COM port data interface (`GUID_DEVINTERFACE_COMPORT` /
 *     `\DosDevices\Global\COMx`) allows a single open handle at a time.
 */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <winioctl.h>
#include <ntddser.h>
#include <evntprov.h>
#include <wdf.h>
#include <initguid.h>

/* Verify pure-core bit constants match Windows <ntddser.h> exactly */
_Static_assert(PL_SERIAL_EV_RXCHAR == SERIAL_EV_RXCHAR, "SERIAL_EV_RXCHAR mismatch");
_Static_assert(PL_SERIAL_EV_RXFLAG == SERIAL_EV_RXFLAG, "SERIAL_EV_RXFLAG mismatch");
_Static_assert(PL_SERIAL_EV_TXEMPTY == SERIAL_EV_TXEMPTY, "SERIAL_EV_TXEMPTY mismatch");
_Static_assert(PL_SERIAL_EV_CTS == SERIAL_EV_CTS, "SERIAL_EV_CTS mismatch");
_Static_assert(PL_SERIAL_EV_DSR == SERIAL_EV_DSR, "SERIAL_EV_DSR mismatch");
_Static_assert(PL_SERIAL_EV_RLSD == SERIAL_EV_RLSD, "SERIAL_EV_RLSD mismatch");
_Static_assert(PL_SERIAL_EV_BREAK == SERIAL_EV_BREAK, "SERIAL_EV_BREAK mismatch");
_Static_assert(PL_SERIAL_EV_ERR == SERIAL_EV_ERR, "SERIAL_EV_ERR mismatch");
_Static_assert(PL_SERIAL_EV_RING == SERIAL_EV_RING, "SERIAL_EV_RING mismatch");
_Static_assert(PL_SERIAL_DTR_MASK == SERIAL_DTR_MASK, "SERIAL_DTR_MASK mismatch");
_Static_assert(PL_SERIAL_DTR_CONTROL == SERIAL_DTR_CONTROL, "SERIAL_DTR_CONTROL mismatch");
_Static_assert(PL_SERIAL_DTR_HANDSHAKE == SERIAL_DTR_HANDSHAKE, "SERIAL_DTR_HANDSHAKE mismatch");
_Static_assert(PL_SERIAL_CTS_HANDSHAKE == SERIAL_CTS_HANDSHAKE, "SERIAL_CTS_HANDSHAKE mismatch");
_Static_assert(PL_SERIAL_DSR_HANDSHAKE == SERIAL_DSR_HANDSHAKE, "SERIAL_DSR_HANDSHAKE mismatch");
_Static_assert(PL_SERIAL_AUTO_TRANSMIT == SERIAL_AUTO_TRANSMIT, "SERIAL_AUTO_TRANSMIT mismatch");
_Static_assert(PL_SERIAL_AUTO_RECEIVE == SERIAL_AUTO_RECEIVE, "SERIAL_AUTO_RECEIVE mismatch");
_Static_assert(PL_SERIAL_RTS_CONTROL == SERIAL_RTS_CONTROL, "SERIAL_RTS_CONTROL mismatch");
_Static_assert(PL_SERIAL_RTS_HANDSHAKE == SERIAL_RTS_HANDSHAKE, "SERIAL_RTS_HANDSHAKE mismatch");
_Static_assert(PL_SERIAL_RTS_MASK == SERIAL_RTS_MASK, "SERIAL_RTS_MASK mismatch");

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E02} — Virtual Serial Control Plane Interface */
DEFINE_GUID(GUID_DEVINTERFACE_PL_VSERIAL_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x02u);

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E12} — ETW Trace Provider (pl_vserial) */
DEFINE_GUID(GUID_PL_VSERIAL_ETW_PROVIDER,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x12u);

typedef enum PL_VSERIAL_TRACE_EVENT_ID {
    PL_VSERIAL_TRACE_DRIVER    = 1,
    PL_VSERIAL_TRACE_PNP_POWER = 2,
    PL_VSERIAL_TRACE_SESSION   = 3,
    PL_VSERIAL_TRACE_IOCTL     = 4,
    PL_VSERIAL_TRACE_DATA      = 5
} PL_VSERIAL_TRACE_EVENT_ID;

#define IOCTL_PL_VSERIAL_DUMP_TRACE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8F0u, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define PL_VSERIAL_ORDER_RING_CAP 64u

typedef struct _PL_VSERIAL_ORDER_REC {
    int64_t  qpc;
    uint32_t seq;
    uint32_t pid;
    uint32_t tid;
    uint32_t stage;         /* 1=HOST_IN_CALLER_CTX, 2=DRV_SEQ_Q_ENTER, 3=DRV_SEQ_Q_EXIT */
    uint32_t ioctl;
    uint32_t in_mask;
    uint32_t core_wait_mask;
    uint32_t queued_waits;
    int32_t  status;
} PL_VSERIAL_ORDER_REC;

typedef struct _PL_VSERIAL_ORDER_DUMP {
    int64_t  qpc_freq;
    uint32_t total_written;
    uint32_t host_pid;
    PL_VSERIAL_ORDER_REC records[PL_VSERIAL_ORDER_RING_CAP];
} PL_VSERIAL_ORDER_DUMP;

typedef struct _PL_VSERIAL_WDF_CTX {
    WDFWAITLOCK          Lock;
    WDFQUEUE             PollQueue;
    WDFQUEUE             ReadQueue;
    WDFQUEUE             WriteQueue;
    WDFQUEUE             WaitMaskQueue;
    WDFTIMER             IoTimer;
    BOOLEAN              QueuesActive;
    BOOLEAN              InD0;
    BOOLEAN              HasSymbolicLink;
    BOOLEAN              CreatedDevicemapEntry;
    LONG                 DataOpenCount;
    WCHAR                ComPortName[32];
    WCHAR                PdoName[256];
    PlVSerialCoreState*  Core;
    volatile LONG        OrderTraceSeq;
    PL_VSERIAL_ORDER_REC OrderTraceRing[PL_VSERIAL_ORDER_RING_CAP];
} PL_VSERIAL_WDF_CTX, *PPL_VSERIAL_WDF_CTX;

typedef struct _PL_VSERIAL_FILE_CTX {
    BOOLEAN  IsControl;
    uint64_t SessionId;
} PL_VSERIAL_FILE_CTX, *PPL_VSERIAL_FILE_CTX;

typedef struct _PL_VSERIAL_REQ_CTX {
    uint64_t  RequestId;
    uint64_t  SessionId;
    size_t    BytesDone;
    size_t    TotalLen;
    ULONGLONG LastByteTick;
    ULONGLONG TotalDeadlineTick;
    ULONG     IntervalTimeoutMs;
    BOOLEAN   HasTotalTimeout;
    BOOLEAN   HasIntervalTimeout;
    BOOLEAN   ImmediateOnFirstByte;
} PL_VSERIAL_REQ_CTX, *PPL_VSERIAL_REQ_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VSERIAL_WDF_CTX, PlVSerialGetContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VSERIAL_FILE_CTX, PlVSerialGetFileContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VSERIAL_REQ_CTX, PlVSerialGetRequestContext)

static REGHANDLE g_PlVSerialEtwRegHandle = 0;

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
static EVT_WDF_DEVICE_FILE_CREATE EvtFileCreate;
static EVT_WDF_FILE_CLEANUP EvtFileCleanup;
static EVT_WDF_FILE_CLOSE EvtFileClose;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtIoDeviceControl;
static EVT_WDF_IO_QUEUE_IO_READ EvtIoRead;
static EVT_WDF_IO_QUEUE_IO_WRITE EvtIoWrite;
static EVT_WDF_TIMER EvtIoTimer;
static EVT_WDF_IO_IN_CALLER_CONTEXT EvtIoInCallerContext;

static VOID PlVSerialTraceEmit(USHORT EventId,
                               UCHAR Level,
                               uint64_t SessionId,
                               uint64_t RequestId,
                               uint64_t DeviceId,
                               uint32_t Generation,
                               uint32_t Code,
                               LONG Status) {
    EVENT_DESCRIPTOR desc;
    EVENT_DATA_DESCRIPTOR data[6];

    if (g_PlVSerialEtwRegHandle == 0) {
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
    (void)EventWrite(g_PlVSerialEtwRegHandle, &desc, 6u, data);
}

static VOID PlVSerialRecordOrder(_In_ PPL_VSERIAL_WDF_CTX ctx,
                                 uint32_t stage,
                                 uint32_t ioctl,
                                 uint32_t in_mask,
                                 uint32_t core_wait_mask,
                                 uint32_t queued_waits,
                                 LONG status) {
    LARGE_INTEGER qpc;
    uint32_t pid = GetCurrentProcessId();
    uint32_t tid = GetCurrentThreadId();
    LONG s;
    PL_VSERIAL_ORDER_REC* slot;

    qpc.QuadPart = 0;
    (void)QueryPerformanceCounter(&qpc);
    s = InterlockedIncrement(&ctx->OrderTraceSeq);
    slot = &ctx->OrderTraceRing[(uint32_t)(s - 1) % PL_VSERIAL_ORDER_RING_CAP];
    slot->qpc = qpc.QuadPart;
    slot->seq = (uint32_t)s;
    slot->pid = pid;
    slot->tid = tid;
    slot->stage = stage;
    slot->ioctl = ioctl;
    slot->in_mask = in_mask;
    slot->core_wait_mask = core_wait_mask;
    slot->queued_waits = queued_waits;
    slot->status = (int32_t)status;
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_IOCTL,
                       4u,
                       (uint64_t)stage,
                       (uint64_t)(uint32_t)s,
                       (uint64_t)tid,
                       ioctl,
                       (in_mask & 0xFFFFu) | ((core_wait_mask & 0xFFFFu) << 16),
                       status);
}

_Use_decl_annotations_
static VOID EvtIoInCallerContext(WDFDEVICE Device, WDFREQUEST Request) {
    WDF_REQUEST_PARAMETERS params;
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    NTSTATUS status;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if (params.Type == WdfRequestTypeDeviceControl) {
        ULONG ioctl = params.Parameters.DeviceIoControl.IoControlCode;
        if (ioctl == IOCTL_SERIAL_WAIT_ON_MASK || ioctl == IOCTL_SERIAL_SET_WAIT_MASK) {
            uint32_t inMask = 0u;
            uint32_t coreMask = 0xFFFFFFFFu;
            if (ioctl == IOCTL_SERIAL_SET_WAIT_MASK) {
                inMask = 0xFFFFFFFFu;
                if (params.Parameters.DeviceIoControl.InputBufferLength >= sizeof(ULONG)) {
                    PULONG pMask = NULL;
                    if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID*)&pMask, NULL)) && pMask != NULL) {
                        inMask = (uint32_t)(*pMask);
                    }
                }
            }
            if (ctx->Core != NULL) {
                coreMask = ctx->Core->wait_mask;
            }
            PlVSerialRecordOrder(ctx, 1u, ioctl, inMask, coreMask, 0u, STATUS_SUCCESS);
        }
    }

    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status)) {
        WdfRequestCompleteWithInformation(Request, status, 0u);
    }
}

static BOOLEAN PlVSerialIsControlFileName(_In_opt_ PCUNICODE_STRING Name) {
    static const WCHAR kCtlRef[] = L"\\Control";
    const size_t kChars = (sizeof(kCtlRef) / sizeof(WCHAR)) - 1u;
    size_t i;
    if (Name == NULL || Name->Buffer == NULL || Name->Length != (USHORT)(kChars * sizeof(WCHAR))) {
        return FALSE;
    }
    for (i = 0u; i < kChars; ++i) {
        WCHAR a = Name->Buffer[i];
        WCHAR b = kCtlRef[i];
        if (a >= L'A' && a <= L'Z') a = (WCHAR)(a + (L'a' - L'A'));
        if (b >= L'A' && b <= L'Z') b = (WCHAR)(b + (L'a' - L'A'));
        if (a != b) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN PlVSerialIsControlRequest(_In_ WDFREQUEST Request) {
    WDFFILEOBJECT fileObj = WdfRequestGetFileObject(Request);
    if (fileObj == NULL) {
        return FALSE;
    }
    return PlVSerialGetFileContext(fileObj)->IsControl;
}

static VOID PlVSerialArmIoTimer(_In_ PPL_VSERIAL_WDF_CTX ctx) {
    BOOLEAN active = FALSE;
    WDFTIMER timer = NULL;
    if (ctx->Lock == NULL) {
        return;
    }
    WdfWaitLockAcquire(ctx->Lock, NULL);
    active = ctx->QueuesActive;
    timer = ctx->IoTimer;
    WdfWaitLockRelease(ctx->Lock);
    if (active && timer != NULL) {
        (void)WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(10));
    }
}

static VOID PlVSerialRearmTimerIfNeeded(_In_ PPL_VSERIAL_WDF_CTX ctx) {
    ULONG rCount = 0u;
    ULONG wCount = 0u;
    WDFQUEUE rq = NULL;
    WDFQUEUE wq = NULL;
    WDFTIMER timer = NULL;
    BOOLEAN active = FALSE;

    if (ctx->Lock == NULL) {
        return;
    }
    WdfWaitLockAcquire(ctx->Lock, NULL);
    active = ctx->QueuesActive;
    rq = ctx->ReadQueue;
    wq = ctx->WriteQueue;
    timer = ctx->IoTimer;
    WdfWaitLockRelease(ctx->Lock);
    if (!active || timer == NULL) {
        return;
    }
    if (rq != NULL) {
        (void)WdfIoQueueGetState(rq, &rCount, NULL);
    }
    if (wq != NULL) {
        (void)WdfIoQueueGetState(wq, &wCount, NULL);
    }
    if (rCount > 0u || wCount > 0u) {
        (void)WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(10));
    }
}

static ULONG PlVSerialCancelQueueRequests(_In_ PPL_VSERIAL_WDF_CTX ctx,
                                          _In_opt_ WDFQUEUE Queue,
                                          _In_opt_ WDFFILEOBJECT MatchFileObject,
                                          uint64_t MatchRequestId,
                                          uint64_t MatchSessionId,
                                          NTSTATUS CompleteStatus) {
    WDFREQUEST prevReq = NULL;
    ULONG cancelled = 0u;
    BOOLEAN active = FALSE;

    if (Queue == NULL || ctx->Lock == NULL) {
        return 0u;
    }
    WdfWaitLockAcquire(ctx->Lock, NULL);
    active = ctx->QueuesActive;
    WdfWaitLockRelease(ctx->Lock);
    if (!active) {
        return 0u;
    }

    for (;;) {
        WDFREQUEST req = NULL;
        NTSTATUS findSt = WdfIoQueueFindRequest(Queue, prevReq, MatchFileObject, NULL, &req);
        if (prevReq != NULL) {
            WdfObjectDereference(prevReq);
            prevReq = NULL;
        }
        if (findSt == STATUS_NOT_FOUND) {
            /* prevReq was removed concurrently; restart scan from head */
            continue;
        }
        if (findSt == STATUS_NO_MORE_ENTRIES || !NT_SUCCESS(findSt) || req == NULL) {
            break;
        }

        {
            BOOLEAN match = TRUE;
            if (MatchRequestId != 0u || MatchSessionId != 0u) {
                PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(req);
                if (MatchRequestId != 0u && rctx->RequestId != MatchRequestId) {
                    match = FALSE;
                }
                if (MatchSessionId != 0u && rctx->SessionId != MatchSessionId) {
                    match = FALSE;
                }
            }

            if (match) {
                WDFREQUEST retrieved = NULL;
                NTSTATUS retSt = WdfIoQueueRetrieveFoundRequest(Queue, req, &retrieved);
                WdfObjectDereference(req);
                if (NT_SUCCESS(retSt) && retrieved != NULL) {
                    PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(retrieved);
                    size_t info = (CompleteStatus == STATUS_CANCELLED || CompleteStatus == STATUS_DEVICE_REMOVED)
                        ? 0u
                        : rctx->BytesDone;
                    WdfRequestCompleteWithInformation(retrieved, CompleteStatus, info);
                    cancelled++;
                }
                prevReq = NULL;
            } else {
                prevReq = req;
            }
        }
    }
    return cancelled;
}

static VOID PlVSerialDrainPollQueue(_In_ WDFDEVICE Device) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    if (ctx->PollQueue == NULL || ctx->Core == NULL || ctx->Lock == NULL) {
        return;
    }

    for (;;) {
        WDFREQUEST req = NULL;
        PVOID outBuf = NULL;
        size_t outLen = 0u;
        BOOLEAN active = FALSE;
        size_t evCount = 0u;
        NTSTATUS st;

        WdfWaitLockAcquire(ctx->Lock, NULL);
        active = ctx->QueuesActive;
        evCount = (ctx->Core != NULL) ? ctx->Core->event_count : 0u;
        if (active && evCount > 0u) {
            st = WdfIoQueueRetrieveNextRequest(ctx->PollQueue, &req);
        } else {
            st = STATUS_NO_MORE_ENTRIES;
        }
        WdfWaitLockRelease(ctx->Lock);

        if (!NT_SUCCESS(st) || req == NULL) {
            break;
        }

        {
            PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(req);
            WDFFILEOBJECT fobj = WdfRequestGetFileObject(req);
            uint64_t sessId = rctx->SessionId;
            size_t written = 0u;
            PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;

            if (sessId == 0u && fobj != NULL) {
                sessId = PlVSerialGetFileContext(fobj)->SessionId;
            }
            st = WdfRequestRetrieveOutputBuffer(req, PL_CONTRACT_HEADER_SIZE, &outBuf, &outLen);
            if (!NT_SUCCESS(st)) {
                WdfRequestCompleteWithInformation(req, st, 0u);
                continue;
            }

            WdfWaitLockAcquire(ctx->Lock, NULL);
            if (ctx->Core != NULL) {
                cst = pl_vserial_core_pop_event_frame(
                    ctx->Core, sessId, rctx->RequestId, (uint8_t*)outBuf, outLen, &written);
            }
            if (cst == PL_CSTATUS_OK) {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, written);
            } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(req, STATUS_DEVICE_REMOVED, 0u);
            } else if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(req, STATUS_BUFFER_TOO_SMALL, 0u);
            } else if (ctx->Core != NULL && !ctx->Core->surprise_removed && ctx->QueuesActive) {
                NTSTATUS fwdSt = WdfRequestRequeue(req);
                WdfWaitLockRelease(ctx->Lock);
                if (!NT_SUCCESS(fwdSt)) {
                    WdfRequestCompleteWithInformation(req, fwdSt, 0u);
                }
                break;
            } else {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(req, STATUS_CANCELLED, 0u);
            }
        }
    }
}

static VOID PlVSerialNotifyBrokerTx(_In_ WDFDEVICE Device, _In_ PPL_VSERIAL_WDF_CTX ctx) {
    uint8_t pay[4];
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Core != NULL) {
        pl_le32_write(pay, (uint32_t)ctx->Core->tx_count);
        (void)pl_vserial_core_push_event(ctx->Core, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, pay, sizeof(pay));
    }
    WdfWaitLockRelease(ctx->Lock);
    PlVSerialDrainPollQueue(Device);
}

static VOID PlVSerialDrainWaitMaskQueue(_In_ WDFDEVICE Device, BOOLEAN ForceCompleteZero) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    if (ctx->WaitMaskQueue == NULL || ctx->Core == NULL || ctx->Lock == NULL) {
        return;
    }

    for (;;) {
        WDFREQUEST req = NULL;
        uint32_t triggered = 0u;
        BOOLEAN removed = FALSE;
        NTSTATUS st = STATUS_NO_MORE_ENTRIES;

        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->QueuesActive && ctx->Core != NULL) {
            removed = ctx->Core->surprise_removed ? TRUE : FALSE;
            triggered = ctx->Core->event_history_mask & ctx->Core->wait_mask;
            if (ForceCompleteZero || removed || triggered != 0u) {
                st = WdfIoQueueRetrieveNextRequest(ctx->WaitMaskQueue, &req);
                if (NT_SUCCESS(st) && req != NULL && !ForceCompleteZero && !removed) {
                    ctx->Core->event_history_mask &= ~triggered;
                }
            }
        }
        WdfWaitLockRelease(ctx->Lock);

        if (!NT_SUCCESS(st) || req == NULL) {
            break;
        }
        if (removed) {
            WdfRequestCompleteWithInformation(req, STATUS_DEVICE_REMOVED, 0u);
        } else {
            PULONG outMask = NULL;
            size_t outLen = 0u;
            NTSTATUS bufSt = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID*)&outMask, &outLen);
            if (NT_SUCCESS(bufSt) && outMask != NULL && outLen >= sizeof(ULONG)) {
                *outMask = ForceCompleteZero ? 0u : triggered;
                WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, sizeof(ULONG));
            } else {
                WdfRequestCompleteWithInformation(req, STATUS_BUFFER_TOO_SMALL, 0u);
            }
        }
    }
}

static VOID PlVSerialDrainReadQueue(_In_ WDFDEVICE Device) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    ULONGLONG now;
    if (ctx->ReadQueue == NULL || ctx->Core == NULL || ctx->Lock == NULL) {
        return;
    }

    for (;;) {
        WDFREQUEST req = NULL;
        PVOID outBuf = NULL;
        size_t outLen = 0u;
        PPL_VSERIAL_REQ_CTX rctx;
        BOOLEAN completeNow = FALSE;
        NTSTATUS completeSt = STATUS_SUCCESS;
        size_t completeInfo = 0u;
        NTSTATUS st = STATUS_NO_MORE_ENTRIES;

        now = GetTickCount64();
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->QueuesActive && ctx->Core != NULL) {
            st = WdfIoQueueRetrieveNextRequest(ctx->ReadQueue, &req);
        }
        if (!NT_SUCCESS(st) || req == NULL) {
            WdfWaitLockRelease(ctx->Lock);
            break;
        }

        rctx = PlVSerialGetRequestContext(req);
        if (ctx->Core == NULL || ctx->Core->surprise_removed) {
            completeNow = TRUE;
            completeSt = STATUS_DEVICE_REMOVED;
            completeInfo = 0u;
        } else {
            NTSTATUS bufSt = WdfRequestRetrieveOutputBuffer(req, rctx->TotalLen, &outBuf, &outLen);
            if (!NT_SUCCESS(bufSt) || outBuf == NULL || outLen < rctx->TotalLen) {
                completeNow = TRUE;
                completeSt = STATUS_BUFFER_TOO_SMALL;
                completeInfo = 0u;
            } else {
                size_t want = rctx->TotalLen - rctx->BytesDone;
                PlContractStatus cst = PL_CSTATUS_OK;
                size_t got = pl_vserial_core_app_read(
                    ctx->Core, ((uint8_t*)outBuf) + rctx->BytesDone, want, &cst);
                if (got > 0u) {
                    rctx->BytesDone += got;
                    rctx->LastByteTick = now;
                }
                if (rctx->BytesDone >= rctx->TotalLen) {
                    completeNow = TRUE;
                    completeSt = STATUS_SUCCESS;
                    completeInfo = rctx->BytesDone;
                } else if (rctx->ImmediateOnFirstByte && rctx->BytesDone > 0u) {
                    completeNow = TRUE;
                    completeSt = STATUS_SUCCESS;
                    completeInfo = rctx->BytesDone;
                } else if (rctx->HasTotalTimeout && now >= rctx->TotalDeadlineTick) {
                    completeNow = TRUE;
                    completeSt = STATUS_TIMEOUT;
                    completeInfo = rctx->BytesDone;
                } else if (rctx->HasIntervalTimeout && rctx->BytesDone > 0u &&
                           now >= rctx->LastByteTick + (ULONGLONG)rctx->IntervalTimeoutMs) {
                    completeNow = TRUE;
                    completeSt = STATUS_TIMEOUT;
                    completeInfo = rctx->BytesDone;
                } else if (ctx->QueuesActive) {
                    NTSTATUS fwdSt = WdfRequestRequeue(req);
                    WdfWaitLockRelease(ctx->Lock);
                    if (!NT_SUCCESS(fwdSt)) {
                        WdfRequestCompleteWithInformation(req, fwdSt, 0u);
                    }
                    break;
                } else {
                    completeNow = TRUE;
                    completeSt = STATUS_CANCELLED;
                    completeInfo = 0u;
                }
            }
        }
        WdfWaitLockRelease(ctx->Lock);

        if (completeNow) {
            WdfRequestCompleteWithInformation(req, completeSt, completeInfo);
        }
    }
}

static VOID PlVSerialDrainWriteQueue(_In_ WDFDEVICE Device) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    BOOLEAN pushedAny = FALSE;
    if (ctx->WriteQueue == NULL || ctx->Core == NULL || ctx->Lock == NULL) {
        return;
    }

    for (;;) {
        WDFREQUEST req = NULL;
        PVOID inBuf = NULL;
        size_t inLen = 0u;
        PPL_VSERIAL_REQ_CTX rctx;
        BOOLEAN completeNow = FALSE;
        NTSTATUS completeSt = STATUS_SUCCESS;
        size_t completeInfo = 0u;
        ULONGLONG now = GetTickCount64();
        NTSTATUS st = STATUS_NO_MORE_ENTRIES;

        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->QueuesActive && ctx->Core != NULL) {
            st = WdfIoQueueRetrieveNextRequest(ctx->WriteQueue, &req);
        }
        if (!NT_SUCCESS(st) || req == NULL) {
            WdfWaitLockRelease(ctx->Lock);
            break;
        }

        rctx = PlVSerialGetRequestContext(req);
        if (ctx->Core == NULL || ctx->Core->surprise_removed) {
            completeNow = TRUE;
            completeSt = STATUS_DEVICE_REMOVED;
            completeInfo = 0u;
        } else {
            NTSTATUS bufSt = WdfRequestRetrieveInputBuffer(req, rctx->TotalLen, &inBuf, &inLen);
            if (!NT_SUCCESS(bufSt) || inBuf == NULL || inLen < rctx->TotalLen) {
                completeNow = TRUE;
                completeSt = STATUS_BUFFER_TOO_SMALL;
                completeInfo = 0u;
            } else {
                size_t want = rctx->TotalLen - rctx->BytesDone;
                PlContractStatus cst = PL_CSTATUS_OK;
                size_t wrote = pl_vserial_core_app_write(
                    ctx->Core, ((const uint8_t*)inBuf) + rctx->BytesDone, want, &cst);
                if (wrote > 0u) {
                    rctx->BytesDone += wrote;
                    pushedAny = TRUE;
                }
                if (rctx->BytesDone >= rctx->TotalLen) {
                    completeNow = TRUE;
                    completeSt = STATUS_SUCCESS;
                    completeInfo = rctx->BytesDone;
                } else if (rctx->HasTotalTimeout && now >= rctx->TotalDeadlineTick) {
                    completeNow = TRUE;
                    completeSt = STATUS_TIMEOUT;
                    completeInfo = rctx->BytesDone;
                } else if (ctx->QueuesActive) {
                    NTSTATUS fwdSt = WdfRequestRequeue(req);
                    WdfWaitLockRelease(ctx->Lock);
                    if (!NT_SUCCESS(fwdSt)) {
                        WdfRequestCompleteWithInformation(req, fwdSt, 0u);
                    }
                    break;
                } else {
                    completeNow = TRUE;
                    completeSt = STATUS_CANCELLED;
                    completeInfo = 0u;
                }
            }
        }
        WdfWaitLockRelease(ctx->Lock);

        if (completeNow) {
            WdfRequestCompleteWithInformation(req, completeSt, completeInfo);
        }
    }

    if (pushedAny) {
        PlVSerialNotifyBrokerTx(Device, ctx);
    }
}

static VOID PlVSerialRemoveDevicemapEntry(_In_ WDFDEVICE Device, _In_ PPL_VSERIAL_WDF_CTX ctx) {
    WCHAR pdoCopy[256];
    BOOLEAN shouldRemove = FALSE;
    static const WCHAR kSerialMap[] = L"SERIALCOMM";
    UNICODE_STRING mapUs;
    UNICODE_STRING pdoUs;
    WDFKEY key = NULL;
    size_t pdoChars = 0u;

    memset(pdoCopy, 0, sizeof(pdoCopy));
    if (ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->CreatedDevicemapEntry && ctx->PdoName[0] != L'\0') {
            ctx->CreatedDevicemapEntry = FALSE;
            memcpy(pdoCopy, ctx->PdoName, sizeof(pdoCopy));
            pdoCopy[255] = L'\0';
            shouldRemove = TRUE;
        }
        WdfWaitLockRelease(ctx->Lock);
    }
    if (!shouldRemove) {
        return;
    }

    pdoChars = wcsnlen(pdoCopy, 255u);
    if (pdoChars == 0u) {
        return;
    }
    mapUs.Buffer = (PWSTR)kSerialMap;
    mapUs.Length = (USHORT)(sizeof(kSerialMap) - sizeof(WCHAR));
    mapUs.MaximumLength = (USHORT)sizeof(kSerialMap);
    pdoUs.Buffer = pdoCopy;
    pdoUs.Length = (USHORT)(pdoChars * sizeof(WCHAR));
    pdoUs.MaximumLength = (USHORT)((pdoChars + 1u) * sizeof(WCHAR));

    if (NT_SUCCESS(WdfDeviceOpenDevicemapKey(Device, &mapUs, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)) &&
        key != NULL) {
        /* Remove only this device's value; never delete the shared SERIALCOMM key */
        (void)WdfRegistryRemoveValue(key, &pdoUs);
        WdfRegistryClose(key);
    }
}

static NTSTATUS PlVSerialConfigureComName(_In_ WDFDEVICE Device, _In_ PPL_VSERIAL_WDF_CTX ctx) {
    static const WCHAR kPortNameVal[] = L"PortName";
    static const WCHAR kSymPrefix[] = L"\\DosDevices\\Global\\";
    static const WCHAR kSerialMap[] = L"SERIALCOMM";
    UNICODE_STRING valNameUs;
    UNICODE_STRING portUs;
    UNICODE_STRING symUs;
    UNICODE_STRING mapUs;
    UNICODE_STRING pdoUs;
    WDFKEY devKey = NULL;
    WDFKEY mapKey = NULL;
    WCHAR portBuf[32];
    WCHAR symBuf[64];
    USHORT portByteLen = 0u;
    size_t portChars = 0u;
    const size_t prefixChars = (sizeof(kSymPrefix) / sizeof(WCHAR)) - 1u;
    ULONG pdoBytes = 0u;
    NTSTATUS status;

    memset(portBuf, 0, sizeof(portBuf));
    memset(symBuf, 0, sizeof(symBuf));

    status = WdfDeviceOpenRegistryKey(
        Device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &devKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    valNameUs.Buffer = (PWSTR)kPortNameVal;
    valNameUs.Length = (USHORT)(sizeof(kPortNameVal) - sizeof(WCHAR));
    valNameUs.MaximumLength = (USHORT)sizeof(kPortNameVal);
    portUs.Buffer = portBuf;
    portUs.Length = 0u;
    portUs.MaximumLength = (USHORT)(sizeof(portBuf) - sizeof(WCHAR));

    status = WdfRegistryQueryUnicodeString(devKey, &valNameUs, &portByteLen, &portUs);
    WdfRegistryClose(devKey);
    devKey = NULL;
    if (!NT_SUCCESS(status)) {
        return status;
    }

    portChars = (size_t)portUs.Length / sizeof(WCHAR);
    if (portChars > 31u) {
        portChars = 31u;
    }
    while (portChars > 0u && portBuf[portChars - 1u] == L'\0') {
        portChars--;
    }
    portBuf[portChars] = L'\0';
    if (portChars == 0u || prefixChars + portChars >= (sizeof(symBuf) / sizeof(WCHAR))) {
        return STATUS_INVALID_PARAMETER;
    }

    memcpy(symBuf, kSymPrefix, prefixChars * sizeof(WCHAR));
    memcpy(symBuf + prefixChars, portBuf, portChars * sizeof(WCHAR));
    symBuf[prefixChars + portChars] = L'\0';
    symUs.Buffer = symBuf;
    symUs.Length = (USHORT)((prefixChars + portChars) * sizeof(WCHAR));
    symUs.MaximumLength = (USHORT)((prefixChars + portChars + 1u) * sizeof(WCHAR));

    status = WdfDeviceCreateSymbolicLink(Device, &symUs);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    memcpy(ctx->ComPortName, portBuf, (portChars + 1u) * sizeof(WCHAR));
    ctx->HasSymbolicLink = TRUE;

    status = WdfDeviceQueryProperty(
        Device,
        DevicePropertyPhysicalDeviceObjectName,
        (ULONG)(sizeof(ctx->PdoName) - sizeof(WCHAR)),
        ctx->PdoName,
        &pdoBytes);
    if (NT_SUCCESS(status) && pdoBytes >= sizeof(WCHAR)) {
        size_t pdoChars = wcsnlen(ctx->PdoName, 255u);
        ctx->PdoName[pdoChars] = L'\0';
        if (pdoChars > 0u) {
            mapUs.Buffer = (PWSTR)kSerialMap;
            mapUs.Length = (USHORT)(sizeof(kSerialMap) - sizeof(WCHAR));
            mapUs.MaximumLength = (USHORT)sizeof(kSerialMap);
            pdoUs.Buffer = ctx->PdoName;
            pdoUs.Length = (USHORT)(pdoChars * sizeof(WCHAR));
            pdoUs.MaximumLength = (USHORT)((pdoChars + 1u) * sizeof(WCHAR));
            portUs.Buffer = ctx->ComPortName;
            portUs.Length = (USHORT)(portChars * sizeof(WCHAR));
            portUs.MaximumLength = (USHORT)((portChars + 1u) * sizeof(WCHAR));

            if (NT_SUCCESS(WdfDeviceOpenDevicemapKey(
                    Device, &mapUs, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &mapKey)) &&
                mapKey != NULL) {
                if (NT_SUCCESS(WdfRegistryAssignUnicodeString(mapKey, &pdoUs, &portUs))) {
                    ctx->CreatedDevicemapEntry = TRUE;
                }
                WdfRegistryClose(mapKey);
            }
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtIoTimer(WDFTIMER Timer) {
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PlVSerialDrainReadQueue(device);
    PlVSerialDrainWriteQueue(device);
    PlVSerialRearmTimerIfNeeded(ctx);
}

static VOID PlVSerialHandleControlIoctl(_In_ WDFDEVICE Device,
                                        _In_ PPL_VSERIAL_WDF_CTX ctx,
                                        _In_ WDFREQUEST Request,
                                        size_t OutputBufferLength,
                                        size_t InputBufferLength,
                                        ULONG IoControlCode) {
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0u;
    WDFFILEOBJECT fobj = WdfRequestGetFileObject(Request);

    if (!PlVSerialIsControlRequest(Request)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INVALID_DEVICE_REQUEST, 0u);
        return;
    }

    if (IoControlCode == IOCTL_PL_TRANSACT) {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status) && inBuf != NULL && outBuf != NULL) {
            PlContractHeader reqHdr;
            PlContractHeader respHdr;
            const uint8_t* reqPay = NULL;
            size_t reqPayLen = 0u;
            bool reqValid;
            bool hasCancelPay = false;
            uint64_t cancelTargetReqId = 0u;
            bool hasSurpriseRemoveFlag = false;
            bool triggerSurpriseRemoval = false;
            bool drainRead = false;
            bool drainWrite = false;
            bool drainWait = false;
            PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;

            memset(&reqHdr, 0, sizeof(reqHdr));
            memset(&respHdr, 0, sizeof(respHdr));
            reqValid = (pl_contract_validate_frame(
                (const uint8_t*)inBuf, InputBufferLength, &reqHdr, &reqPay, &reqPayLen) == PL_CSTATUS_OK);
            if (reqValid) {
                if (fobj != NULL && reqHdr.session_id != 0u) {
                    PlVSerialGetFileContext(fobj)->SessionId = reqHdr.session_id;
                }
                if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_CANCEL &&
                    reqPay != NULL && reqPayLen == PL_CANCEL_PAYLOAD_SIZE) {
                    PlCancelPayload cp;
                    memset(&cp, 0, sizeof(cp));
                    if (pl_cancel_decode(reqPay, reqPayLen, &cp) == PL_CSTATUS_OK) {
                        hasCancelPay = true;
                        cancelTargetReqId = cp.target_request_id;
                    }
                } else if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_DEVICE_REMOVE &&
                           reqPay != NULL && reqPayLen == PL_DEVICE_REMOVE_SIZE) {
                    PlDeviceRemoveReq rem;
                    memset(&rem, 0, sizeof(rem));
                    if (pl_device_remove_decode(reqPay, reqPayLen, &rem) == PL_CSTATUS_OK &&
                        (rem.flags & PL_DEVICE_REMOVE_FLAG_SURPRISE) != 0u) {
                        hasSurpriseRemoveFlag = true;
                    }
                }
            }

            WdfWaitLockAcquire(ctx->Lock, NULL);
            if (ctx->Core != NULL) {
                cst = pl_vserial_core_handle_frame(
                    ctx->Core, (const uint8_t*)inBuf, InputBufferLength,
                    (uint8_t*)outBuf, OutputBufferLength, &bytesReturned);
                if (cst == PL_CSTATUS_OK && reqValid &&
                    pl_contract_decode_header((const uint8_t*)outBuf, bytesReturned, &respHdr) == PL_CSTATUS_OK &&
                    respHdr.status == PL_CSTATUS_OK) {
                    if (reqHdr.family_id == PL_FAMILY_SERIAL) {
                        if (reqHdr.op_code == PL_SERIAL_OP_RX_DATA) {
                            drainRead = true;
                            drainWait = true;
                        } else if (reqHdr.op_code == PL_SERIAL_OP_TX_DATA) {
                            drainWrite = true;
                            drainWait = true;
                        } else if (reqHdr.op_code == PL_SERIAL_OP_SET_MODEM_LINES ||
                                   reqHdr.op_code == PL_SERIAL_OP_SET_LINE_CODING) {
                            drainWrite = true;
                            drainWait = true;
                        } else if (reqHdr.op_code == PL_SERIAL_OP_INJECT_ERROR) {
                            drainWait = true;
                        } else if (reqHdr.op_code == PL_SERIAL_OP_PURGE) {
                            drainWrite = true;
                        }
                    } else if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_DEVICE_REMOVE) {
                        drainRead = true;
                        drainWrite = true;
                        drainWait = true;
                        if (hasSurpriseRemoveFlag) {
                            triggerSurpriseRemoval = true;
                        }
                    }
                }
            }
            WdfWaitLockRelease(ctx->Lock);

            if (drainRead)  PlVSerialDrainReadQueue(Device);
            if (drainWrite) PlVSerialDrainWriteQueue(Device);
            if (drainWait)  PlVSerialDrainWaitMaskQueue(Device, FALSE);

            if (reqValid && reqHdr.family_id == PL_FAMILY_CONTROL && cst == PL_CSTATUS_OK) {
                if (reqHdr.op_code == PL_OP_CANCEL && hasCancelPay) {
                    (void)PlVSerialCancelQueueRequests(ctx, ctx->PollQueue, NULL, cancelTargetReqId, 0u, STATUS_CANCELLED);
                } else if (reqHdr.op_code == PL_OP_SESSION_CLOSE) {
                    (void)PlVSerialCancelQueueRequests(ctx, ctx->PollQueue, fobj, 0u, reqHdr.session_id, STATUS_CANCELLED);
                } else if (reqHdr.op_code == PL_OP_DEVICE_REMOVE) {
                    PlVSerialRemoveDevicemapEntry(Device, ctx);
                    PlVSerialDrainPollQueue(Device);
                    (void)PlVSerialCancelQueueRequests(ctx, ctx->PollQueue, NULL, 0u, 0u, STATUS_DEVICE_REMOVED);
                }
            }

            if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) status = STATUS_BUFFER_TOO_SMALL;
            else if (cst == PL_CSTATUS_DEVICE_REMOVED) status = STATUS_DEVICE_REMOVED;
            else if (cst == PL_CSTATUS_OK) status = STATUS_SUCCESS;
            else status = STATUS_INVALID_PARAMETER;

            PlVSerialTraceEmit(PL_VSERIAL_TRACE_IOCTL, 4u,
                               reqValid ? reqHdr.session_id : 0u,
                               reqValid ? reqHdr.request_id : 0u,
                               1u,
                               respHdr.device_generation,
                               ((ULONG)reqHdr.family_id << 16) | reqHdr.op_code,
                               status);

            WdfRequestCompleteWithInformation(Request, status, bytesReturned);
            if (triggerSurpriseRemoval) {
                WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart);
            }
            return;
        }
    } else if (IoControlCode == IOCTL_PL_POLL_EVENT) {
        PVOID outBuf = NULL;
        uint64_t sessId = (fobj != NULL) ? PlVSerialGetFileContext(fobj)->SessionId : 0u;
        uint64_t reqId = 0u;

        if (InputBufferLength >= PL_CONTRACT_HEADER_SIZE) {
            PVOID inBuf = NULL;
            size_t inLen = 0u;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, &inLen))) {
                PlContractHeader reqHdr;
                const uint8_t* p = NULL;
                size_t pl = 0u;
                memset(&reqHdr, 0, sizeof(reqHdr));
                if (pl_contract_validate_frame((const uint8_t*)inBuf, inLen, &reqHdr, &p, &pl) != PL_CSTATUS_OK) {
                    WdfRequestCompleteWithInformation(Request, STATUS_INVALID_PARAMETER, 0u);
                    return;
                }
                reqId = reqHdr.request_id;
                if (reqHdr.session_id != 0u) {
                    sessId = reqHdr.session_id;
                    if (fobj != NULL) {
                        PlVSerialGetFileContext(fobj)->SessionId = sessId;
                    }
                }
            }
        } else if (InputBufferLength > 0u) {
            WdfRequestCompleteWithInformation(Request, STATUS_INVALID_PARAMETER, 0u);
            return;
        }

        status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        if (NT_SUCCESS(status) && outBuf != NULL) {
            PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(Request);
            rctx->RequestId = reqId;
            rctx->SessionId = sessId;

            WdfWaitLockAcquire(ctx->Lock, NULL);
            if (ctx->Core == NULL || !ctx->QueuesActive) {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
                return;
            }
            if (ctx->Core->event_count > 0u) {
                PlContractStatus cst = pl_vserial_core_pop_event_frame(
                    ctx->Core, sessId, reqId, (uint8_t*)outBuf, OutputBufferLength, &bytesReturned);
                WdfWaitLockRelease(ctx->Lock);
                status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS
                    : (cst == PL_CSTATUS_BUFFER_TOO_SMALL ? STATUS_BUFFER_TOO_SMALL : STATUS_DEVICE_REMOVED);
                WdfRequestCompleteWithInformation(Request, status, bytesReturned);
                return;
            }
            if (ctx->Core->surprise_removed) {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
                return;
            }
            status = WdfRequestForwardToIoQueue(Request, ctx->PollQueue);
            WdfWaitLockRelease(ctx->Lock);
            if (NT_SUCCESS(status)) {
                return;
            }
        }
    } else if (IoControlCode == IOCTL_PL_CANCEL_ALL) {
        PlContractHeader reqHdr;
        const uint8_t* reqPay = NULL;
        size_t reqPayLen = 0u;
        bool hasReqFrame = false;
        uint64_t sessId = (fobj != NULL) ? PlVSerialGetFileContext(fobj)->SessionId : 0u;
        ULONG cancelled = 0u;
        uint64_t devId = 1u;
        uint32_t gen = 1u;

        memset(&reqHdr, 0, sizeof(reqHdr));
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

        cancelled = PlVSerialCancelQueueRequests(
            ctx, ctx->PollQueue, hasReqFrame ? NULL : fobj, 0u, hasReqFrame ? sessId : 0u, STATUS_CANCELLED);
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->Core != NULL) {
            ctx->Core->cancelled_count += cancelled;
            devId = ctx->Core->device_id;
            gen = ctx->Core->generation;
        }
        WdfWaitLockRelease(ctx->Lock);

        status = STATUS_SUCCESS;
        if (hasReqFrame && OutputBufferLength >= PL_CONTRACT_HEADER_SIZE + 4u) {
            PVOID outBuf = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE + 4u, &outBuf, NULL))) {
                PlContractHeader resp;
                uint8_t cntBuf[4];
                memset(&resp, 0, sizeof(resp));
                pl_le32_write(cntBuf, (uint32_t)cancelled);
                pl_contract_header_init(&resp, reqHdr.family_id, reqHdr.op_code, reqHdr.request_id, sessId, devId);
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
        PlVSerialTraceEmit(PL_VSERIAL_TRACE_IOCTL, 4u, sessId, cancelled, devId, gen, IOCTL_PL_CANCEL_ALL, status);
    } else if (IoControlCode == IOCTL_PL_VSERIAL_DUMP_TRACE) {
        PVOID outBuf = NULL;
        size_t outLen = 0u;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(PL_VSERIAL_ORDER_DUMP), &outBuf, &outLen);
        if (NT_SUCCESS(status) && outBuf != NULL && outLen >= sizeof(PL_VSERIAL_ORDER_DUMP)) {
            PL_VSERIAL_ORDER_DUMP* dump = (PL_VSERIAL_ORDER_DUMP*)outBuf;
            LARGE_INTEGER freq;
            freq.QuadPart = 0;
            (void)QueryPerformanceFrequency(&freq);
            dump->qpc_freq = freq.QuadPart;
            dump->total_written = (uint32_t)InterlockedCompareExchange(&ctx->OrderTraceSeq, 0, 0);
            dump->host_pid = GetCurrentProcessId();
            memcpy(dump->records, ctx->OrderTraceRing, sizeof(ctx->OrderTraceRing));
            bytesReturned = sizeof(PL_VSERIAL_ORDER_DUMP);
            status = STATUS_SUCCESS;
        }
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static VOID EvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                               size_t OutputBufferLength, size_t InputBufferLength,
                               ULONG IoControlCode) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    NTSTATUS status = STATUS_SUCCESS;
    size_t bytesReturned = 0u;
    BOOLEAN drainWrite = FALSE;
    BOOLEAN drainPoll = FALSE;
    BOOLEAN completeOldWaitZero = FALSE;
    BOOLEAN purgeRxAbort = FALSE;
    BOOLEAN purgeTxAbort = FALSE;
    BOOLEAN notifyTx = FALSE;

    if (IoControlCode == IOCTL_PL_TRANSACT ||
        IoControlCode == IOCTL_PL_POLL_EVENT ||
        IoControlCode == IOCTL_PL_CANCEL_ALL ||
        IoControlCode == IOCTL_PL_VSERIAL_DUMP_TRACE) {
        PlVSerialHandleControlIoctl(device, ctx, Request, OutputBufferLength, InputBufferLength, IoControlCode);
        return;
    }

    if (PlVSerialIsControlRequest(Request)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INVALID_DEVICE_REQUEST, 0u);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Core == NULL || ctx->Core->surprise_removed) {
        WdfWaitLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
        return;
    }

    switch (IoControlCode) {
        case IOCTL_SERIAL_SET_BAUD_RATE: {
            PSERIAL_BAUD_RATE br = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_BAUD_RATE), (PVOID*)&br, NULL);
            if (NT_SUCCESS(status)) {
                if (br->BaudRate == 0u || br->BaudRate > 12000000u) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    uint8_t lcRaw[PL_SERIAL_LINE_CODING_SIZE];
                    ctx->Core->line_coding.baud_rate = br->BaudRate;
                    if (pl_serial_line_coding_encode(&ctx->Core->line_coding, lcRaw, sizeof(lcRaw)) == PL_CSTATUS_OK) {
                        (void)pl_vserial_core_push_event(ctx->Core, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_LINE_CODING, lcRaw, sizeof(lcRaw));
                        drainPoll = TRUE;
                    }
                }
            }
            break;
        }
        case IOCTL_SERIAL_GET_BAUD_RATE: {
            PSERIAL_BAUD_RATE br = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_BAUD_RATE), (PVOID*)&br, NULL);
            if (NT_SUCCESS(status)) {
                br->BaudRate = ctx->Core->line_coding.baud_rate;
                bytesReturned = sizeof(SERIAL_BAUD_RATE);
            }
            break;
        }
        case IOCTL_SERIAL_SET_LINE_CONTROL: {
            PSERIAL_LINE_CONTROL lc = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_LINE_CONTROL), (PVOID*)&lc, NULL);
            if (NT_SUCCESS(status)) {
                if (lc->WordLength < 5u || lc->WordLength > 8u ||
                    (lc->StopBits != STOP_BIT_1 && lc->StopBits != STOP_BITS_1_5 && lc->StopBits != STOP_BITS_2) ||
                    (lc->Parity != NO_PARITY && lc->Parity != ODD_PARITY && lc->Parity != EVEN_PARITY &&
                     lc->Parity != MARK_PARITY && lc->Parity != SPACE_PARITY)) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    uint8_t lcRaw[PL_SERIAL_LINE_CODING_SIZE];
                    ctx->Core->line_coding.data_bits = lc->WordLength;
                    ctx->Core->line_coding.stop_bits = (lc->StopBits == STOP_BITS_2) ? 2u
                        : (lc->StopBits == STOP_BITS_1_5 ? 1u : 0u);
                    ctx->Core->line_coding.parity = lc->Parity;
                    if (pl_serial_line_coding_encode(&ctx->Core->line_coding, lcRaw, sizeof(lcRaw)) == PL_CSTATUS_OK) {
                        (void)pl_vserial_core_push_event(ctx->Core, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_LINE_CODING, lcRaw, sizeof(lcRaw));
                        drainPoll = TRUE;
                    }
                }
            }
            break;
        }
        case IOCTL_SERIAL_GET_LINE_CONTROL: {
            PSERIAL_LINE_CONTROL lc = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_LINE_CONTROL), (PVOID*)&lc, NULL);
            if (NT_SUCCESS(status)) {
                lc->WordLength = ctx->Core->line_coding.data_bits;
                lc->StopBits = (ctx->Core->line_coding.stop_bits == 2u) ? STOP_BITS_2
                    : (ctx->Core->line_coding.stop_bits == 1u ? STOP_BITS_1_5 : STOP_BIT_1);
                lc->Parity = ctx->Core->line_coding.parity;
                bytesReturned = sizeof(SERIAL_LINE_CONTROL);
            }
            break;
        }
        case IOCTL_SERIAL_SET_CHARS: {
            PSERIAL_CHARS ch = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_CHARS), (PVOID*)&ch, NULL);
            if (NT_SUCCESS(status)) {
                ctx->Core->eof_char = ch->EofChar;
                ctx->Core->error_char = ch->ErrorChar;
                ctx->Core->break_char = ch->BreakChar;
                ctx->Core->event_char = ch->EventChar;
                ctx->Core->xon_char = ch->XonChar;
                ctx->Core->xoff_char = ch->XoffChar;
            }
            break;
        }
        case IOCTL_SERIAL_GET_CHARS: {
            PSERIAL_CHARS ch = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_CHARS), (PVOID*)&ch, NULL);
            if (NT_SUCCESS(status)) {
                ch->EofChar = ctx->Core->eof_char;
                ch->ErrorChar = ctx->Core->error_char;
                ch->BreakChar = ctx->Core->break_char;
                ch->EventChar = ctx->Core->event_char;
                ch->XonChar = ctx->Core->xon_char;
                ch->XoffChar = ctx->Core->xoff_char;
                bytesReturned = sizeof(SERIAL_CHARS);
            }
            break;
        }
        case IOCTL_SERIAL_SET_HANDFLOW: {
            PSERIAL_HANDFLOW hf = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_HANDFLOW), (PVOID*)&hf, NULL);
            if (NT_SUCCESS(status)) {
                if ((hf->ControlHandShake & SERIAL_CONTROL_INVALID) != 0u ||
                    (hf->FlowReplace & SERIAL_FLOW_INVALID) != 0u) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    uint8_t mlRaw[PL_SERIAL_MODEM_SIZE];
                    pl_vserial_core_apply_handflow(
                        ctx->Core, hf->ControlHandShake, hf->FlowReplace, hf->XonLimit, hf->XoffLimit);
                    drainWrite = TRUE;
                    if (pl_serial_modem_encode(&ctx->Core->modem, mlRaw, sizeof(mlRaw)) == PL_CSTATUS_OK) {
                        (void)pl_vserial_core_push_event(ctx->Core, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_MODEM_LINES, mlRaw, sizeof(mlRaw));
                        drainPoll = TRUE;
                    }
                }
            }
            break;
        }
        case IOCTL_SERIAL_GET_HANDFLOW: {
            PSERIAL_HANDFLOW hf = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_HANDFLOW), (PVOID*)&hf, NULL);
            if (NT_SUCCESS(status)) {
                hf->ControlHandShake = ctx->Core->control_handshake;
                hf->FlowReplace = ctx->Core->flow_replace;
                hf->XonLimit = ctx->Core->xon_limit;
                hf->XoffLimit = ctx->Core->xoff_limit;
                bytesReturned = sizeof(SERIAL_HANDFLOW);
            }
            break;
        }
        case IOCTL_SERIAL_SET_DTR:
        case IOCTL_SERIAL_CLR_DTR:
        case IOCTL_SERIAL_SET_RTS:
        case IOCTL_SERIAL_CLR_RTS:
        case IOCTL_SERIAL_SET_BREAK_ON:
        case IOCTL_SERIAL_SET_BREAK_OFF: {
            uint8_t mlRaw[PL_SERIAL_MODEM_SIZE];
            if (IoControlCode == IOCTL_SERIAL_SET_DTR) ctx->Core->modem.lines_mask |= PL_MODEM_DTR;
            else if (IoControlCode == IOCTL_SERIAL_CLR_DTR) ctx->Core->modem.lines_mask &= ~PL_MODEM_DTR;
            else if (IoControlCode == IOCTL_SERIAL_SET_RTS) ctx->Core->modem.lines_mask |= PL_MODEM_RTS;
            else if (IoControlCode == IOCTL_SERIAL_CLR_RTS) ctx->Core->modem.lines_mask &= ~PL_MODEM_RTS;
            else if (IoControlCode == IOCTL_SERIAL_SET_BREAK_ON) {
                ctx->Core->break_on = true;
                ctx->Core->modem.lines_mask |= PL_MODEM_BREAK;
            } else {
                ctx->Core->break_on = false;
                ctx->Core->modem.lines_mask &= ~PL_MODEM_BREAK;
                drainWrite = TRUE;
            }
            if (pl_serial_modem_encode(&ctx->Core->modem, mlRaw, sizeof(mlRaw)) == PL_CSTATUS_OK) {
                (void)pl_vserial_core_push_event(ctx->Core, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_MODEM_LINES, mlRaw, sizeof(mlRaw));
                drainPoll = TRUE;
            }
            break;
        }
        case IOCTL_SERIAL_GET_DTRRTS: {
            PULONG outBits = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID*)&outBits, NULL);
            if (NT_SUCCESS(status)) {
                ULONG v = 0u;
                if ((ctx->Core->modem.lines_mask & PL_MODEM_DTR) != 0u) v |= SERIAL_DTR_STATE;
                if ((ctx->Core->modem.lines_mask & PL_MODEM_RTS) != 0u) v |= SERIAL_RTS_STATE;
                *outBits = v;
                bytesReturned = sizeof(ULONG);
            }
            break;
        }
        case IOCTL_SERIAL_GET_MODEMSTATUS: {
            PULONG ms = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID*)&ms, NULL);
            if (NT_SUCCESS(status)) {
                ULONG outMask = 0u;
                if ((ctx->Core->modem.lines_mask & PL_MODEM_CTS) != 0u) outMask |= SERIAL_CTS_STATE;
                if ((ctx->Core->modem.lines_mask & PL_MODEM_DSR) != 0u) outMask |= SERIAL_DSR_STATE;
                if ((ctx->Core->modem.lines_mask & PL_MODEM_RI) != 0u)  outMask |= SERIAL_RI_STATE;
                if ((ctx->Core->modem.lines_mask & PL_MODEM_DCD) != 0u) outMask |= SERIAL_DCD_STATE;
                *ms = outMask;
                bytesReturned = sizeof(ULONG);
            }
            break;
        }
        case IOCTL_SERIAL_SET_WAIT_MASK: {
            PULONG mask = NULL;
            ULONG queuedWaits = 0u;
            if (ctx->WaitMaskQueue != NULL) {
                (void)WdfIoQueueGetState(ctx->WaitMaskQueue, &queuedWaits, NULL);
            }
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID*)&mask, NULL);
            PlVSerialRecordOrder(ctx, 2u, IOCTL_SERIAL_SET_WAIT_MASK,
                                 (NT_SUCCESS(status) && mask != NULL) ? (uint32_t)(*mask) : 0xFFFFFFFFu,
                                 ctx->Core->wait_mask, queuedWaits, status);
            if (NT_SUCCESS(status)) {
                ctx->Core->wait_mask = (*mask) & PL_SERIAL_EV_VALID_MASK;
                ctx->Core->event_history_mask = 0u;
                completeOldWaitZero = TRUE;
            }
            PlVSerialRecordOrder(ctx, 3u, IOCTL_SERIAL_SET_WAIT_MASK,
                                 (NT_SUCCESS(status) && mask != NULL) ? (uint32_t)(*mask) : 0xFFFFFFFFu,
                                 ctx->Core->wait_mask, queuedWaits, status);
            break;
        }
        case IOCTL_SERIAL_GET_WAIT_MASK: {
            PULONG mask = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID*)&mask, NULL);
            if (NT_SUCCESS(status)) {
                *mask = ctx->Core->wait_mask;
                bytesReturned = sizeof(ULONG);
            }
            break;
        }
        case IOCTL_SERIAL_WAIT_ON_MASK: {
            PULONG outMask = NULL;
            ULONG queuedWaits = 0u;
            if (ctx->WaitMaskQueue != NULL) {
                (void)WdfIoQueueGetState(ctx->WaitMaskQueue, &queuedWaits, NULL);
            }
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID*)&outMask, NULL);
            PlVSerialRecordOrder(ctx, 2u, IOCTL_SERIAL_WAIT_ON_MASK,
                                 0u, ctx->Core->wait_mask, queuedWaits, status);
            if (NT_SUCCESS(status)) {
                if (ctx->Core->wait_mask == 0u || queuedWaits > 0u) {
                    status = STATUS_INVALID_PARAMETER;
                    PlVSerialRecordOrder(ctx, 3u, IOCTL_SERIAL_WAIT_ON_MASK,
                                         0u, ctx->Core->wait_mask, queuedWaits, status);
                } else {
                    uint32_t hit = ctx->Core->event_history_mask & ctx->Core->wait_mask;
                    if (hit != 0u) {
                        ctx->Core->event_history_mask &= ~hit;
                        *outMask = hit;
                        bytesReturned = sizeof(ULONG);
                        PlVSerialRecordOrder(ctx, 3u, IOCTL_SERIAL_WAIT_ON_MASK,
                                             hit, ctx->Core->wait_mask, queuedWaits, status);
                    } else if (ctx->QueuesActive && ctx->WaitMaskQueue != NULL) {
                        PlVSerialRecordOrder(ctx, 3u, IOCTL_SERIAL_WAIT_ON_MASK,
                                             0u, ctx->Core->wait_mask, queuedWaits, STATUS_PENDING);
                        status = WdfRequestForwardToIoQueue(Request, ctx->WaitMaskQueue);
                        WdfWaitLockRelease(ctx->Lock);
                        if (!NT_SUCCESS(status)) {
                            WdfRequestCompleteWithInformation(Request, status, 0u);
                        }
                        return;
                    } else {
                        status = STATUS_DEVICE_REMOVED;
                        PlVSerialRecordOrder(ctx, 3u, IOCTL_SERIAL_WAIT_ON_MASK,
                                             0u, ctx->Core->wait_mask, queuedWaits, status);
                    }
                }
            } else {
                PlVSerialRecordOrder(ctx, 3u, IOCTL_SERIAL_WAIT_ON_MASK,
                                     0u, ctx->Core->wait_mask, queuedWaits, status);
            }
            break;
        }
        case IOCTL_SERIAL_GET_COMMSTATUS: {
            PSERIAL_STATUS ss = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_STATUS), (PVOID*)&ss, NULL);
            if (NT_SUCCESS(status)) {
                ULONG errs = 0u;
                ULONG hold = 0u;
                memset(ss, 0, sizeof(*ss));
                if ((ctx->Core->modem.error_mask & PL_SERERR_FRAMING) != 0u) errs |= SERIAL_ERROR_FRAMING;
                if ((ctx->Core->modem.error_mask & PL_SERERR_PARITY) != 0u)  errs |= SERIAL_ERROR_PARITY;
                if ((ctx->Core->modem.error_mask & PL_SERERR_OVERRUN) != 0u) errs |= SERIAL_ERROR_OVERRUN;
                if ((ctx->Core->modem.error_mask & PL_SERERR_BREAK) != 0u)   errs |= SERIAL_ERROR_BREAK;
                ctx->Core->modem.error_mask = 0u;

                if (((ctx->Core->control_handshake & PL_SERIAL_CTS_HANDSHAKE) != 0u) &&
                    (ctx->Core->modem.lines_mask & PL_MODEM_CTS) == 0u) {
                    hold |= SERIAL_TX_WAITING_FOR_CTS;
                }
                if (((ctx->Core->control_handshake & PL_SERIAL_DSR_HANDSHAKE) != 0u) &&
                    (ctx->Core->modem.lines_mask & PL_MODEM_DSR) == 0u) {
                    hold |= SERIAL_TX_WAITING_FOR_DSR;
                }
                if (ctx->Core->tx_paused_xoff) hold |= SERIAL_TX_WAITING_FOR_XON;
                if (ctx->Core->break_on) hold |= SERIAL_TX_WAITING_ON_BREAK;

                ss->Errors = errs;
                ss->HoldReasons = hold;
                ss->AmountInInQueue = (ULONG)ctx->Core->rx_count;
                ss->AmountInOutQueue = (ULONG)ctx->Core->tx_count;
                ss->EofReceived = ctx->Core->eof_received ? TRUE : FALSE;
                ss->WaitForImmediate = FALSE;
                bytesReturned = sizeof(SERIAL_STATUS);
            }
            break;
        }
        case IOCTL_SERIAL_SET_TIMEOUTS: {
            PSERIAL_TIMEOUTS to = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_TIMEOUTS), (PVOID*)&to, NULL);
            if (NT_SUCCESS(status)) {
                if (to->ReadIntervalTimeout == MAXDWORD &&
                    to->ReadTotalTimeoutMultiplier == MAXDWORD &&
                    to->ReadTotalTimeoutConstant == MAXDWORD) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    ctx->Core->read_interval_timeout = to->ReadIntervalTimeout;
                    ctx->Core->read_total_timeout_mult = to->ReadTotalTimeoutMultiplier;
                    ctx->Core->read_total_timeout_const = to->ReadTotalTimeoutConstant;
                    ctx->Core->write_total_timeout_mult = to->WriteTotalTimeoutMultiplier;
                    ctx->Core->write_total_timeout_const = to->WriteTotalTimeoutConstant;
                }
            }
            break;
        }
        case IOCTL_SERIAL_GET_TIMEOUTS: {
            PSERIAL_TIMEOUTS to = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_TIMEOUTS), (PVOID*)&to, NULL);
            if (NT_SUCCESS(status)) {
                to->ReadIntervalTimeout = ctx->Core->read_interval_timeout;
                to->ReadTotalTimeoutMultiplier = ctx->Core->read_total_timeout_mult;
                to->ReadTotalTimeoutConstant = ctx->Core->read_total_timeout_const;
                to->WriteTotalTimeoutMultiplier = ctx->Core->write_total_timeout_mult;
                to->WriteTotalTimeoutConstant = ctx->Core->write_total_timeout_const;
                bytesReturned = sizeof(SERIAL_TIMEOUTS);
            }
            break;
        }
        case IOCTL_SERIAL_SET_QUEUE_SIZE: {
            PSERIAL_QUEUE_SIZE qs = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_QUEUE_SIZE), (PVOID*)&qs, NULL);
            if (NT_SUCCESS(status)) {
                ctx->Core->in_queue_size = (qs->InSize > 0u && qs->InSize <= PL_VSERIAL_MAX_RING_BYTES)
                    ? qs->InSize : PL_VSERIAL_MAX_RING_BYTES;
                ctx->Core->out_queue_size = (qs->OutSize > 0u && qs->OutSize <= PL_VSERIAL_MAX_RING_BYTES)
                    ? qs->OutSize : PL_VSERIAL_MAX_RING_BYTES;
            }
            break;
        }
        case IOCTL_SERIAL_PURGE: {
            PULONG mask = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID*)&mask, NULL);
            if (NT_SUCCESS(status)) {
                ULONG m = *mask;
                if ((m & SERIAL_PURGE_RXCLEAR) != 0u) {
                    ctx->Core->rx_head = ctx->Core->rx_tail = ctx->Core->rx_count = 0u;
                }
                if ((m & SERIAL_PURGE_TXCLEAR) != 0u) {
                    ctx->Core->tx_head = ctx->Core->tx_tail = ctx->Core->tx_count = 0u;
                }
                if ((m & SERIAL_PURGE_RXABORT) != 0u) purgeRxAbort = TRUE;
                if ((m & SERIAL_PURGE_TXABORT) != 0u) purgeTxAbort = TRUE;
                if ((m & SERIAL_PURGE_TXCLEAR) != 0u) drainWrite = TRUE;
                (void)pl_vserial_core_push_event(ctx->Core, PL_FAMILY_SERIAL, PL_SERIAL_OP_PURGE, NULL, 0u);
                drainPoll = TRUE;
            }
            break;
        }
        case IOCTL_SERIAL_RESET_DEVICE:
            ctx->Core->rx_head = ctx->Core->rx_tail = ctx->Core->rx_count = 0u;
            ctx->Core->tx_head = ctx->Core->tx_tail = ctx->Core->tx_count = 0u;
            ctx->Core->modem.error_mask = 0u;
            ctx->Core->tx_paused_xoff = false;
            ctx->Core->break_on = false;
            ctx->Core->eof_received = false;
            drainWrite = TRUE;
            break;
        case IOCTL_SERIAL_IMMEDIATE_CHAR: {
            PUCHAR ch = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(UCHAR), (PVOID*)&ch, NULL);
            if (NT_SUCCESS(status)) {
                PlContractStatus cst = pl_vserial_core_app_write_immediate(ctx->Core, *ch);
                if (cst == PL_CSTATUS_OK) {
                    notifyTx = TRUE;
                } else {
                    status = STATUS_INSUFFICIENT_RESOURCES;
                }
            }
            break;
        }
        case IOCTL_SERIAL_XOFF_COUNTER: {
            PSERIAL_XOFF_COUNTER xc = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_XOFF_COUNTER), (PVOID*)&xc, NULL);
            if (NT_SUCCESS(status)) {
                (void)pl_vserial_core_app_write_immediate(ctx->Core, (uint8_t)xc->XoffChar);
                notifyTx = TRUE;
                status = STATUS_SUCCESS;
            }
            break;
        }
        case IOCTL_SERIAL_SET_XOFF:
            ctx->Core->tx_paused_xoff = true;
            break;
        case IOCTL_SERIAL_SET_XON:
            ctx->Core->tx_paused_xoff = false;
            drainWrite = TRUE;
            break;
        case IOCTL_SERIAL_LSRMST_INSERT: {
            PUCHAR esc = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(UCHAR), (PVOID*)&esc, NULL);
            if (NT_SUCCESS(status)) {
                ctx->Core->lsrmst_escape = *esc;
            }
            break;
        }
        case IOCTL_SERIAL_GET_PROPERTIES: {
            PSERIAL_COMMPROP cp = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_COMMPROP), (PVOID*)&cp, NULL);
            if (NT_SUCCESS(status)) {
                memset(cp, 0, sizeof(*cp));
                cp->PacketLength = (USHORT)sizeof(SERIAL_COMMPROP);
                cp->PacketVersion = 2u;
                cp->ServiceMask = SERIAL_SP_SERIALCOMM;
                cp->MaxTxQueue = PL_VSERIAL_MAX_RING_BYTES;
                cp->MaxRxQueue = PL_VSERIAL_MAX_RING_BYTES;
                cp->MaxBaud = SERIAL_BAUD_USER;
                cp->ProvSubType = SERIAL_SP_RS232;
                cp->ProvCapabilities = SERIAL_PCF_DTRDSR | SERIAL_PCF_RTSCTS | SERIAL_PCF_CD |
                    SERIAL_PCF_PARITY_CHECK | SERIAL_PCF_XONXOFF | SERIAL_PCF_SETXCHAR |
                    SERIAL_PCF_TOTALTIMEOUTS | SERIAL_PCF_INTTIMEOUTS;
                cp->SettableParams = SERIAL_SP_PARITY | SERIAL_SP_BAUD | SERIAL_SP_DATABITS |
                    SERIAL_SP_STOPBITS | SERIAL_SP_HANDSHAKING | SERIAL_SP_PARITY_CHECK | SERIAL_SP_CARRIER_DETECT;
                cp->SettableBaud = SERIAL_BAUD_USER | SERIAL_BAUD_075 | SERIAL_BAUD_110 | SERIAL_BAUD_300 |
                    SERIAL_BAUD_600 | SERIAL_BAUD_1200 | SERIAL_BAUD_2400 | SERIAL_BAUD_4800 |
                    SERIAL_BAUD_9600 | SERIAL_BAUD_19200 | SERIAL_BAUD_38400 | SERIAL_BAUD_57600 | SERIAL_BAUD_115200;
                cp->SettableData = SERIAL_DATABITS_5 | SERIAL_DATABITS_6 | SERIAL_DATABITS_7 | SERIAL_DATABITS_8;
                cp->SettableStopParity = SERIAL_STOPBITS_10 | SERIAL_STOPBITS_15 | SERIAL_STOPBITS_20 |
                    SERIAL_PARITY_NONE | SERIAL_PARITY_ODD | SERIAL_PARITY_EVEN | SERIAL_PARITY_MARK | SERIAL_PARITY_SPACE;
                cp->CurrentTxQueue = ctx->Core->out_queue_size;
                cp->CurrentRxQueue = ctx->Core->in_queue_size;
                bytesReturned = sizeof(SERIAL_COMMPROP);
            }
            break;
        }
        case IOCTL_SERIAL_CONFIG_SIZE: {
            PULONG sz = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID*)&sz, NULL);
            if (NT_SUCCESS(status)) {
                *sz = 0u;
                bytesReturned = sizeof(ULONG);
            }
            break;
        }
        case IOCTL_SERIAL_GET_STATS: {
            PSERIALPERF_STATS ps = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIALPERF_STATS), (PVOID*)&ps, NULL);
            if (NT_SUCCESS(status)) {
                memset(ps, 0, sizeof(*ps));
                ps->ReceivedCount = ctx->Core->rx_bytes_total;
                ps->TransmittedCount = ctx->Core->tx_bytes_total;
                ps->FrameErrorCount = ctx->Core->frame_errors;
                ps->ParityErrorCount = ctx->Core->parity_errors;
                ps->SerialOverrunErrorCount = ctx->Core->overrun_errors;
                bytesReturned = sizeof(SERIALPERF_STATS);
            }
            break;
        }
        case IOCTL_SERIAL_CLEAR_STATS:
            ctx->Core->rx_bytes_total = 0u;
            ctx->Core->tx_bytes_total = 0u;
            ctx->Core->frame_errors = 0u;
            ctx->Core->parity_errors = 0u;
            ctx->Core->overrun_errors = 0u;
            break;
        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    WdfWaitLockRelease(ctx->Lock);

    if (completeOldWaitZero) PlVSerialDrainWaitMaskQueue(device, TRUE);
    if (purgeRxAbort) (void)PlVSerialCancelQueueRequests(ctx, ctx->ReadQueue, NULL, 0u, 0u, STATUS_CANCELLED);
    if (purgeTxAbort) (void)PlVSerialCancelQueueRequests(ctx, ctx->WriteQueue, NULL, 0u, 0u, STATUS_CANCELLED);
    if (drainWrite) PlVSerialDrainWriteQueue(device);
    if (notifyTx) PlVSerialNotifyBrokerTx(device, ctx);
    else if (drainPoll) PlVSerialDrainPollQueue(device);

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static VOID EvtIoRead(WDFQUEUE Queue, WDFREQUEST Request, size_t Length) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PVOID outBuf = NULL;
    size_t outLen = 0u;
    NTSTATUS status;

    if (PlVSerialIsControlRequest(Request)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INVALID_DEVICE_REQUEST, 0u);
        return;
    }
    if (Length == 0u) {
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0u);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(Request, Length, &outBuf, &outLen);
    if (!NT_SUCCESS(status) || outBuf == NULL || outLen < Length) {
        WdfRequestCompleteWithInformation(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status, 0u);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Core == NULL || ctx->Core->surprise_removed || !ctx->QueuesActive) {
        WdfWaitLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
        return;
    }

    {
        PlContractStatus cst = PL_CSTATUS_OK;
        size_t got = pl_vserial_core_app_read(ctx->Core, (uint8_t*)outBuf, Length, &cst);
        uint32_t rInt = ctx->Core->read_interval_timeout;
        uint32_t rMult = ctx->Core->read_total_timeout_mult;
        uint32_t rConst = ctx->Core->read_total_timeout_const;
        ULONGLONG now = GetTickCount64();

        if (got >= Length) {
            WdfWaitLockRelease(ctx->Lock);
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, got);
            return;
        }
        /* Immediate return mode: ReadIntervalTimeout=MAXDWORD, mult=0, const=0 */
        if (rInt == MAXDWORD && rMult == 0u && rConst == 0u) {
            WdfWaitLockRelease(ctx->Lock);
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, got);
            return;
        }
        /* Return-immediately-if-any mode: ReadIntervalTimeout=MAXDWORD, mult=MAXDWORD, 0 < const < MAXDWORD */
        if (rInt == MAXDWORD && rMult == MAXDWORD && rConst > 0u && rConst < MAXDWORD) {
            if (got > 0u) {
                WdfWaitLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, got);
                return;
            }
            {
                PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(Request);
                memset(rctx, 0, sizeof(*rctx));
                rctx->TotalLen = Length;
                rctx->BytesDone = 0u;
                rctx->ImmediateOnFirstByte = TRUE;
                rctx->HasTotalTimeout = TRUE;
                rctx->TotalDeadlineTick = now + (ULONGLONG)rConst;
                status = WdfRequestForwardToIoQueue(Request, ctx->ReadQueue);
                WdfWaitLockRelease(ctx->Lock);
                if (NT_SUCCESS(status)) {
                    PlVSerialArmIoTimer(ctx);
                } else {
                    WdfRequestCompleteWithInformation(Request, status, 0u);
                }
                return;
            }
        }

        {
            PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(Request);
            ULONGLONG totalMs = 0u;
            BOOLEAN hasTotal = FALSE;
            BOOLEAN hasInterval = FALSE;
            if (rMult > 0u || rConst > 0u) {
                ULONGLONG prod = (ULONGLONG)rMult * (ULONGLONG)Length;
                if (rMult != 0u && prod / (ULONGLONG)rMult != (ULONGLONG)Length) {
                    prod = 0xFFFFFFFFULL;
                }
                totalMs = prod + (ULONGLONG)rConst;
                if (totalMs < prod) {
                    totalMs = 0xFFFFFFFFULL;
                }
                hasTotal = TRUE;
            }
            if (rInt > 0u && rInt != MAXDWORD) {
                hasInterval = TRUE;
            }

            memset(rctx, 0, sizeof(*rctx));
            rctx->TotalLen = Length;
            rctx->BytesDone = got;
            rctx->LastByteTick = now;
            rctx->HasTotalTimeout = hasTotal;
            rctx->TotalDeadlineTick = hasTotal ? (now + totalMs) : 0u;
            rctx->HasIntervalTimeout = hasInterval;
            rctx->IntervalTimeoutMs = rInt;
            status = WdfRequestForwardToIoQueue(Request, ctx->ReadQueue);
            WdfWaitLockRelease(ctx->Lock);
            if (NT_SUCCESS(status)) {
                if (hasTotal || hasInterval) {
                    PlVSerialArmIoTimer(ctx);
                }
            } else {
                WdfRequestCompleteWithInformation(Request, status, 0u);
            }
        }
    }
}

_Use_decl_annotations_
static VOID EvtIoWrite(WDFQUEUE Queue, WDFREQUEST Request, size_t Length) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PVOID inBuf = NULL;
    size_t inLen = 0u;
    NTSTATUS status;

    if (PlVSerialIsControlRequest(Request)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INVALID_DEVICE_REQUEST, 0u);
        return;
    }
    if (Length == 0u) {
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0u);
        return;
    }
    status = WdfRequestRetrieveInputBuffer(Request, Length, &inBuf, &inLen);
    if (!NT_SUCCESS(status) || inBuf == NULL || inLen < Length) {
        WdfRequestCompleteWithInformation(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status, 0u);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Core == NULL || ctx->Core->surprise_removed || !ctx->QueuesActive) {
        WdfWaitLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
        return;
    }

    {
        PlContractStatus cst = PL_CSTATUS_OK;
        size_t wrote = pl_vserial_core_app_write(ctx->Core, (const uint8_t*)inBuf, Length, &cst);
        if (wrote >= Length) {
            WdfWaitLockRelease(ctx->Lock);
            PlVSerialNotifyBrokerTx(device, ctx);
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, wrote);
            return;
        }

        {
            PPL_VSERIAL_REQ_CTX rctx = PlVSerialGetRequestContext(Request);
            uint32_t wMult = ctx->Core->write_total_timeout_mult;
            uint32_t wConst = ctx->Core->write_total_timeout_const;
            BOOLEAN hasTotal = (wMult > 0u || wConst > 0u) ? TRUE : FALSE;
            ULONGLONG totalMs = 0u;
            ULONGLONG now = GetTickCount64();

            if (hasTotal) {
                ULONGLONG prod = (ULONGLONG)wMult * (ULONGLONG)Length;
                if (wMult != 0u && prod / (ULONGLONG)wMult != (ULONGLONG)Length) {
                    prod = 0xFFFFFFFFULL;
                }
                totalMs = prod + (ULONGLONG)wConst;
                if (totalMs < prod) {
                    totalMs = 0xFFFFFFFFULL;
                }
            }

            memset(rctx, 0, sizeof(*rctx));
            rctx->TotalLen = Length;
            rctx->BytesDone = wrote;
            rctx->HasTotalTimeout = hasTotal;
            rctx->TotalDeadlineTick = hasTotal ? (now + totalMs) : 0u;
            status = WdfRequestForwardToIoQueue(Request, ctx->WriteQueue);
            WdfWaitLockRelease(ctx->Lock);

            if (wrote > 0u) {
                PlVSerialNotifyBrokerTx(device, ctx);
            }
            if (NT_SUCCESS(status)) {
                if (hasTotal) {
                    PlVSerialArmIoTimer(ctx);
                }
            } else {
                WdfRequestCompleteWithInformation(Request, status, wrote);
            }
        }
    }
}

_Use_decl_annotations_
static VOID EvtFileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    PPL_VSERIAL_FILE_CTX fctx;
    PCUNICODE_STRING name = NULL;
    BOOLEAN isCtl = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    if (FileObject != NULL) {
        name = WdfFileObjectGetFileName(FileObject);
        isCtl = PlVSerialIsControlFileName(name);
        fctx = PlVSerialGetFileContext(FileObject);
        fctx->IsControl = isCtl;
        fctx->SessionId = 0u;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Core == NULL) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (!isCtl) {
        if (ctx->Core->surprise_removed) {
            status = STATUS_DEVICE_REMOVED;
        } else if (ctx->DataOpenCount > 0) {
            status = STATUS_SHARING_VIOLATION;
        } else {
            ctx->DataOpenCount++;
            ctx->Core->open = true;
        }
    }
    WdfWaitLockRelease(ctx->Lock);

    PlVSerialTraceEmit(PL_VSERIAL_TRACE_SESSION, 4u, 0u, isCtl ? 1u : 0u, 1u, 0u, 0x0100u, status);
    WdfRequestComplete(Request, status);
}

_Use_decl_annotations_
static VOID EvtFileCleanup(WDFFILEOBJECT FileObject) {
    WDFDEVICE device = WdfFileObjectGetDevice(FileObject);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PPL_VSERIAL_FILE_CTX fctx = PlVSerialGetFileContext(FileObject);

    if (ctx->Lock == NULL) {
        return;
    }

    if (fctx->IsControl) {
        uint64_t sessId = fctx->SessionId;
        (void)PlVSerialCancelQueueRequests(ctx, ctx->PollQueue, FileObject, 0u, sessId, STATUS_CANCELLED);
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->Core != NULL) {
            pl_vserial_core_session_cleanup(ctx->Core, sessId);
        }
        WdfWaitLockRelease(ctx->Lock);
        PlVSerialTraceEmit(PL_VSERIAL_TRACE_SESSION, 4u, sessId, 1u, 1u, 0u, 0x0101u, STATUS_SUCCESS);
    } else {
        (void)PlVSerialCancelQueueRequests(ctx, ctx->ReadQueue, FileObject, 0u, 0u, STATUS_CANCELLED);
        (void)PlVSerialCancelQueueRequests(ctx, ctx->WriteQueue, FileObject, 0u, 0u, STATUS_CANCELLED);
        (void)PlVSerialCancelQueueRequests(ctx, ctx->WaitMaskQueue, FileObject, 0u, 0u, STATUS_CANCELLED);
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->DataOpenCount > 0) {
            ctx->DataOpenCount--;
        }
        if (ctx->DataOpenCount == 0 && ctx->Core != NULL) {
            ctx->Core->open = false;
        }
        WdfWaitLockRelease(ctx->Lock);
        PlVSerialTraceEmit(PL_VSERIAL_TRACE_SESSION, 4u, 0u, 0u, 1u, 0u, 0x0101u, STATUS_SUCCESS);
    }
}

_Use_decl_annotations_
static VOID EvtFileClose(WDFFILEOBJECT FileObject) {
    PPL_VSERIAL_FILE_CTX fctx = PlVSerialGetFileContext(FileObject);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_SESSION, 4u, fctx->SessionId, fctx->IsControl ? 1u : 0u, 1u, 0u, 0x0102u, STATUS_SUCCESS);
}

static VOID PlVSerialStopAndPurgeAll(_In_ PPL_VSERIAL_WDF_CTX ctx) {
    WDFQUEUE pq = NULL, rq = NULL, wq = NULL, mq = NULL;
    WDFTIMER tm = NULL;
    if (ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        ctx->QueuesActive = FALSE;
        pq = ctx->PollQueue;
        rq = ctx->ReadQueue;
        wq = ctx->WriteQueue;
        mq = ctx->WaitMaskQueue;
        tm = ctx->IoTimer;
        WdfWaitLockRelease(ctx->Lock);
    }
    if (tm != NULL) (void)WdfTimerStop(tm, TRUE);
    if (rq != NULL) WdfIoQueuePurgeSynchronously(rq);
    if (wq != NULL) WdfIoQueuePurgeSynchronously(wq);
    if (mq != NULL) WdfIoQueuePurgeSynchronously(mq);
    if (pq != NULL) WdfIoQueuePurgeSynchronously(pq);
}

_Use_decl_annotations_
static NTSTATUS EvtDevicePrepareHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesRaw,
                                         WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    NTSTATUS status = (ctx->Core != NULL) ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 4u, 0u, 0u, 1u,
                       ctx->Core ? ctx->Core->generation : 0u, 0x0010u, status);
    return status;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    PlVSerialStopAndPurgeAll(ctx);
    PlVSerialRemoveDevicemapEntry(Device, ctx);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 4u, 0u, 0u, 1u,
                       ctx->Core ? ctx->Core->generation : 0u, 0x0011u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    if (ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        ctx->InD0 = TRUE;
        if (ctx->Core != NULL && !ctx->Core->surprise_removed) {
            ctx->QueuesActive = TRUE;
        }
        WdfWaitLockRelease(ctx->Lock);
    }
    if (ctx->PollQueue != NULL) WdfIoQueueStart(ctx->PollQueue);
    if (ctx->ReadQueue != NULL) WdfIoQueueStart(ctx->ReadQueue);
    if (ctx->WriteQueue != NULL) WdfIoQueueStart(ctx->WriteQueue);
    if (ctx->WaitMaskQueue != NULL) WdfIoQueueStart(ctx->WaitMaskQueue);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 4u, 0u, (uint64_t)PreviousState, 1u,
                       ctx->Core ? ctx->Core->generation : 0u, 0x0020u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    if (ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        ctx->InD0 = FALSE;
        WdfWaitLockRelease(ctx->Lock);
    }
    if (TargetState == WdfPowerDeviceD3Final) {
        PlVSerialStopAndPurgeAll(ctx);
    }
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 4u, 0u, (uint64_t)TargetState, 1u,
                       ctx->Core ? ctx->Core->generation : 0u, 0x0021u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceQueryRemove(WDFDEVICE Device) {
    UNREFERENCED_PARAMETER(Device);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, 0u, 0x0030u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceQueryStop(WDFDEVICE Device) {
    UNREFERENCED_PARAMETER(Device);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, 0u, 0x0031u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtDeviceSurpriseRemoval(WDFDEVICE Device) {
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(Device);
    if (ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->Core != NULL && !ctx->Core->surprise_removed) {
            pl_vserial_core_surprise_remove(ctx->Core);
        }
        WdfWaitLockRelease(ctx->Lock);
    }
    (void)PlVSerialCancelQueueRequests(ctx, ctx->ReadQueue, NULL, 0u, 0u, STATUS_DEVICE_REMOVED);
    (void)PlVSerialCancelQueueRequests(ctx, ctx->WriteQueue, NULL, 0u, 0u, STATUS_DEVICE_REMOVED);
    (void)PlVSerialCancelQueueRequests(ctx, ctx->WaitMaskQueue, NULL, 0u, 0u, STATUS_DEVICE_REMOVED);
    PlVSerialStopAndPurgeAll(ctx);
    PlVSerialRemoveDevicemapEntry(Device, ctx);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_PNP_POWER, 3u, 0u, 0u, 1u,
                       ctx->Core ? ctx->Core->generation : 0u, 0x0040u, STATUS_DEVICE_REMOVED);
}

_Use_decl_annotations_
static VOID EvtDeviceCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);

    /*
     * Child queues/timers are already disposed by UMDF before EvtDeviceCleanup runs;
     * clear cached handles without invoking methods on them. Lock is parented to
     * WDFDRIVER and deleted in EvtDeviceDestroy.
     */
    if (ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        ctx->QueuesActive = FALSE;
        ctx->PollQueue = NULL;
        ctx->ReadQueue = NULL;
        ctx->WriteQueue = NULL;
        ctx->WaitMaskQueue = NULL;
        ctx->IoTimer = NULL;
        WdfWaitLockRelease(ctx->Lock);
    }
}

_Use_decl_annotations_
static VOID EvtDeviceDestroy(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VSERIAL_WDF_CTX ctx = PlVSerialGetContext(device);
    PlVSerialCoreState* coreToFree =
        (PlVSerialCoreState*)InterlockedExchangePointer((PVOID volatile*)&ctx->Core, NULL);
    WDFWAITLOCK waitLock =
        (WDFWAITLOCK)InterlockedExchangePointer((PVOID volatile*)&ctx->Lock, NULL);
    if (coreToFree != NULL) {
        (void)HeapFree(GetProcessHeap(), 0u, coreToFree);
    }
    if (waitLock != NULL) {
        WdfObjectDelete(waitLock);
    }
}

_Use_decl_annotations_
static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    UNREFERENCED_PARAMETER(Driver);
    static const WCHAR kCtlRefName[] = L"Control";
    UNICODE_STRING ctlRef;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_OBJECT_ATTRIBUTES fileAttrs;
    WDF_OBJECT_ATTRIBUTES reqAttrs;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_TIMER_CONFIG timerCfg;
    WDF_OBJECT_ATTRIBUTES timerAttrs;
    WDF_IO_QUEUE_CONFIG manQCfg;
    WDF_IO_QUEUE_CONFIG defQCfg;
    WDFDEVICE device = NULL;
    PPL_VSERIAL_WDF_CTX ctx;
    PlVSerialCoreState* core = NULL;
    NTSTATUS status;

    ctlRef.Buffer = (PWSTR)kCtlRefName;
    ctlRef.Length = (USHORT)(sizeof(kCtlRefName) - sizeof(WCHAR));
    ctlRef.MaximumLength = (USHORT)sizeof(kCtlRefName);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtDeviceD0Entry;
    pnp.EvtDeviceD0Exit = EvtDeviceD0Exit;
    pnp.EvtDeviceQueryRemove = EvtDeviceQueryRemove;
    pnp.EvtDeviceQueryStop = EvtDeviceQueryStop;
    pnp.EvtDeviceSurpriseRemoval = EvtDeviceSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, EvtFileCreate, EvtFileClose, EvtFileCleanup);
    fileCfg.FileObjectClass = WdfFileObjectWdfCannotUseFsContexts | WdfFileObjectCanBeOptional;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttrs, PL_VSERIAL_FILE_CTX);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, &fileAttrs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&reqAttrs, PL_VSERIAL_REQ_CTX);
    WdfDeviceInitSetRequestAttributes(DeviceInit, &reqAttrs);

    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, EvtIoInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PL_VSERIAL_WDF_CTX);
    attrs.EvtCleanupCallback = EvtDeviceCleanup;
    attrs.EvtDestroyCallback = EvtDeviceDestroy;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = PlVSerialGetContext(device);
    memset(ctx, 0, sizeof(*ctx));

    core = (PlVSerialCoreState*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PlVSerialCoreState));
    if (core == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    pl_vserial_core_init(core, 1u);
    ctx->Core = core;

    /* Parent Lock to WDFDRIVER (default parent) so it outlives child disposal */
    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_COMPORT, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_PL_VSERIAL_CTL, &ctlRef);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = PlVSerialConfigureComName(device, ctx);
    if (!NT_SUCCESS(status)) {
        PlVSerialTraceEmit(PL_VSERIAL_TRACE_DRIVER, 2u, 0u, 0u, 1u, 1u, 0x0003u, status);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&manQCfg, WdfIoQueueDispatchManual);
    manQCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &manQCfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->PollQueue);
    if (!NT_SUCCESS(status)) return status;
    status = WdfIoQueueCreate(device, &manQCfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->ReadQueue);
    if (!NT_SUCCESS(status)) return status;
    status = WdfIoQueueCreate(device, &manQCfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->WriteQueue);
    if (!NT_SUCCESS(status)) return status;
    status = WdfIoQueueCreate(device, &manQCfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->WaitMaskQueue);
    if (!NT_SUCCESS(status)) return status;

    WDF_TIMER_CONFIG_INIT(&timerCfg, EvtIoTimer);
    timerCfg.TolerableDelay = 0u;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject = device;
    timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerCfg, &timerAttrs, &ctx->IoTimer);
    if (!NT_SUCCESS(status)) return status;

    ctx->QueuesActive = TRUE;

    /*
     * Sequential default-queue dispatch preserves IOCTL arrival order (e.g.
     * WAIT_ON_MASK followed by SET_WAIT_MASK(0)). Every callback acquires
     * ctx->Lock without blocking and forwards pended read/write/wait/poll
     * requests to the manual queues, immediately releasing this queue.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&defQCfg, WdfIoQueueDispatchSequential);
    defQCfg.PowerManaged = WdfFalse;
    defQCfg.EvtIoDeviceControl = EvtIoDeviceControl;
    defQCfg.EvtIoRead = EvtIoRead;
    defQCfg.EvtIoWrite = EvtIoWrite;
    status = WdfIoQueueCreate(device, &defQCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PlVSerialTraceEmit(PL_VSERIAL_TRACE_DRIVER, 4u, 0u, 0u, 1u, 1u, 0x0001u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtDriverContextCleanup(WDFOBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    PlVSerialTraceEmit(PL_VSERIAL_TRACE_DRIVER, 4u, 0u, 0u, 0u, 0u, 0x0002u, STATUS_SUCCESS);
    if (g_PlVSerialEtwRegHandle != 0) {
        (void)EventUnregister(g_PlVSerialEtwRegHandle);
        g_PlVSerialEtwRegHandle = 0;
    }
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    NTSTATUS status;

    if (EventRegister(&GUID_PL_VSERIAL_ETW_PROVIDER, NULL, NULL, &g_PlVSerialEtwRegHandle) != ERROR_SUCCESS) {
        g_PlVSerialEtwRegHandle = 0;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.EvtCleanupCallback = EvtDriverContextCleanup;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDriverDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, &attrs, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status) && g_PlVSerialEtwRegHandle != 0) {
        (void)EventUnregister(g_PlVSerialEtwRegHandle);
        g_PlVSerialEtwRegHandle = 0;
    }
    return status;
}
#endif /* PL_BUILD_WDK_UMDF */
