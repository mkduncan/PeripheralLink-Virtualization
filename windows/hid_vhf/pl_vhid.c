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

/* Personality 1 (Default): Vendor-Defined 0xFF00, PID 0x0006, Report ID 1, 8B In/Out/Feature */
static const uint8_t kVendor8BReportDesc[31] = {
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

/* Personality 2: Vendor-Defined 0xFF01, PID 0x0007, Report ID 2, 32B In/Out/Feature */
static const uint8_t kVendor32BReportDesc[31] = {
    0x06u, 0x01u, 0xFFu, /* Usage Page (Vendor Defined 0xFF01) */
    0x09u, 0x02u,        /* Usage (0x02) */
    0xA1u, 0x01u,        /* Collection (Application) */
    0x85u, 0x02u,        /*   Report ID (2) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u, /*   Logical Maximum (255) */
    0x75u, 0x08u,        /*   Report Size (8 bits) */
    0x95u, 0x20u,        /*   Report Count (32 bytes) */
    0x09u, 0x10u,        /*   Usage (Vendor Usage 0x10) */
    0x81u, 0x02u,        /*   Input (Data, Var, Abs) */
    0x09u, 0x11u,        /*   Usage (Vendor Usage 0x11) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) */
    0x09u, 0x12u,        /*   Usage (Vendor Usage 0x12) */
    0xB1u, 0x02u,        /*   Feature (Data, Var, Abs) */
    0xC0u                /* End Collection */
};

/* Personality 3: Game Pad 0x01/0x05, PID 0x0008, Report ID 3, 8B In / 4B Out / 4B Feature */
static const uint8_t kGamepadReportDesc[] = {
    0x05u, 0x01u,        /* Usage Page (Generic Desktop) */
    0x09u, 0x05u,        /* Usage (Game Pad) */
    0xA1u, 0x01u,        /* Collection (Application) */
    0x85u, 0x03u,        /*   Report ID (3) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u, /*   Logical Maximum (255) */
    0x75u, 0x08u,        /*   Report Size (8 bits) */
    0x95u, 0x08u,        /*   Report Count (8 bytes Input axes) */
    0x19u, 0x30u,        /*   Usage Minimum (X) */
    0x29u, 0x37u,        /*   Usage Maximum (Dial) */
    0x81u, 0x02u,        /*   Input (Data, Var, Abs) */
    0x06u, 0x00u, 0xFFu, /*   Usage Page (Vendor Defined 0xFF00 for haptic/config) */
    0x95u, 0x04u,        /*   Report Count (4 bytes) */
    0x19u, 0x20u,        /*   Usage Minimum (0x20) */
    0x29u, 0x23u,        /*   Usage Maximum (0x23) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) */
    0x19u, 0x30u,        /*   Usage Minimum (0x30) */
    0x29u, 0x33u,        /*   Usage Maximum (0x33) */
    0xB1u, 0x02u,        /*   Feature (Data, Var, Abs) */
    0xC0u                /* End Collection */
};

static void pl_vhid_store_slot(PlVHidFeatureSlot* slots,
                               uint8_t report_id,
                               const uint8_t* data,
                               size_t len) {
    size_t i;
    PlVHidFeatureSlot* free_slot = NULL;
    for (i = 0u; i < PL_VHID_MAX_FEATURE_SLOTS; ++i) {
        if (slots[i].in_use && slots[i].report_id == report_id) {
            slots[i].length = len;
            if (len > 0u && data) {
                memcpy(slots[i].data, data, len);
            }
            return;
        }
        if (!slots[i].in_use && !free_slot) {
            free_slot = &slots[i];
        }
    }
    if (!free_slot) {
        free_slot = &slots[0];
    }
    free_slot->in_use = true;
    free_slot->report_id = report_id;
    free_slot->length = len;
    if (len > 0u && data) {
        memcpy(free_slot->data, data, len);
    }
}

static bool pl_vhid_consume_injected_error(PlVHidCoreState* st) {
    if (!st->inject_next_io_error) {
        return false;
    }
    st->fault_errors_injected++;
    if (st->fault_activation_limit > 0u) {
        st->fault_activation_limit--;
        if (st->fault_activation_limit == 0u) {
            st->inject_next_io_error = false;
        }
    } else {
        st->inject_next_io_error = false;
    }
    return true;
}

_Use_decl_annotations_
void pl_vhid_core_init(PlVHidCoreState* st, uint64_t device_id) {
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->device_id = device_id;
    st->generation = 1u;
    st->vid = PL_VHID_VID_SYNTHETIC;
    st->pid = PL_VHID_PID_VENDOR_8B;
    st->personality = PL_VHID_PERSONALITY_VENDOR_8B;
    st->default_report_id = 1u;
    st->started = true;
    memcpy(st->report_desc, kVendor8BReportDesc, sizeof(kVendor8BReportDesc));
    st->report_desc_len = sizeof(kVendor8BReportDesc);
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_set_personality(PlVHidCoreState* st,
                                              PlVHidPersonality personality) {
    const uint8_t* desc = NULL;
    size_t desc_len = 0u;
    uint16_t pid = 0u;
    uint8_t def_rid = 1u;

    if (!st) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }

    switch (personality) {
        case PL_VHID_PERSONALITY_VENDOR_8B:
            desc = kVendor8BReportDesc;
            desc_len = sizeof(kVendor8BReportDesc);
            pid = PL_VHID_PID_VENDOR_8B;
            def_rid = 1u;
            break;
        case PL_VHID_PERSONALITY_VENDOR_32B:
            desc = kVendor32BReportDesc;
            desc_len = sizeof(kVendor32BReportDesc);
            pid = PL_VHID_PID_VENDOR_32B;
            def_rid = 2u;
            break;
        case PL_VHID_PERSONALITY_GAMEPAD:
            desc = kGamepadReportDesc;
            desc_len = sizeof(kGamepadReportDesc);
            pid = PL_VHID_PID_GAMEPAD;
            def_rid = 3u;
            break;
        default:
            return PL_CSTATUS_INVALID_ARG;
    }

    st->personality = personality;
    st->pid = pid;
    st->default_report_id = def_rid;
    memcpy(st->report_desc, desc, desc_len);
    st->report_desc_len = desc_len;
    st->input_head = st->input_tail = st->input_count = 0u;
    st->output_head = st->output_tail = st->output_count = 0u;
    st->personality_changes++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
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

_Use_decl_annotations_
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
    if (len > 0u && data) {
        memcpy(slot->data, data, len);
    }
    st->input_head = (st->input_head + 1u) % PL_VHID_MAX_INPUT_QUEUE;
    st->input_count++;
    st->input_reports_submitted++;
    pl_vhid_store_slot(st->last_input_slots, report_id, data, len);
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_get_last_input_report(const PlVHidCoreState* st,
                                                    uint8_t report_id,
                                                    uint8_t* out_buf,
                                                    size_t out_cap,
                                                    size_t* out_len) {
    size_t i;
    if (out_len) {
        *out_len = 0u;
    }
    if (!st || !out_len || !out_buf) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    for (i = 0u; i < PL_VHID_MAX_FEATURE_SLOTS; ++i) {
        if (st->last_input_slots[i].in_use && st->last_input_slots[i].report_id == report_id) {
            if (out_cap < st->last_input_slots[i].length) {
                return PL_CSTATUS_BUFFER_TOO_SMALL;
            }
            if (st->last_input_slots[i].length > 0u) {
                memcpy(out_buf, st->last_input_slots[i].data, st->last_input_slots[i].length);
            }
            *out_len = st->last_input_slots[i].length;
            return PL_CSTATUS_OK;
        }
    }
    return PL_CSTATUS_NOT_FOUND;
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_read_input_report(PlVHidCoreState* st,
                                                uint8_t* out_report_id,
                                                uint8_t* out_buf,
                                                size_t out_cap,
                                                size_t* out_len) {
    const PlVHidReportEntry* slot;
    if (out_len) {
        *out_len = 0u;
    }
    if (out_report_id) {
        *out_report_id = 0u;
    }
    if (!st || !out_len || (out_cap > 0u && !out_buf)) {
        return PL_CSTATUS_INVALID_ARG;
    }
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
    if (slot->length > 0u && out_buf) {
        memcpy(out_buf, slot->data, slot->length);
    }
    *out_len = slot->length;
    st->input_tail = (st->input_tail + 1u) % PL_VHID_MAX_INPUT_QUEUE;
    st->input_count--;
    st->input_reports_read++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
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
    if (len > 0u && data) {
        memcpy(slot->data, data, len);
    }
    st->output_head = (st->output_head + 1u) % PL_VHID_MAX_OUTPUT_QUEUE;
    st->output_count++;
    st->output_reports_written++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_read_output_report(PlVHidCoreState* st,
                                                 uint8_t* out_report_id,
                                                 uint8_t* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len) {
    const PlVHidReportEntry* slot;
    if (out_len) {
        *out_len = 0u;
    }
    if (out_report_id) {
        *out_report_id = 0u;
    }
    if (!st || !out_len || (out_cap > 0u && !out_buf)) {
        return PL_CSTATUS_INVALID_ARG;
    }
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
    if (slot->length > 0u && out_buf) {
        memcpy(out_buf, slot->data, slot->length);
    }
    *out_len = slot->length;
    st->output_tail = (st->output_tail + 1u) % PL_VHID_MAX_OUTPUT_QUEUE;
    st->output_count--;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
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
            if (len > 0u && data) {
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
    if (len > 0u && data) {
        memcpy(free_slot->data, data, len);
    }
    st->feature_sets++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_get_feature_report(const PlVHidCoreState* st,
                                                 uint8_t report_id,
                                                 uint8_t* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len) {
    size_t i;
    if (out_len) {
        *out_len = 0u;
    }
    if (!st || !out_len || (out_cap > 0u && !out_buf)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->surprise_removed) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    for (i = 0u; i < PL_VHID_MAX_FEATURE_SLOTS; ++i) {
        if (st->feature_slots[i].in_use && st->feature_slots[i].report_id == report_id) {
            if (out_cap < st->feature_slots[i].length) {
                return PL_CSTATUS_BUFFER_TOO_SMALL;
            }
            if (st->feature_slots[i].length > 0u && out_buf) {
                memcpy(out_buf, st->feature_slots[i].data, st->feature_slots[i].length);
            }
            *out_len = st->feature_slots[i].length;
            return PL_CSTATUS_OK;
        }
    }
    return PL_CSTATUS_NOT_FOUND;
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_push_event(PlVHidCoreState* st,
                                         uint16_t family_id,
                                         uint16_t op_code,
                                         const uint8_t* payload,
                                         size_t payload_len) {
    PlVHidEventEntry* slot;
    if (!st || (payload_len > 0u && !payload) || payload_len > (1u + PL_VHID_MAX_REPORT_BYTES)) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->event_count >= PL_VHID_MAX_EVENTS) {
        st->event_tail = (st->event_tail + 1u) % PL_VHID_MAX_EVENTS;
        st->event_count--;
    }
    slot = &st->events[st->event_head];
    memset(slot, 0, sizeof(*slot));
    slot->family_id = family_id;
    slot->op_code = op_code;
    slot->event_seq = ++st->event_seq;
    slot->payload_len = payload_len;
    if (payload_len > 0u && payload) {
        memcpy(slot->payload, payload, payload_len);
    }
    st->event_head = (st->event_head + 1u) % PL_VHID_MAX_EVENTS;
    st->event_count++;
    st->events_pushed++;
    return PL_CSTATUS_OK;
}

_Use_decl_annotations_
PlContractStatus pl_vhid_core_pop_event_frame(PlVHidCoreState* st,
                                              uint64_t session_id,
                                              uint64_t request_id,
                                              uint8_t* out_frame,
                                              size_t out_cap,
                                              size_t* out_written) {
    const PlVHidEventEntry* slot;
    PlContractHeader ev_hdr;
    PlContractStatus enc_st;
    size_t needed;

    if (out_written) {
        *out_written = 0u;
    }
    if (!st || !out_frame || !out_written) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (st->event_count == 0u) {
        return st->surprise_removed ? PL_CSTATUS_DEVICE_REMOVED : PL_CSTATUS_TIMEOUT;
    }
    slot = &st->events[st->event_tail];
    needed = PL_CONTRACT_HEADER_SIZE + slot->payload_len;
    if (out_cap < needed) {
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
        st->event_tail = (st->event_tail + 1u) % PL_VHID_MAX_EVENTS;
        st->event_count--;
        st->events_popped++;
    }
    return enc_st;
}

_Use_decl_annotations_
void pl_vhid_core_session_cleanup(PlVHidCoreState* st, uint64_t session_id) {
    if (!st) {
        return;
    }
    if (session_id == 0u || st->active_session_id == 0u || st->active_session_id == session_id) {
        st->input_head = st->input_tail = st->input_count = 0u;
        st->output_head = st->output_tail = st->output_count = 0u;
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

_Use_decl_annotations_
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

    if (out_written) {
        *out_written = 0u;
    }
    if (!st || !in_frame || !out_frame || !out_written) {
        return PL_CSTATUS_INVALID_ARG;
    }
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    memset(reply_buf, 0, sizeof(reply_buf));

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
                    server_h.fidelity_level = 3u; /* V3: VHF Virtual HID under hidclass.sys (NOT V4 USB bus emulation) */
                    server_h.capability_mask = PL_CCAP_EXTENSIONS | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT;
                    st2 = pl_contract_negotiate(&client_h, &server_h, &neg);
                    if (st2 == PL_CSTATUS_OK) {
                        st2 = pl_hello_encode(&neg, reply_buf, sizeof(reply_buf));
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
                size_t echo_len = (payload_len <= sizeof(reply_buf)) ? payload_len : sizeof(reply_buf);
                if (echo_len > 0u && payload) {
                    memcpy(reply_buf, payload, echo_len);
                }
                reply_len = echo_len;
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_OP_CANCEL: {
                PlCancelPayload cp;
                PlContractStatus st2;
                memset(&cp, 0, sizeof(cp));
                st2 = pl_cancel_decode(payload, payload_len, &cp);
                if (st2 == PL_CSTATUS_OK) {
                    st->cancelled_requests++;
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
            case PL_OP_SESSION_CLOSE: {
                pl_vhid_core_session_cleanup(st, req.session_id);
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_OP_DEVICE_REMOVE: {
                PlContractStatus st2 = PL_CSTATUS_OK;
                if (payload_len > 0u) {
                    PlDeviceRemoveReq rem;
                    memset(&rem, 0, sizeof(rem));
                    st2 = pl_device_remove_decode(payload, payload_len, &rem);
                }
                if (st2 == PL_CSTATUS_OK) {
                    pl_vhid_core_surprise_remove(st);
                    (void)pl_vhid_core_push_event(st, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, NULL, 0u);
                    resp.device_generation = st->generation;
                }
                resp.status = st2;
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else if (req.family_id == PL_VHID_FAMILY_ID) {
        if (pl_vhid_consume_injected_error(st)) {
            resp.status = PL_CSTATUS_IO_ERROR;
            st->completed_frames++;
            return pl_contract_encode_frame(&resp, reply_buf, reply_len, out_frame, out_cap, out_written);
        }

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
            case PL_VHID_OP_SET_PERSONALITY: {
                if (payload_len != 1u || !payload) {
                    resp.status = PL_CSTATUS_INVALID_ARG;
                } else {
                    resp.status = pl_vhid_core_set_personality(st, (PlVHidPersonality)payload[0]);
                    if (resp.status == PL_CSTATUS_OK) {
                        reply_buf[0] = (uint8_t)st->personality;
                        pl_le16_write(reply_buf + 1u, st->vid);
                        pl_le16_write(reply_buf + 3u, st->pid);
                        reply_buf[5] = st->default_report_id;
                        reply_len = 6u;
                    }
                }
                break;
            }
            case PL_VHID_OP_GET_PERSONALITY: {
                reply_buf[0] = (uint8_t)st->personality;
                pl_le16_write(reply_buf + 1u, st->vid);
                pl_le16_write(reply_buf + 3u, st->pid);
                reply_buf[5] = st->default_report_id;
                reply_len = 6u;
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

    st->completed_frames++;
    return pl_contract_encode_frame(&resp, reply_buf, reply_len, out_frame, out_cap, out_written);
}

#if defined(PL_BUILD_WDK_KMDF)
/*
 * Windows KMDF + Virtual HID Framework (VHF) Driver Entry Points.
 * Compiled when WDK 10.0.26100+ with VHF (`vhf.h`) is installed (`PL_BUILD_WDK_KMDF`).
 *
 * IRQL, Lock & Security Invariants:
 *   - Restrictive SDDL `D:P(A;;GA;;;SY)(A;;GA;;;BA)` is enforced on the PnP device stack via `pl_vhid.inf` (`HKR,,Security`).
 *   - `Core` is allocated from NonPagedPoolNx (`POOL_FLAG_NON_PAGED`, tag `'hLPu'`) and zero-initialized before use.
 *   - Strict lock order: `VhfLifecycleLock` (`PASSIVE_LEVEL`) -> `Lock` (`DISPATCH_LEVEL`); never reverse.
 *   - Spinlocks are NEVER held across `VhfCreate`, `VhfStart`, `VhfDelete`, `VhfReadReportSubmit`,
 *     `VhfAsyncOperationComplete`, `WdfRequestCompleteWithInformation`, or `WdfIoQueuePurgeSynchronously`.
 */
#include <ntddk.h>
#include <evntprov.h>
#include <wdf.h>
#include <vhf.h>
#include <initguid.h>

#define PL_VHID_POOL_TAG ((ULONG)'hLPu')

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E05} — Virtual HID VHF Control Plane */
DEFINE_GUID(GUID_DEVINTERFACE_PL_VHID_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x05u);

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E15} — ETW Trace Provider (pl_vhid) */
DEFINE_GUID(GUID_PL_VHID_ETW_PROVIDER,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x15u);

typedef enum PL_VHID_TRACE_EVENT_ID {
    PL_VHID_TRACE_DRIVER     = 1,
    PL_VHID_TRACE_PNP_POWER  = 2,
    PL_VHID_TRACE_SESSION    = 3,
    PL_VHID_TRACE_IOCTL      = 4,
    PL_VHID_TRACE_VHF_ASYNC  = 5
} PL_VHID_TRACE_EVENT_ID;

typedef struct _PL_VHID_WDF_CTX {
    WDFSPINLOCK      Lock;
    WDFWAITLOCK      VhfLifecycleLock;
    WDFQUEUE         PollQueue;
    BOOLEAN          PollQueueActive;
    VHFHANDLE        VhfHandle;
    BOOLEAN          VhfDeleting;
    BOOLEAN          InD0;
    LONG             VhfActiveCalls;
    KEVENT           VhfDrainEvent;
    PlVHidCoreState* Core;
} PL_VHID_WDF_CTX, *PPL_VHID_WDF_CTX;

typedef struct _PL_VHID_FILE_CTX {
    uint64_t SessionId;
} PL_VHID_FILE_CTX, *PPL_VHID_FILE_CTX;

typedef struct _PL_VHID_REQ_CTX {
    uint64_t RequestId;
    uint64_t SessionId;
} PL_VHID_REQ_CTX, *PPL_VHID_REQ_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VHID_WDF_CTX, PlVHidGetContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VHID_FILE_CTX, PlVHidGetFileContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VHID_REQ_CTX, PlVHidGetRequestContext)

static REGHANDLE g_PlVHidEtwRegHandle = 0;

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
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtCtlIoDeviceControl;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationGetInputReport;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationGetFeature;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationSetFeature;
static EVT_VHF_ASYNC_OPERATION EvtVhfAsyncOperationWriteReport;

static VOID PlVHidTraceEmit(USHORT EventId,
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
               "pl_vhid: ev=%u sid=%llu rid=%llu did=%llu gen=%u code=0x%08x st=0x%08x\n",
               (unsigned)EventId,
               (unsigned long long)SessionId,
               (unsigned long long)RequestId,
               (unsigned long long)DeviceId,
               (unsigned)Generation,
               (unsigned)Code,
               (unsigned)Status));

    if (g_PlVHidEtwRegHandle == 0) {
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
    (void)EtwWrite(g_PlVHidEtwRegHandle, &desc, NULL, 6u, data);
}

static ULONG PlVHidCancelPollRequests(_In_ PPL_VHID_WDF_CTX ctx,
                                      _In_opt_ WDFFILEOBJECT MatchFileObject,
                                      uint64_t MatchRequestId,
                                      uint64_t MatchSessionId) {
    WDFREQUEST req = NULL;
    WDFREQUEST prevReq = NULL;
    ULONG cancelled = 0u;
    BOOLEAN queueActive = FALSE;

    if (ctx->PollQueue == NULL || ctx->Lock == NULL) {
        return 0u;
    }

    WdfSpinLockAcquire(ctx->Lock);
    queueActive = ctx->PollQueueActive;
    WdfSpinLockRelease(ctx->Lock);
    if (!queueActive) {
        return 0u;
    }

    for (;;) {
        NTSTATUS findSt = WdfIoQueueFindRequest(
            ctx->PollQueue, prevReq, MatchFileObject, NULL, &req);
        if (prevReq != NULL) {
            WdfObjectDereference(prevReq);
            prevReq = NULL;
        }
        if (findSt == STATUS_NO_MORE_ENTRIES || !NT_SUCCESS(findSt) || req == NULL) {
            break;
        }

        BOOLEAN match = TRUE;
        if (MatchRequestId != 0u || MatchSessionId != 0u) {
            PPL_VHID_REQ_CTX rctx = PlVHidGetRequestContext(req);
            if (MatchRequestId != 0u && rctx->RequestId != MatchRequestId) {
                match = FALSE;
            }
            if (MatchSessionId != 0u && rctx->SessionId != MatchSessionId) {
                match = FALSE;
            }
        }

        if (match) {
            WDFREQUEST retrieved = NULL;
            NTSTATUS retSt = WdfIoQueueRetrieveFoundRequest(ctx->PollQueue, req, &retrieved);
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

static VOID PlVHidDrainPollQueue(_In_ WDFDEVICE Device) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);

    if (ctx->PollQueue == NULL || ctx->Core == NULL || ctx->Lock == NULL) {
        return;
    }

    for (;;) {
        WDFREQUEST req = NULL;
        PVOID outBuf = NULL;
        size_t outLen = 0u;
        BOOLEAN queueActive = FALSE;
        NTSTATUS st;

        WdfSpinLockAcquire(ctx->Lock);
        queueActive = ctx->PollQueueActive;
        WdfSpinLockRelease(ctx->Lock);
        if (!queueActive) {
            break;
        }

        st = WdfIoQueueRetrieveNextRequest(ctx->PollQueue, &req);
        if (!NT_SUCCESS(st) || req == NULL) {
            break;
        }

        PPL_VHID_REQ_CTX rctx = PlVHidGetRequestContext(req);
        WDFFILEOBJECT fobj = WdfRequestGetFileObject(req);
        uint64_t sessId = rctx->SessionId;
        if (sessId == 0u && fobj != NULL) {
            sessId = PlVHidGetFileContext(fobj)->SessionId;
        }

        st = WdfRequestRetrieveOutputBuffer(req, PL_CONTRACT_HEADER_SIZE, &outBuf, &outLen);
        if (!NT_SUCCESS(st)) {
            WdfRequestCompleteWithInformation(req, st, 0u);
            continue;
        }

        size_t written = 0u;
        PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
        WdfSpinLockAcquire(ctx->Lock);
        if (ctx->Core != NULL) {
            cst = pl_vhid_core_pop_event_frame(
                ctx->Core, sessId, rctx->RequestId, (uint8_t*)outBuf, outLen, &written);
        }
        WdfSpinLockRelease(ctx->Lock);

        if (cst == PL_CSTATUS_OK) {
            WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, written);
        } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
            WdfRequestCompleteWithInformation(req, STATUS_DEVICE_REMOVED, 0u);
        } else if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) {
            WdfRequestCompleteWithInformation(req, STATUS_BUFFER_TOO_SMALL, 0u);
        } else {
            /* Queue emptied concurrently: requeue or cancel cleanly */
            WdfSpinLockAcquire(ctx->Lock);
            if (ctx->Core != NULL && !ctx->Core->surprise_removed && ctx->PollQueueActive && ctx->Core->event_count == 0u) {
                st = WdfRequestForwardToIoQueue(req, ctx->PollQueue);
                WdfSpinLockRelease(ctx->Lock);
                if (!NT_SUCCESS(st)) {
                    WdfRequestCompleteWithInformation(req, st, 0u);
                }
                break;
            }
            WdfSpinLockRelease(ctx->Lock);
            WdfRequestCompleteWithInformation(req, STATUS_CANCELLED, 0u);
        }
    }
}

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationGetInputReport(PVOID VhfClientContext,
                                               VHFOPERATIONHANDLE VhfOperationHandle,
                                               PVOID VhfOperationContext,
                                               PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    size_t outLen = 0u;
    PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
    uint8_t rid = 0u;
    NTSTATUS vhfStatus = STATUS_NOT_FOUND;

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL ||
        HidTransferPacket->reportBufferLen < 1u) {
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_PARAMETER);
        return;
    }

    rid = HidTransferPacket->reportId;
    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core != NULL) {
        if (rid != 0u) {
            if (HidTransferPacket->reportBufferLen < 2u) {
                cst = PL_CSTATUS_BUFFER_TOO_SMALL;
            } else {
                cst = pl_vhid_core_get_last_input_report(
                    ctx->Core, rid,
                    HidTransferPacket->reportBuffer + 1u,
                    (size_t)(HidTransferPacket->reportBufferLen - 1u),
                    &outLen);
            }
        } else {
            cst = pl_vhid_core_get_last_input_report(
                ctx->Core, 0u,
                HidTransferPacket->reportBuffer,
                HidTransferPacket->reportBufferLen,
                &outLen);
        }
    }
    WdfSpinLockRelease(ctx->Lock);

    if (cst == PL_CSTATUS_OK) {
        if (rid != 0u) {
            HidTransferPacket->reportBuffer[0] = rid;
            HidTransferPacket->reportBufferLen = (ULONG)(1u + outLen);
        } else {
            HidTransferPacket->reportBufferLen = (ULONG)outLen;
        }
        vhfStatus = STATUS_SUCCESS;
    } else if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) {
        vhfStatus = STATUS_BUFFER_TOO_SMALL;
    } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
        vhfStatus = STATUS_DEVICE_REMOVED;
    }

    PlVHidTraceEmit(PL_VHID_TRACE_VHF_ASYNC, 4u, 0u, 0u, 1u, 0u, PL_VHID_OP_READ_INPUT, vhfStatus);
    VhfAsyncOperationComplete(VhfOperationHandle, vhfStatus);
}

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationGetFeature(PVOID VhfClientContext,
                                           VHFOPERATIONHANDLE VhfOperationHandle,
                                           PVOID VhfOperationContext,
                                           PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    size_t outLen = 0u;
    PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
    uint8_t rid = 0u;
    NTSTATUS vhfStatus = STATUS_NOT_FOUND;

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL ||
        HidTransferPacket->reportBufferLen < 1u) {
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_PARAMETER);
        return;
    }

    rid = HidTransferPacket->reportId;
    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core != NULL) {
        if (rid != 0u) {
            if (HidTransferPacket->reportBufferLen < 2u) {
                cst = PL_CSTATUS_BUFFER_TOO_SMALL;
            } else {
                cst = pl_vhid_core_get_feature_report(
                    ctx->Core, rid,
                    HidTransferPacket->reportBuffer + 1u,
                    (size_t)(HidTransferPacket->reportBufferLen - 1u),
                    &outLen);
            }
        } else {
            cst = pl_vhid_core_get_feature_report(
                ctx->Core, 0u,
                HidTransferPacket->reportBuffer,
                HidTransferPacket->reportBufferLen,
                &outLen);
        }
        if (cst == PL_CSTATUS_OK) {
            ctx->Core->feature_gets++;
        }
    }
    WdfSpinLockRelease(ctx->Lock);

    if (cst == PL_CSTATUS_OK) {
        if (rid != 0u) {
            HidTransferPacket->reportBuffer[0] = rid;
            HidTransferPacket->reportBufferLen = (ULONG)(1u + outLen);
        } else {
            HidTransferPacket->reportBufferLen = (ULONG)outLen;
        }
        vhfStatus = STATUS_SUCCESS;
    } else if (cst == PL_CSTATUS_BUFFER_TOO_SMALL) {
        vhfStatus = STATUS_BUFFER_TOO_SMALL;
    } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
        vhfStatus = STATUS_DEVICE_REMOVED;
    }

    PlVHidTraceEmit(PL_VHID_TRACE_VHF_ASYNC, 4u, 0u, 0u, 1u, 0u, PL_VHID_OP_GET_FEATURE, vhfStatus);
    VhfAsyncOperationComplete(VhfOperationHandle, vhfStatus);
}

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationSetFeature(PVOID VhfClientContext,
                                           VHFOPERATIONHANDLE VhfOperationHandle,
                                           PVOID VhfOperationContext,
                                           PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
    uint8_t evPayload[1u + PL_VHID_MAX_REPORT_BYTES];
    size_t evLen = 0u;
    const uint8_t* body = NULL;
    size_t bodyLen = 0u;
    NTSTATUS vhfStatus = STATUS_INVALID_PARAMETER;

    if (HidTransferPacket == NULL ||
        (HidTransferPacket->reportBufferLen > 0u && HidTransferPacket->reportBuffer == NULL)) {
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_PARAMETER);
        return;
    }

    body = HidTransferPacket->reportBuffer;
    bodyLen = HidTransferPacket->reportBufferLen;
    if (HidTransferPacket->reportId != 0u && body != NULL && bodyLen >= 1u &&
        body[0] == HidTransferPacket->reportId) {
        body += 1u;
        bodyLen -= 1u;
    }

    memset(evPayload, 0, sizeof(evPayload));
    if (bodyLen <= PL_VHID_MAX_REPORT_BYTES) {
        evPayload[0] = HidTransferPacket->reportId;
        if (bodyLen > 0u && body != NULL) {
            memcpy(evPayload + 1u, body, bodyLen);
        }
        evLen = 1u + bodyLen;
    }

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core != NULL) {
        cst = pl_vhid_core_set_feature_report(
            ctx->Core, HidTransferPacket->reportId, body, bodyLen);
        if (cst == PL_CSTATUS_OK && evLen > 0u) {
            (void)pl_vhid_core_push_event(
                ctx->Core, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_FEATURE, evPayload, evLen);
        }
    }
    WdfSpinLockRelease(ctx->Lock);

    if (cst == PL_CSTATUS_OK) {
        PlVHidDrainPollQueue(device);
        vhfStatus = STATUS_SUCCESS;
    } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
        vhfStatus = STATUS_DEVICE_REMOVED;
    }

    PlVHidTraceEmit(PL_VHID_TRACE_VHF_ASYNC, 4u, 0u, 0u, 1u, 0u, PL_VHID_OP_SET_FEATURE, vhfStatus);
    VhfAsyncOperationComplete(VhfOperationHandle, vhfStatus);
}

_Use_decl_annotations_
static VOID EvtVhfAsyncOperationWriteReport(PVOID VhfClientContext,
                                            VHFOPERATIONHANDLE VhfOperationHandle,
                                            PVOID VhfOperationContext,
                                            PHID_XFER_PACKET HidTransferPacket) {
    UNREFERENCED_PARAMETER(VhfOperationContext);
    WDFDEVICE device = (WDFDEVICE)VhfClientContext;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
    uint8_t evPayload[1u + PL_VHID_MAX_REPORT_BYTES];
    size_t evLen = 0u;
    const uint8_t* body = NULL;
    size_t bodyLen = 0u;
    NTSTATUS vhfStatus = STATUS_INSUFFICIENT_RESOURCES;

    if (HidTransferPacket == NULL ||
        (HidTransferPacket->reportBufferLen > 0u && HidTransferPacket->reportBuffer == NULL)) {
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_PARAMETER);
        return;
    }

    body = HidTransferPacket->reportBuffer;
    bodyLen = HidTransferPacket->reportBufferLen;
    if (HidTransferPacket->reportId != 0u && body != NULL && bodyLen >= 1u &&
        body[0] == HidTransferPacket->reportId) {
        body += 1u;
        bodyLen -= 1u;
    }

    memset(evPayload, 0, sizeof(evPayload));
    if (bodyLen <= PL_VHID_MAX_REPORT_BYTES) {
        evPayload[0] = HidTransferPacket->reportId;
        if (bodyLen > 0u && body != NULL) {
            memcpy(evPayload + 1u, body, bodyLen);
        }
        evLen = 1u + bodyLen;
    }

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core != NULL) {
        cst = pl_vhid_core_write_output_report(
            ctx->Core, HidTransferPacket->reportId, body, bodyLen);
        if (cst == PL_CSTATUS_OK && evLen > 0u) {
            (void)pl_vhid_core_push_event(
                ctx->Core, PL_VHID_FAMILY_ID, PL_VHID_OP_WRITE_OUTPUT, evPayload, evLen);
        }
    }
    WdfSpinLockRelease(ctx->Lock);

    if (cst == PL_CSTATUS_OK) {
        PlVHidDrainPollQueue(device);
        vhfStatus = STATUS_SUCCESS;
    } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
        vhfStatus = STATUS_DEVICE_REMOVED;
    } else if (cst == PL_CSTATUS_INVALID_ARG) {
        vhfStatus = STATUS_INVALID_PARAMETER;
    }

    PlVHidTraceEmit(PL_VHID_TRACE_VHF_ASYNC, 4u, 0u, 0u, 1u, 0u, PL_VHID_OP_WRITE_OUTPUT, vhfStatus);
    VhfAsyncOperationComplete(VhfOperationHandle, vhfStatus);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PlVHidDeleteVhfSynchronized(_In_ PPL_VHID_WDF_CTX ctx) {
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

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PlVHidCreateAndStartVhfLocked(_In_ WDFDEVICE Device) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);
    uint8_t descCopy[PL_VHID_MAX_REPORT_DESC];
    size_t descLen = 0u;
    uint16_t vid = PL_VHID_VID_SYNTHETIC;
    uint16_t pid = PL_VHID_PID_DEFAULT;
    VHF_CONFIG vhfCfg;
    VHFHANDLE newHandle = NULL;
    NTSTATUS status;

    PlVHidDeleteVhfSynchronized(ctx);

    memset(descCopy, 0, sizeof(descCopy));
    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core == NULL || ctx->Core->surprise_removed) {
        WdfSpinLockRelease(ctx->Lock);
        return STATUS_DEVICE_REMOVED;
    }
    descLen = ctx->Core->report_desc_len;
    if (descLen > sizeof(descCopy)) {
        descLen = sizeof(descCopy);
    }
    memcpy(descCopy, ctx->Core->report_desc, descLen);
    vid = ctx->Core->vid;
    pid = ctx->Core->pid;
    ctx->VhfDeleting = FALSE;
    ctx->VhfActiveCalls = 0;
    KeSetEvent(&ctx->VhfDrainEvent, IO_NO_INCREMENT, FALSE);
    WdfSpinLockRelease(ctx->Lock);

    VHF_CONFIG_INIT(&vhfCfg,
                    WdfDeviceWdmGetDeviceObject(Device),
                    (USHORT)descLen,
                    descCopy);
    vhfCfg.VendorID = vid;
    vhfCfg.ProductID = pid;
    vhfCfg.VersionNumber = PL_VHID_VERSION_NUMBER;
    vhfCfg.VhfClientContext = Device;
    vhfCfg.EvtVhfAsyncOperationGetInputReport = EvtVhfAsyncOperationGetInputReport;
    vhfCfg.EvtVhfAsyncOperationGetFeature = EvtVhfAsyncOperationGetFeature;
    vhfCfg.EvtVhfAsyncOperationSetFeature = EvtVhfAsyncOperationSetFeature;
    vhfCfg.EvtVhfAsyncOperationWriteReport = EvtVhfAsyncOperationWriteReport;

    status = VhfCreate(&vhfCfg, &newHandle);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->VhfDeleting || ctx->Core == NULL || ctx->Core->surprise_removed) {
        WdfSpinLockRelease(ctx->Lock);
        VhfDelete(newHandle, TRUE);
        return STATUS_DEVICE_REMOVED;
    }
    ctx->VhfHandle = newHandle;
    WdfSpinLockRelease(ctx->Lock);

    status = VhfStart(newHandle);
    if (!NT_SUCCESS(status)) {
        PlVHidDeleteVhfSynchronized(ctx);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PlVHidSubmitQueuedInputToVhf(_In_ WDFDEVICE Device) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);
    uint8_t reportBuf[1u + PL_VHID_MAX_REPORT_BYTES];
    NTSTATUS lastStatus = STATUS_NO_MORE_ENTRIES;

    for (;;) {
        uint8_t reportId = 0u;
        size_t reportLen = 0u;
        PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
        VHFHANDLE vhfHandle = NULL;
        HID_XFER_PACKET packet;

        memset(reportBuf, 0, sizeof(reportBuf));
        memset(&packet, 0, sizeof(packet));

        WdfSpinLockAcquire(ctx->Lock);
        if (ctx->Core != NULL && !ctx->VhfDeleting && ctx->VhfHandle != NULL) {
            cst = pl_vhid_core_read_input_report(
                ctx->Core, &reportId, reportBuf + 1u, PL_VHID_MAX_REPORT_BYTES, &reportLen);
            if (cst == PL_CSTATUS_OK) {
                vhfHandle = ctx->VhfHandle;
                ctx->VhfActiveCalls++;
                KeClearEvent(&ctx->VhfDrainEvent);
            }
        }
        WdfSpinLockRelease(ctx->Lock);

        if (cst != PL_CSTATUS_OK || vhfHandle == NULL) {
            if (cst == PL_CSTATUS_DEVICE_REMOVED) {
                return STATUS_DEVICE_REMOVED;
            }
            break;
        }

        if (reportId != 0u) {
            reportBuf[0] = reportId;
            packet.reportBuffer = reportBuf;
            packet.reportBufferLen = (ULONG)(reportLen + 1u);
            packet.reportId = reportId;
        } else {
            packet.reportBuffer = reportBuf + 1u;
            packet.reportBufferLen = (ULONG)reportLen;
            packet.reportId = 0u;
        }
        NTSTATUS submitStatus = VhfReadReportSubmit(vhfHandle, &packet);
        if (!NT_SUCCESS(submitStatus)) {
            PlVHidTraceEmit(PL_VHID_TRACE_VHF_ASYNC, 2u, 0u, 0u, 1u, 0u, PL_VHID_OP_SUBMIT_INPUT, submitStatus);
            lastStatus = submitStatus;
        } else {
            lastStatus = STATUS_SUCCESS;
        }

        WdfSpinLockAcquire(ctx->Lock);
        ctx->VhfActiveCalls--;
        if (ctx->VhfActiveCalls == 0) {
            KeSetEvent(&ctx->VhfDrainEvent, IO_NO_INCREMENT, FALSE);
        }
        WdfSpinLockRelease(ctx->Lock);
    }

    return lastStatus;
}

_Use_decl_annotations_
static VOID EvtFileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);
    if (FileObject != NULL) {
        PPL_VHID_FILE_CTX fctx = PlVHidGetFileContext(FileObject);
        fctx->SessionId = 0u;
    }
    PlVHidTraceEmit(PL_VHID_TRACE_SESSION, 4u, 0u, 0u,
                    ctx->Core ? ctx->Core->device_id : 1u,
                    ctx->Core ? ctx->Core->generation : 0u,
                    0x0001u, STATUS_SUCCESS);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtFileCleanup(WDFFILEOBJECT FileObject) {
    if (FileObject == NULL) {
        return;
    }
    WDFDEVICE device = WdfFileObjectGetDevice(FileObject);
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    PPL_VHID_FILE_CTX fctx = PlVHidGetFileContext(FileObject);
    uint64_t sessId = fctx->SessionId;
    ULONG cancelled = 0u;

    cancelled = PlVHidCancelPollRequests(ctx, FileObject, 0u, 0u);
    if (ctx->Lock != NULL && ctx->Core != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        pl_vhid_core_session_cleanup(ctx->Core, sessId);
        ctx->Core->cancelled_requests += cancelled;
        WdfSpinLockRelease(ctx->Lock);
    }
    PlVHidTraceEmit(PL_VHID_TRACE_SESSION, 4u, sessId, cancelled, 1u, 0u, 0x0002u, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID EvtFileClose(WDFFILEOBJECT FileObject) {
    uint64_t sessId = 0u;
    if (FileObject != NULL) {
        sessId = PlVHidGetFileContext(FileObject)->SessionId;
    }
    PlVHidTraceEmit(PL_VHID_TRACE_SESSION, 4u, sessId, 0u, 1u, 0u, 0x0003u, STATUS_SUCCESS);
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
        PlCancelPayload cancelPay;
        PlDeviceRemoveReq removeReq;
        const uint8_t* reqPay = NULL;
        size_t reqPayLen = 0u;
        bool reqValid = false;
        bool hasCancelPay = false;
        bool hasSurpriseRemoveFlag = false;
        bool submitToVhf = false;
        bool rebuildVhf = false;
        bool deleteVhfNow = false;
        bool triggerSurpriseRemoval = false;
        uint64_t cancelTargetReqId = 0u;
        uint64_t closeSessId = 0u;

        memset(&reqHdr, 0, sizeof(reqHdr));
        memset(&respHdr, 0, sizeof(respHdr));
        memset(&cancelPay, 0, sizeof(cancelPay));
        memset(&removeReq, 0, sizeof(removeReq));

        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status)) {
            PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;
            WDFFILEOBJECT fobj = WdfRequestGetFileObject(Request);

            /*
             * METHOD_BUFFERED aliasing invariant: inBuf == outBuf (single SystemBuffer).
             * Validate/decode incoming request BEFORE pl_vhid_core_handle_frame overwrites outBuf.
             */
            reqValid = (pl_contract_validate_frame(
                (const uint8_t*)inBuf, InputBufferLength, &reqHdr, &reqPay, &reqPayLen) == PL_CSTATUS_OK);
            if (reqValid) {
                if (fobj != NULL && reqHdr.session_id != 0u) {
                    PlVHidGetFileContext(fobj)->SessionId = reqHdr.session_id;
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
            if (ctx->Core != NULL) {
                PlVHidPersonality prevPers = ctx->Core->personality;
                uint16_t prevPid = ctx->Core->pid;
                cst = pl_vhid_core_handle_frame(
                    ctx->Core,
                    (const uint8_t*)inBuf, InputBufferLength,
                    (uint8_t*)outBuf, OutputBufferLength,
                    &bytesReturned);
                if (cst == PL_CSTATUS_OK && reqValid &&
                    pl_contract_decode_header((const uint8_t*)outBuf, bytesReturned, &respHdr) == PL_CSTATUS_OK &&
                    respHdr.status == PL_CSTATUS_OK) {
                    if (reqHdr.family_id == PL_VHID_FAMILY_ID) {
                        if (reqHdr.op_code == PL_VHID_OP_SUBMIT_INPUT) {
                            submitToVhf = true;
                        } else if (reqHdr.op_code == PL_VHID_OP_SET_DESC) {
                            rebuildVhf = true;
                        } else if (reqHdr.op_code == PL_VHID_OP_SET_PERSONALITY &&
                                   (ctx->Core->personality != prevPers ||
                                    ctx->Core->pid != prevPid ||
                                    ctx->VhfHandle == NULL)) {
                            rebuildVhf = true;
                        }
                    } else if (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_DEVICE_REMOVE) {
                        deleteVhfNow = true;
                        if (hasSurpriseRemoveFlag) {
                            triggerSurpriseRemoval = true;
                        }
                    }
                }
            }
            WdfSpinLockRelease(ctx->Lock);

            if (reqValid && reqHdr.family_id == PL_FAMILY_CONTROL) {
                if (reqHdr.op_code == PL_OP_CANCEL && hasCancelPay && cst == PL_CSTATUS_OK) {
                    (void)PlVHidCancelPollRequests(ctx, NULL, cancelTargetReqId, 0u);
                } else if (reqHdr.op_code == PL_OP_SESSION_CLOSE && cst == PL_CSTATUS_OK) {
                    (void)PlVHidCancelPollRequests(ctx, fobj, 0u, closeSessId);
                } else if (reqHdr.op_code == PL_OP_DEVICE_REMOVE && cst == PL_CSTATUS_OK) {
                    PlVHidDrainPollQueue(device);
                    (void)PlVHidCancelPollRequests(ctx, NULL, 0u, 0u);
                }
            }

            if (submitToVhf) {
                NTSTATUS vhfInSt = PlVHidSubmitQueuedInputToVhf(device);
                if (!NT_SUCCESS(vhfInSt)) {
                    PlVHidTraceEmit(PL_VHID_TRACE_VHF_ASYNC, 2u, reqHdr.session_id, reqHdr.request_id,
                                    1u, respHdr.device_generation, PL_VHID_OP_SUBMIT_INPUT, vhfInSt);
                }
            } else if (rebuildVhf) {
                if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                    NTSTATUS vhfSt;
                    WdfWaitLockAcquire(ctx->VhfLifecycleLock, NULL);
                    vhfSt = PlVHidCreateAndStartVhfLocked(device);
                    WdfWaitLockRelease(ctx->VhfLifecycleLock);
                    if (!NT_SUCCESS(vhfSt)) {
                        PlVHidTraceEmit(PL_VHID_TRACE_IOCTL, 2u, reqHdr.session_id, reqHdr.request_id,
                                        1u, respHdr.device_generation, IOCTL_PL_TRANSACT, vhfSt);
                    }
                }
            } else if (deleteVhfNow) {
                if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                    WdfWaitLockAcquire(ctx->VhfLifecycleLock, NULL);
                    PlVHidDeleteVhfSynchronized(ctx);
                    WdfWaitLockRelease(ctx->VhfLifecycleLock);
                }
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

            PlVHidTraceEmit(PL_VHID_TRACE_IOCTL, 4u,
                            reqValid ? reqHdr.session_id : 0u,
                            reqValid ? reqHdr.request_id : 0u,
                            1u,
                            respHdr.device_generation,
                            ((ULONG)reqHdr.family_id << 16) | reqHdr.op_code,
                            status);

            WdfRequestCompleteWithInformation(Request, status, bytesReturned);
            if (triggerSurpriseRemoval) {
                PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 3u, reqHdr.session_id, reqHdr.request_id,
                                1u, respHdr.device_generation, PL_OP_DEVICE_REMOVE, STATUS_SUCCESS);
                WdfDeviceSetFailed(device, WdfDeviceFailedAttemptRestart);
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
        PPL_VHID_REQ_CTX rctx = PlVHidGetRequestContext(Request);

        memset(&reqHdr, 0, sizeof(reqHdr));
        if (fobj != NULL) {
            sessId = PlVHidGetFileContext(fobj)->SessionId;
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
                    PlVHidGetFileContext(fobj)->SessionId = sessId;
                }
            }
        }
        rctx->RequestId = reqId;
        rctx->SessionId = sessId;

        status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        if (NT_SUCCESS(status)) {
            PlContractStatus cst = PL_CSTATUS_DEVICE_REMOVED;

            WdfSpinLockAcquire(ctx->Lock);
            if (ctx->Core == NULL || !ctx->PollQueueActive) {
                WdfSpinLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
                return;
            }
            if (ctx->Core->event_count > 0u) {
                cst = pl_vhid_core_pop_event_frame(
                    ctx->Core, sessId, reqId, (uint8_t*)outBuf, OutputBufferLength, &bytesReturned);
                WdfSpinLockRelease(ctx->Lock);
                status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS
                    : (cst == PL_CSTATUS_BUFFER_TOO_SMALL ? STATUS_BUFFER_TOO_SMALL : STATUS_DEVICE_REMOVED);
                WdfRequestCompleteWithInformation(Request, status, bytesReturned);
                return;
            }
            if (ctx->Core->surprise_removed) {
                WdfSpinLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_REMOVED, 0u);
                return;
            }

            /* Forward atomically under Lock so no event push between empty-check and enqueue is missed */
            status = WdfRequestForwardToIoQueue(Request, ctx->PollQueue);
            WdfSpinLockRelease(ctx->Lock);
            if (NT_SUCCESS(status)) {
                PlVHidTraceEmit(PL_VHID_TRACE_IOCTL, 4u, sessId, reqId, 1u, 0u,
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
            sessId = PlVHidGetFileContext(fobj)->SessionId;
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

        cancelled = PlVHidCancelPollRequests(ctx, hasReqFrame ? NULL : fobj, 0u, hasReqFrame ? sessId : 0u);
        if (ctx->Lock != NULL && ctx->Core != NULL) {
            WdfSpinLockAcquire(ctx->Lock);
            ctx->Core->cancelled_requests += cancelled;
            WdfSpinLockRelease(ctx->Lock);
        }

        status = STATUS_SUCCESS;
        if (hasReqFrame && OutputBufferLength >= PL_CONTRACT_HEADER_SIZE + 4u) {
            PVOID outBuf = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE + 4u, &outBuf, NULL))) {
                PlContractHeader resp;
                uint8_t cntBuf[4];
                memset(&resp, 0, sizeof(resp));
                pl_le32_write(cntBuf, (uint32_t)cancelled);
                pl_contract_header_init(&resp, reqHdr.family_id, reqHdr.op_code,
                                        reqHdr.request_id, sessId,
                                        ctx->Core ? ctx->Core->device_id : 1u);
                resp.flags = PL_CFLAG_RESPONSE;
                resp.device_generation = ctx->Core ? ctx->Core->generation : 1u;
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
        PlVHidTraceEmit(PL_VHID_TRACE_IOCTL, 4u, sessId, cancelled, 1u, 0u, IOCTL_PL_CANCEL_ALL, status);
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static NTSTATUS EvtDevicePrepareHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesRaw,
                                         WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);
    NTSTATUS status = (ctx->Core != NULL) ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;

    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 4u, 0u, 0u, 1u,
                    ctx->Core ? ctx->Core->generation : 0u, 0x0010u, status);
    return status;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceReleaseHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);

    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->PollQueueActive = FALSE;
        WdfSpinLockRelease(ctx->Lock);
    }
    if (ctx->PollQueue != NULL) {
        WdfIoQueuePurgeSynchronously(ctx->PollQueue);
    }
    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 4u, 0u, 0u, 1u,
                    ctx->Core ? ctx->Core->generation : 0u, 0x0011u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState) {
    UNREFERENCED_PARAMETER(PreviousState);
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);

    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->InD0 = TRUE;
        if (ctx->Core != NULL && !ctx->Core->surprise_removed) {
            ctx->Core->started = true;
            ctx->PollQueueActive = TRUE;
        }
        WdfSpinLockRelease(ctx->Lock);
    }
    if (ctx->PollQueue != NULL) {
        WdfIoQueueStart(ctx->PollQueue);
    }
    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 4u, 0u, (uint64_t)PreviousState, 1u,
                    ctx->Core ? ctx->Core->generation : 0u, 0x0020u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);

    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->InD0 = FALSE;
        if (TargetState == WdfPowerDeviceD3Final) {
            ctx->PollQueueActive = FALSE;
        }
        WdfSpinLockRelease(ctx->Lock);
    }
    if (ctx->PollQueue != NULL && TargetState == WdfPowerDeviceD3Final) {
        WdfIoQueuePurgeSynchronously(ctx->PollQueue);
    }
    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 4u, 0u, (uint64_t)TargetState, 1u,
                    ctx->Core ? ctx->Core->generation : 0u, 0x0021u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceQueryRemove(WDFDEVICE Device) {
    UNREFERENCED_PARAMETER(Device);
    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, 0u, 0x0030u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtDeviceQueryStop(WDFDEVICE Device) {
    UNREFERENCED_PARAMETER(Device);
    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 4u, 0u, 0u, 1u, 0u, 0x0031u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtDeviceSurpriseRemoval(WDFDEVICE Device) {
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(Device);

    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->PollQueueActive = FALSE;
        if (ctx->Core != NULL && !ctx->Core->surprise_removed) {
            pl_vhid_core_surprise_remove(ctx->Core);
        }
        WdfSpinLockRelease(ctx->Lock);
    }
    if (ctx->PollQueue != NULL) {
        WdfIoQueuePurgeSynchronously(ctx->PollQueue);
    }
    if (ctx->VhfLifecycleLock != NULL && ctx->Lock != NULL) {
        WdfWaitLockAcquire(ctx->VhfLifecycleLock, NULL);
        PlVHidDeleteVhfSynchronized(ctx);
        WdfWaitLockRelease(ctx->VhfLifecycleLock);
    } else if (ctx->Lock != NULL) {
        PlVHidDeleteVhfSynchronized(ctx);
    }
    PlVHidTraceEmit(PL_VHID_TRACE_PNP_POWER, 3u, 0u, 0u, 1u,
                    ctx->Core ? ctx->Core->generation : 0u, 0x0040u, STATUS_DEVICE_REMOVED);
}

_Use_decl_annotations_
static VOID EvtDeviceCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);

    /*
     * Child objects (PollQueue, default queue) are already disposed by KMDF
     * before the parent's EvtCleanupCallback runs; clear our handle without
     * calling queue methods. Lock & VhfLifecycleLock are parented to WDFDRIVER
     * so they stay valid here and are deleted in EvtDeviceDestroy.
     */
    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        ctx->PollQueueActive = FALSE;
        WdfSpinLockRelease(ctx->Lock);
    }
    ctx->PollQueue = NULL;
    if (ctx->Lock != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        if (ctx->VhfLifecycleLock != NULL) {
            WdfWaitLockAcquire(ctx->VhfLifecycleLock, NULL);
            PlVHidDeleteVhfSynchronized(ctx);
            WdfWaitLockRelease(ctx->VhfLifecycleLock);
        } else {
            PlVHidDeleteVhfSynchronized(ctx);
        }
    }
}

_Use_decl_annotations_
static VOID EvtDeviceDestroy(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VHID_WDF_CTX ctx = PlVHidGetContext(device);
    PlVHidCoreState* coreToFree =
        (PlVHidCoreState*)InterlockedExchangePointer((PVOID volatile*)&ctx->Core, NULL);
    WDFWAITLOCK waitLock =
        (WDFWAITLOCK)InterlockedExchangePointer((PVOID volatile*)&ctx->VhfLifecycleLock, NULL);
    WDFSPINLOCK spinLock =
        (WDFSPINLOCK)InterlockedExchangePointer((PVOID volatile*)&ctx->Lock, NULL);
    if (coreToFree != NULL) {
        ExFreePoolWithTag(coreToFree, PL_VHID_POOL_TAG);
    }
    if (waitLock != NULL) {
        WdfObjectDelete(waitLock);
    }
    if (spinLock != NULL) {
        WdfObjectDelete(spinLock);
    }
}

_Use_decl_annotations_
static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_OBJECT_ATTRIBUTES fileAttrs;
    WDF_OBJECT_ATTRIBUTES reqAttrs;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device = NULL;
    PPL_VHID_WDF_CTX ctx;
    PlVHidCoreState* core = NULL;
    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG pollQCfg;
    NTSTATUS status;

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
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttrs, PL_VHID_FILE_CTX);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, &fileAttrs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&reqAttrs, PL_VHID_REQ_CTX);
    WdfDeviceInitSetRequestAttributes(DeviceInit, &reqAttrs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PL_VHID_WDF_CTX);
    attrs.EvtCleanupCallback = EvtDeviceCleanup;
    attrs.EvtDestroyCallback = EvtDeviceDestroy;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = PlVHidGetContext(device);
    ctx->Lock = NULL;
    ctx->VhfLifecycleLock = NULL;
    ctx->PollQueue = NULL;
    ctx->PollQueueActive = FALSE;
    ctx->VhfHandle = NULL;
    ctx->VhfDeleting = FALSE;
    ctx->InD0 = FALSE;
    ctx->VhfActiveCalls = 0;
    ctx->Core = NULL;
    KeInitializeEvent(&ctx->VhfDrainEvent, NotificationEvent, TRUE);

    core = (PlVHidCoreState*)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PlVHidCoreState), PL_VHID_POOL_TAG);
    if (core == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(core, 0, sizeof(*core));
    pl_vhid_core_init(core, 1u);
    ctx->Core = core;

    /* Parent locks to WDFDRIVER (default parent) so they outlive child disposal and remain valid in EvtDeviceCleanup. */
    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->VhfLifecycleLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_PL_VHID_CTL, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&pollQCfg, WdfIoQueueDispatchManual);
    pollQCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &pollQCfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->PollQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ctx->PollQueueActive = TRUE;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.PowerManaged = WdfFalse;
    qCfg.EvtIoDeviceControl = EvtCtlIoDeviceControl;
    status = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(ctx->VhfLifecycleLock, NULL);
    status = PlVHidCreateAndStartVhfLocked(device);
    WdfWaitLockRelease(ctx->VhfLifecycleLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PlVHidTraceEmit(PL_VHID_TRACE_DRIVER, 4u, 0u, 0u, 1u, 1u, 0x0001u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID EvtDriverContextCleanup(WDFOBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    PlVHidTraceEmit(PL_VHID_TRACE_DRIVER, 4u, 0u, 0u, 0u, 0u, 0x0002u, STATUS_SUCCESS);
    if (g_PlVHidEtwRegHandle != 0) {
        (void)EtwUnregister(g_PlVHidEtwRegHandle);
        g_PlVHidEtwRegHandle = 0;
    }
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    NTSTATUS status;

    if (!NT_SUCCESS(EtwRegister(&GUID_PL_VHID_ETW_PROVIDER, NULL, NULL, &g_PlVHidEtwRegHandle))) {
        g_PlVHidEtwRegHandle = 0;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.EvtCleanupCallback = EvtDriverContextCleanup;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDriverDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, &attrs, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status) && g_PlVHidEtwRegHandle != 0) {
        (void)EtwUnregister(g_PlVHidEtwRegHandle);
        g_PlVHidEtwRegHandle = 0;
    }
    return status;
}
#endif /* PL_BUILD_WDK_KMDF */
