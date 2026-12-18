#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "pl_contract/pl_contract_wire.h"
#include "pl_vusb.h"
#include "pl_vhid.h"

namespace {

int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #c "\n"; ++g_fail; } } while (0)

struct FrameResult {
    PlContractStatus transport_status = PL_CSTATUS_OK;
    PlContractHeader resp{};
    std::vector<uint8_t> payload;
};

FrameResult send_vusb_frame(PlVUsbControllerState* ctrl,
                            uint16_t family,
                            uint16_t op,
                            uint64_t req_id,
                            uint64_t dev_id,
                            uint32_t dev_gen,
                            const uint8_t* payload,
                            size_t payload_len) {
    FrameResult res;
    PlContractHeader req{};
    pl_contract_header_init(&req, family, op, req_id, 1u, dev_id);
    req.device_generation = dev_gen;

    std::vector<uint8_t> in_buf(PL_CONTRACT_HEADER_SIZE + payload_len + 64u);
    std::vector<uint8_t> out_buf(PL_CONTRACT_HEADER_SIZE + PL_USB_URB_HEADER_SIZE + PL_VUSB_MAX_URB_DATA + 64u);
    size_t in_len = 0u, out_len = 0u;

    CHECK(pl_contract_encode_frame(&req, payload, payload_len, in_buf.data(), in_buf.size(), &in_len) == PL_CSTATUS_OK);
    res.transport_status = pl_vusb_controller_handle_frame(
        ctrl, in_buf.data(), in_len, out_buf.data(), out_buf.size(), &out_len);

    if (res.transport_status == PL_CSTATUS_OK) {
        const uint8_t* rpay = nullptr;
        size_t rlen = 0u;
        CHECK(pl_contract_validate_frame(out_buf.data(), out_len, &res.resp, &rpay, &rlen) == PL_CSTATUS_OK);
        if (rpay && rlen > 0u) {
            res.payload.assign(rpay, rpay + rlen);
        }
    }
    return res;
}

FrameResult submit_control_urb(PlVUsbControllerState* ctrl,
                               uint64_t req_id,
                               uint64_t dev_id,
                               uint32_t dev_gen,
                               uint8_t bmRequestType,
                               uint8_t bRequest,
                               uint16_t wValue,
                               uint16_t wIndex,
                               uint16_t wLength,
                               const uint8_t* out_stage_data = nullptr,
                               size_t out_stage_len = 0u) {
    PlUsbUrbHeader urb{};
    urb.endpoint_address = ((bmRequestType & 0x80u) != 0u) ? 0x80u : 0x00u;
    urb.transfer_type = static_cast<uint8_t>(PL_USB_XFER_CONTROL);
    urb.transfer_length = wLength;
    urb.setup_packet[0] = bmRequestType;
    urb.setup_packet[1] = bRequest;
    pl_le16_write(urb.setup_packet + 2u, wValue);
    pl_le16_write(urb.setup_packet + 4u, wIndex);
    pl_le16_write(urb.setup_packet + 6u, wLength);

    std::vector<uint8_t> buf(PL_USB_URB_HEADER_SIZE + out_stage_len);
    CHECK(pl_usb_urb_header_encode(&urb, buf.data(), buf.size()) == PL_CSTATUS_OK);
    if (out_stage_data && out_stage_len > 0u) {
        std::memcpy(buf.data() + PL_USB_URB_HEADER_SIZE, out_stage_data, out_stage_len);
    }
    return send_vusb_frame(ctrl, PL_FAMILY_USB, PL_USB_OP_SUBMIT_URB,
                           req_id, dev_id, dev_gen, buf.data(), buf.size());
}

FrameResult submit_data_urb(PlVUsbControllerState* ctrl,
                            uint64_t req_id,
                            uint64_t dev_id,
                            uint32_t dev_gen,
                            uint8_t ep_addr,
                            PlUsbTransferType xfer_type,
                            uint32_t transfer_length,
                            const uint8_t* out_data = nullptr,
                            size_t out_data_len = 0u) {
    PlUsbUrbHeader urb{};
    urb.endpoint_address = ep_addr;
    urb.transfer_type = static_cast<uint8_t>(xfer_type);
    urb.transfer_length = transfer_length;

    std::vector<uint8_t> buf(PL_USB_URB_HEADER_SIZE + out_data_len);
    CHECK(pl_usb_urb_header_encode(&urb, buf.data(), buf.size()) == PL_CSTATUS_OK);
    if (out_data && out_data_len > 0u) {
        std::memcpy(buf.data() + PL_USB_URB_HEADER_SIZE, out_data, out_data_len);
    }
    return send_vusb_frame(ctrl, PL_FAMILY_USB, PL_USB_OP_SUBMIT_URB,
                           req_id, dev_id, dev_gen, buf.data(), buf.size());
}

FrameResult attach_personality(PlVUsbControllerState* ctrl,
                               uint64_t req_id,
                               uint64_t dev_id,
                               PlVUsbPersonality p,
                               uint8_t flags = PL_VUSB_ATTACH_FLAG_LOOPBACK,
                               uint16_t vid = PL_VUSB_VID_SYNTHETIC,
                               uint16_t pid = 0u) {
    PlVUsbAttachPayload ap{};
    ap.port_index = 0u;
    ap.personality = static_cast<uint8_t>(p);
    ap.speed = static_cast<uint8_t>(PL_VUSB_SPEED_FULL);
    ap.flags = flags;
    ap.vid = vid;
    ap.pid = pid;
    uint8_t raw[PL_VUSB_ATTACH_PAYLOAD_SIZE];
    CHECK(pl_vusb_attach_payload_encode(&ap, raw, sizeof(raw)) == PL_CSTATUS_OK);
    return send_vusb_frame(ctrl, PL_FAMILY_USB, PL_USB_OP_ATTACH_DEVICE,
                           req_id, dev_id, 0u, raw, sizeof(raw));
}

void test_vusb_hello_and_personalities() {
    auto ctrl = std::make_unique<PlVUsbControllerState>();
    pl_vusb_controller_init(ctrl.get(), 1u);

    /* 1. HELLO negotiation confirms V4 fidelity & USB + FAULT_INJECT + CANCEL + EVENTS capabilities */
    PlHelloPayload client_h{1u, 1u, 0u, 0u, 65536u, 4u, PL_CCAP_USB | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
    uint8_t hraw[PL_HELLO_PAYLOAD_SIZE];
    CHECK(pl_hello_encode(&client_h, hraw, sizeof(hraw)) == PL_CSTATUS_OK);
    auto hres = send_vusb_frame(ctrl.get(), PL_FAMILY_CONTROL, PL_OP_HELLO, 1u, 0u, 0u, hraw, sizeof(hraw));
    CHECK(hres.transport_status == PL_CSTATUS_OK && hres.resp.status == PL_CSTATUS_OK);
    PlHelloPayload neg{};
    CHECK(pl_hello_decode(hres.payload.data(), hres.payload.size(), &neg) == PL_CSTATUS_OK);
    CHECK(neg.fidelity_level == 4u &&
          (neg.capability_mask & (PL_CCAP_USB | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS)) ==
          (PL_CCAP_USB | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS));

    /* 2. Reject disallowed VID (including unassigned 0xFFFF) and out-of-range PID (> 0x000F) */
    auto bad_vid = attach_personality(ctrl.get(), 2u, 999u, PL_VUSB_PERSONALITY_PRINTER, 0u, 0xFFFFu, 0x0001u);
    CHECK(bad_vid.transport_status == PL_CSTATUS_OK && bad_vid.resp.status == PL_CSTATUS_PERMISSION_DENIED);
    auto bad_pid = attach_personality(ctrl.get(), 3u, 998u, PL_VUSB_PERSONALITY_PRINTER, 0u, PL_VUSB_VID_SYNTHETIC, 0x0010u);
    CHECK(bad_pid.transport_status == PL_CSTATUS_OK && bad_pid.resp.status == PL_CSTATUS_PERMISSION_DENIED);

    /* 3. Attach all 5 personalities (Printer, CDC-ACM, HID, Vendor Bulk, Composite) */
    struct Spec { uint64_t dev_id; PlVUsbPersonality p; uint16_t expected_pid; };
    const Spec specs[5] = {
        {101u, PL_VUSB_PERSONALITY_PRINTER,     PL_VUSB_PID_PRINTER},
        {102u, PL_VUSB_PERSONALITY_CDC_ACM,     PL_VUSB_PID_CDC_ACM},
        {103u, PL_VUSB_PERSONALITY_HID,         PL_VUSB_PID_HID},
        {104u, PL_VUSB_PERSONALITY_VENDOR_BULK, PL_VUSB_PID_VENDOR_BULK},
        {105u, PL_VUSB_PERSONALITY_COMPOSITE,   PL_VUSB_PID_COMPOSITE}
    };

    uint64_t req = 10u;
    for (const auto& s : specs) {
        auto a = attach_personality(ctrl.get(), req++, s.dev_id, s.p);
        CHECK(a.transport_status == PL_CSTATUS_OK && a.resp.status == PL_CSTATUS_OK);
        CHECK(a.payload.size() == 8u);
        CHECK(pl_le16_read(a.payload.data() + 2u) == PL_VUSB_VID_SYNTHETIC);
        CHECK(pl_le16_read(a.payload.data() + 4u) == s.expected_pid);

        /* Fetch Device & Configuration descriptors over EP0 and validate structurally */
        auto d = submit_control_urb(ctrl.get(), req++, s.dev_id, a.resp.device_generation, 0x80u, 0x06u, 0x0100u, 0u, 18u);
        CHECK(d.transport_status == PL_CSTATUS_OK && d.resp.status == PL_CSTATUS_OK);
        PlUsbUrbHeader durb{};
        CHECK(pl_usb_urb_header_decode(d.payload.data(), d.payload.size(), &durb) == PL_CSTATUS_OK);
        CHECK(durb.actual_length == 18u);

        auto c = submit_control_urb(ctrl.get(), req++, s.dev_id, a.resp.device_generation, 0x80u, 0x06u, 0x0200u, 0u, 256u);
        CHECK(c.transport_status == PL_CSTATUS_OK && c.resp.status == PL_CSTATUS_OK);
        PlUsbUrbHeader curb{};
        CHECK(pl_usb_urb_header_decode(c.payload.data(), c.payload.size(), &curb) == PL_CSTATUS_OK);
        CHECK(curb.actual_length >= 32u);

        CHECK(pl_vusb_validate_descriptors(d.payload.data() + PL_USB_URB_HEADER_SIZE, durb.actual_length,
                                           c.payload.data() + PL_USB_URB_HEADER_SIZE, curb.actual_length) == PL_CSTATUS_OK);
    }

    /* 4. Verify Printer descriptor specifics (0x07/0x01/0x02, bMaxPacketSize0=8) */
    PlVUsbPortState* prn = pl_vusb_controller_find_port_by_device(ctrl.get(), 101u);
    CHECK(prn != nullptr && prn->device_desc[7] == 8u);
    CHECK(prn->config_desc[14] == 0x07u && prn->config_desc[15] == 0x01u && prn->config_desc[16] == 0x02u);

    /* 5. Verify CDC-ACM SET_LINE_CODING / GET_LINE_CODING + transfer_length < 7 rejection */
    PlVUsbPortState* cdc = pl_vusb_controller_find_port_by_device(ctrl.get(), 102u);
    CHECK(cdc != nullptr);
    uint8_t cdc_lc[7] = {0x00u, 0x4Bu, 0x00u, 0x00u, 0u, 0u, 8u}; /* 19200 8N1 */
    /* Reject transfer_length < 7 even when payload bytes >= 7 */
    auto bad_slc = submit_control_urb(ctrl.get(), req++, 102u, cdc->generation, 0x21u, 0x20u, 0u, 0u, 4u, cdc_lc, sizeof(cdc_lc));
    CHECK(bad_slc.transport_status == PL_CSTATUS_OK && bad_slc.resp.status == PL_CSTATUS_BUFFER_TOO_SMALL);

    auto slc = submit_control_urb(ctrl.get(), req++, 102u, cdc->generation, 0x21u, 0x20u, 0u, 0u, 7u, cdc_lc, sizeof(cdc_lc));
    CHECK(slc.resp.status == PL_CSTATUS_OK);
    auto glc = submit_control_urb(ctrl.get(), req++, 102u, cdc->generation, 0xA1u, 0x21u, 0u, 0u, 7u);
    CHECK(glc.resp.status == PL_CSTATUS_OK && glc.payload.size() == PL_USB_URB_HEADER_SIZE + 7u);
    CHECK(pl_le32_read(glc.payload.data() + PL_USB_URB_HEADER_SIZE) == 19200u);

    /* Reject out_data == nullptr with out_data_cap > 0 in pl_vusb_port_submit_urb */
    {
        PlUsbUrbHeader req_urb{}, out_urb{};
        req_urb.endpoint_address = 0x81u;
        req_urb.transfer_type = static_cast<uint8_t>(PL_USB_XFER_BULK);
        req_urb.transfer_length = 64u;
        CHECK(pl_vusb_port_submit_urb(prn, &req_urb, nullptr, 0u, &out_urb, nullptr, 64u) == PL_CSTATUS_INVALID_ARG);
    }

    /* 6. Verify HID GET_DESCRIPTOR (Report Desc 0x22) + Interrupt OUT/IN loopback */
    PlVUsbPortState* hid = pl_vusb_controller_find_port_by_device(ctrl.get(), 103u);
    CHECK(hid != nullptr);
    auto hdesc = submit_control_urb(ctrl.get(), req++, 103u, hid->generation, 0x81u, 0x06u, 0x2200u, 0u, 64u);
    CHECK(hdesc.resp.status == PL_CSTATUS_OK && hdesc.payload.size() == PL_USB_URB_HEADER_SIZE + 31u);
    CHECK(hdesc.payload[PL_USB_URB_HEADER_SIZE] == 0x06u && hdesc.payload.back() == 0xC0u);

    const uint8_t hid_pkt[8] = {1u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u};
    auto hout = submit_data_urb(ctrl.get(), req++, 103u, hid->generation, 0x01u, PL_USB_XFER_INTERRUPT, 8u, hid_pkt, sizeof(hid_pkt));
    CHECK(hout.resp.status == PL_CSTATUS_OK);
    auto hin = submit_data_urb(ctrl.get(), req++, 103u, hid->generation, 0x81u, PL_USB_XFER_INTERRUPT, 8u);
    CHECK(hin.resp.status == PL_CSTATUS_OK && hin.payload.size() == PL_USB_URB_HEADER_SIZE + 8u);
    CHECK(std::memcmp(hin.payload.data() + PL_USB_URB_HEADER_SIZE, hid_pkt, sizeof(hid_pkt)) == 0);

    /* 7. Verify Composite device supports BOTH Printer GET_DEVICE_ID and CDC GET_LINE_CODING */
    PlVUsbPortState* comp = pl_vusb_controller_find_port_by_device(ctrl.get(), 105u);
    CHECK(comp != nullptr && comp->device_desc[4] == 0xEFu);
    auto comp_id = submit_control_urb(ctrl.get(), req++, 105u, comp->generation, 0xA1u, 0x00u, 0u, 0u, 256u);
    CHECK(comp_id.resp.status == PL_CSTATUS_OK && comp_id.payload.size() > PL_USB_URB_HEADER_SIZE + 20u);
    auto comp_lc = submit_control_urb(ctrl.get(), req++, 105u, comp->generation, 0xA1u, 0x21u, 0u, 1u, 7u);
    CHECK(comp_lc.resp.status == PL_CSTATUS_OK && comp_lc.payload.size() == PL_USB_URB_HEADER_SIZE + 7u);

    /* 8. Fill remaining 3 ports up to 8-port capacity; 9th port fails cleanly */
    CHECK(attach_personality(ctrl.get(), req++, 106u, PL_VUSB_PERSONALITY_PRINTER).resp.status == PL_CSTATUS_OK);
    CHECK(attach_personality(ctrl.get(), req++, 107u, PL_VUSB_PERSONALITY_PRINTER).resp.status == PL_CSTATUS_OK);
    CHECK(attach_personality(ctrl.get(), req++, 108u, PL_VUSB_PERSONALITY_PRINTER).resp.status == PL_CSTATUS_OK);
    CHECK(attach_personality(ctrl.get(), req++, 109u, PL_VUSB_PERSONALITY_PRINTER).resp.status == PL_CSTATUS_NO_MEMORY);
}

void test_vusb_printer_ops_bulk_stall_faults_and_detach() {
    auto ctrl = std::make_unique<PlVUsbControllerState>();
    pl_vusb_controller_init(ctrl.get(), 2u);
    uint64_t req = 100u;

    /* Attach Printer Class (0x07/0x01/0x02) with loopback + initial SOFT_RESET stall enabled */
    auto a = attach_personality(ctrl.get(), req++, 501u, PL_VUSB_PERSONALITY_PRINTER,
                                static_cast<uint8_t>(PL_VUSB_ATTACH_FLAG_LOOPBACK | PL_VUSB_ATTACH_FLAG_SOFT_RESET_STALL));
    CHECK(a.transport_status == PL_CSTATUS_OK && a.resp.status == PL_CSTATUS_OK);
    uint32_t gen = a.resp.device_generation;
    CHECK(gen >= 1u);

    /* 1. GET_DEVICE_ID (0xA1 / 0x00) */
    auto did = submit_control_urb(ctrl.get(), req++, 501u, gen, 0xA1u, 0x00u, 0u, 0u, 256u);
    CHECK(did.transport_status == PL_CSTATUS_OK && did.resp.status == PL_CSTATUS_OK);
    PlUsbUrbHeader did_urb{};
    CHECK(pl_usb_urb_header_decode(did.payload.data(), did.payload.size(), &did_urb) == PL_CSTATUS_OK);
    CHECK(did_urb.actual_length > 20u);
    const uint8_t* id_bytes = did.payload.data() + PL_USB_URB_HEADER_SIZE;
    uint16_t be_len = static_cast<uint16_t>((static_cast<uint16_t>(id_bytes[0]) << 8) | id_bytes[1]);
    CHECK(be_len == did_urb.actual_length);
    std::string ieee_id(reinterpret_cast<const char*>(id_bytes + 2u), did_urb.actual_length - 2u);
    CHECK(ieee_id.find("MFG:PeripheralLink;MDL:PL-REF-LP1;CMD:PLDL;CLS:PRINTER;") != std::string::npos);

    /* 2. GET_PORT_STATUS (0xA1 / 0x01) */
    auto ps = submit_control_urb(ctrl.get(), req++, 501u, gen, 0xA1u, 0x01u, 0u, 0u, 1u);
    CHECK(ps.resp.status == PL_CSTATUS_OK && ps.payload.size() == PL_USB_URB_HEADER_SIZE + 1u);
    CHECK(ps.payload[PL_USB_URB_HEADER_SIZE] == (PL_VUSB_PRINTER_STATUS_SELECTED | PL_VUSB_PRINTER_STATUS_NOT_ERROR));

    /* 3. SOFT_RESET (0x21 / 0x02) STALL & recovery */
    auto sr_stall = submit_control_urb(ctrl.get(), req++, 501u, gen, 0x21u, 0x02u, 0u, 0u, 0u);
    CHECK(sr_stall.transport_status == PL_CSTATUS_OK && sr_stall.resp.status == PL_CSTATUS_STALLED);
    PlUsbUrbHeader sr_urb{};
    CHECK(pl_usb_urb_header_decode(sr_stall.payload.data(), sr_stall.payload.size(), &sr_urb) == PL_CSTATUS_OK);
    CHECK(sr_urb.urb_status == PL_CSTATUS_STALLED);

    /* EP0 recovers automatically on next SETUP packet per USB 2.0 Section 8.5.3.4 */
    auto ps_after_stall = submit_control_urb(ctrl.get(), req++, 501u, gen, 0xA1u, 0x01u, 0u, 0u, 1u);
    CHECK(ps_after_stall.resp.status == PL_CSTATUS_OK);

    /* Disable SOFT_RESET STALL fault via PL_OP_FAULT_INJECT -> SOFT_RESET now succeeds */
    PlFaultInjectPayload clear_sr{static_cast<uint32_t>(PL_VUSB_FAULT_SOFT_RESET_STALL), 0u, 0u, 0u, 0u, 0u};
    uint8_t fi_raw[PL_FAULT_INJECT_SIZE];
    CHECK(pl_fault_inject_encode(&clear_sr, fi_raw, sizeof(fi_raw)) == PL_CSTATUS_OK);
    auto fi_res = send_vusb_frame(ctrl.get(), PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, req++, 501u, gen, fi_raw, sizeof(fi_raw));
    CHECK(fi_res.resp.status == PL_CSTATUS_OK);

    auto sr_ok = submit_control_urb(ctrl.get(), req++, 501u, gen, 0x21u, 0x02u, 0u, 0u, 0u);
    CHECK(sr_ok.resp.status == PL_CSTATUS_OK);
    PlVUsbPortState* prn = pl_vusb_controller_find_port_by_device(ctrl.get(), 501u);
    CHECK(prn != nullptr && prn->soft_reset_count == 1u);

    /* 4. Bulk OUT -> IN loopback across multiple 64-byte full-speed packets (150B = 64 + 64 + 22) */
    std::vector<uint8_t> bulk_tx(150u);
    for (size_t i = 0; i < bulk_tx.size(); ++i) {
        bulk_tx[i] = static_cast<uint8_t>((i * 7u + 0x21u) & 0xFFu);
    }
    auto bout = submit_data_urb(ctrl.get(), req++, 501u, gen, 0x01u, PL_USB_XFER_BULK,
                                static_cast<uint32_t>(bulk_tx.size()), bulk_tx.data(), bulk_tx.size());
    CHECK(bout.resp.status == PL_CSTATUS_OK);
    PlUsbUrbHeader bout_urb{};
    CHECK(pl_usb_urb_header_decode(bout.payload.data(), bout.payload.size(), &bout_urb) == PL_CSTATUS_OK);
    CHECK(bout_urb.actual_length == 150u);
    CHECK(prn->endpoints[1].packets_transferred == 3u); /* 64 + 64 + 22 */

    /* Undersized output buffer on Bulk IN SUBMIT_URB MUST return BUFFER_TOO_SMALL without popping bulk_in_ring */
    {
        PlUsbUrbHeader in_u{};
        in_u.endpoint_address = 0x81u;
        in_u.transfer_type = static_cast<uint8_t>(PL_USB_XFER_BULK);
        in_u.transfer_length = 256u;
        uint8_t u_raw[PL_USB_URB_HEADER_SIZE];
        CHECK(pl_usb_urb_header_encode(&in_u, u_raw, sizeof(u_raw)) == PL_CSTATUS_OK);
        PlContractHeader req_hdr{};
        pl_contract_header_init(&req_hdr, PL_FAMILY_USB, PL_USB_OP_SUBMIT_URB, req++, 1u, 501u);
        req_hdr.device_generation = gen;
        uint8_t in_f[256];
        size_t in_l = 0u, tiny_l = 0u;
        CHECK(pl_contract_encode_frame(&req_hdr, u_raw, sizeof(u_raw), in_f, sizeof(in_f), &in_l) == PL_CSTATUS_OK);
        uint8_t tiny_f[PL_CONTRACT_HEADER_SIZE + PL_USB_URB_HEADER_SIZE + 8u] = {};
        CHECK(pl_vusb_controller_handle_frame(ctrl.get(), in_f, in_l, tiny_f, sizeof(tiny_f), &tiny_l) == PL_CSTATUS_BUFFER_TOO_SMALL);
        CHECK(prn->bulk_in_count == 150u);
    }

    auto bin = submit_data_urb(ctrl.get(), req++, 501u, gen, 0x81u, PL_USB_XFER_BULK, 256u);
    CHECK(bin.resp.status == PL_CSTATUS_OK);
    PlUsbUrbHeader bin_urb{};
    CHECK(pl_usb_urb_header_decode(bin.payload.data(), bin.payload.size(), &bin_urb) == PL_CSTATUS_OK);
    CHECK(bin_urb.actual_length == 150u);
    CHECK(bin.payload.size() == PL_USB_URB_HEADER_SIZE + 150u);
    CHECK(std::memcmp(bin.payload.data() + PL_USB_URB_HEADER_SIZE, bulk_tx.data(), bulk_tx.size()) == 0);
    CHECK(prn->endpoints[17].packets_transferred == 3u);

    /* 5. Endpoint STALL + GET_STATUS(ENDPOINT) + CLEAR_STALL + CLEAR_FEATURE(ENDPOINT_HALT) */
    uint8_t ep_in = 0x81u;
    CHECK(send_vusb_frame(ctrl.get(), PL_FAMILY_USB, PL_USB_OP_SET_STALL, req++, 501u, gen, &ep_in, 1u).resp.status == PL_CSTATUS_OK);
    auto ep_stat_halted = submit_control_urb(ctrl.get(), req++, 501u, gen, 0x82u, 0x00u, 0u, ep_in, 2u);
    CHECK(ep_stat_halted.resp.status == PL_CSTATUS_OK);
    CHECK(pl_le16_read(ep_stat_halted.payload.data() + PL_USB_URB_HEADER_SIZE) == 0x0001u);

    auto bin_stalled = submit_data_urb(ctrl.get(), req++, 501u, gen, ep_in, PL_USB_XFER_BULK, 64u);
    CHECK(bin_stalled.resp.status == PL_CSTATUS_STALLED);

    CHECK(send_vusb_frame(ctrl.get(), PL_FAMILY_USB, PL_USB_OP_CLEAR_STALL, req++, 501u, gen, &ep_in, 1u).resp.status == PL_CSTATUS_OK);
    auto ep_stat_clear = submit_control_urb(ctrl.get(), req++, 501u, gen, 0x82u, 0x00u, 0u, ep_in, 2u);
    CHECK(pl_le16_read(ep_stat_clear.payload.data() + PL_USB_URB_HEADER_SIZE) == 0x0000u);
    CHECK(submit_data_urb(ctrl.get(), req++, 501u, gen, ep_in, PL_USB_XFER_BULK, 64u).resp.status == PL_CSTATUS_OK);

    /* Standard USB CLEAR_FEATURE(ENDPOINT_HALT) clears Bulk OUT 0x01 stall */
    uint8_t ep_out = 0x01u;
    CHECK(send_vusb_frame(ctrl.get(), PL_FAMILY_USB, PL_USB_OP_SET_STALL, req++, 501u, gen, &ep_out, 1u).resp.status == PL_CSTATUS_OK);
    CHECK(submit_data_urb(ctrl.get(), req++, 501u, gen, ep_out, PL_USB_XFER_BULK, 4u, bulk_tx.data(), 4u).resp.status == PL_CSTATUS_STALLED);
    CHECK(submit_control_urb(ctrl.get(), req++, 501u, gen, 0x02u, 0x01u, 0u, ep_out, 0u).resp.status == PL_CSTATUS_OK);
    CHECK(submit_data_urb(ctrl.get(), req++, 501u, gen, ep_out, PL_USB_XFER_BULK, 4u, bulk_tx.data(), 4u).resp.status == PL_CSTATUS_OK);

    /* 6. BUS_RESET clears stalls, resets configuration, and increments generation */
    CHECK(send_vusb_frame(ctrl.get(), PL_FAMILY_USB, PL_USB_OP_SET_STALL, req++, 501u, gen, &ep_out, 1u).resp.status == PL_CSTATUS_OK);
    auto br = send_vusb_frame(ctrl.get(), PL_FAMILY_USB, PL_USB_OP_BUS_RESET, req++, 501u, gen, nullptr, 0u);
    CHECK(br.resp.status == PL_CSTATUS_OK && br.resp.device_generation > gen);
    gen = br.resp.device_generation;
    CHECK(!prn->endpoints[1].stalled && prn->configuration_value == 0u && prn->bus_reset_count == 1u);

    /* 7. Malformed descriptor fault injection (on-demand via PL_OP_FAULT_INJECT + custom attach rejection) */
    PlFaultInjectPayload bad_desc_fi{static_cast<uint32_t>(PL_VUSB_FAULT_MALFORMED_DESCRIPTOR), 1000000u, 0u, 0u, 1u, 1u};
    CHECK(pl_fault_inject_encode(&bad_desc_fi, fi_raw, sizeof(fi_raw)) == PL_CSTATUS_OK);
    CHECK(send_vusb_frame(ctrl.get(), PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, req++, 501u, gen, fi_raw, sizeof(fi_raw)).resp.status == PL_CSTATUS_OK);

    auto bad_dev = submit_control_urb(ctrl.get(), req++, 501u, gen, 0x80u, 0x06u, 0x0100u, 0u, 18u);
    auto bad_cfg = submit_control_urb(ctrl.get(), req++, 501u, gen, 0x80u, 0x06u, 0x0200u, 0u, 256u);
    PlUsbUrbHeader bdu{}, bcu{};
    CHECK(pl_usb_urb_header_decode(bad_dev.payload.data(), bad_dev.payload.size(), &bdu) == PL_CSTATUS_OK);
    CHECK(pl_usb_urb_header_decode(bad_cfg.payload.data(), bad_cfg.payload.size(), &bcu) == PL_CSTATUS_OK);
    CHECK(pl_vusb_validate_descriptors(bad_dev.payload.data() + PL_USB_URB_HEADER_SIZE, bdu.actual_length,
                                       bad_cfg.payload.data() + PL_USB_URB_HEADER_SIZE, bcu.actual_length) != PL_CSTATUS_OK);

    /* Direct custom attach with truncated/corrupted descriptor blob rejected */
    uint8_t corrupt_dev[18] = {};
    uint8_t corrupt_cfg[9] = {9u, 0x02u, 0xFFu, 0x00u, 1u, 1u, 0u, 0xC0u, 50u}; /* wTotalLength mismatch */
    PlVUsbAttachPayload custom_ap{0u, static_cast<uint8_t>(PL_VUSB_PERSONALITY_PRINTER),
                                  static_cast<uint8_t>(PL_VUSB_SPEED_FULL), 0u,
                                  PL_VUSB_VID_SYNTHETIC, PL_VUSB_PID_PRINTER, 18u, 9u, 0u};
    CHECK(pl_vusb_controller_attach_port(ctrl.get(), 502u, &custom_ap, corrupt_dev, corrupt_cfg, nullptr, nullptr) == PL_CSTATUS_INVALID_ARG);

    /* 8. Surprise detach increments device_generation & rejects stale-generation URBs */
    uint32_t stale_gen = gen;
    uint8_t surprise_flags[4];
    pl_le32_write(surprise_flags, PL_VUSB_DETACH_FLAG_SURPRISE);
    auto det = send_vusb_frame(ctrl.get(), PL_FAMILY_USB, PL_USB_OP_DETACH_DEVICE, req++, 501u, stale_gen, surprise_flags, 4u);
    CHECK(det.transport_status == PL_CSTATUS_OK && det.resp.status == PL_CSTATUS_OK);
    CHECK(det.resp.device_generation > stale_gen);

    auto stale_urb = submit_control_urb(ctrl.get(), req++, 501u, stale_gen, 0xA1u, 0x01u, 0u, 0u, 1u);
    CHECK(stale_urb.transport_status == PL_CSTATUS_DEVICE_REMOVED);

    /* Re-attach same device_id: stale_gen still rejected, new generation succeeds */
    auto reatt = attach_personality(ctrl.get(), req++, 501u, PL_VUSB_PERSONALITY_PRINTER);
    CHECK(reatt.resp.status == PL_CSTATUS_OK && reatt.resp.device_generation > det.resp.device_generation);
    CHECK(submit_control_urb(ctrl.get(), req++, 501u, stale_gen, 0xA1u, 0x01u, 0u, 0u, 1u).transport_status == PL_CSTATUS_DEVICE_REMOVED);
    CHECK(submit_control_urb(ctrl.get(), req++, 501u, reatt.resp.device_generation, 0xA1u, 0x01u, 0u, 0u, 1u).resp.status == PL_CSTATUS_OK);

    /* 9. Corrupted CRC frame rejected with PL_CSTATUS_BAD_CHECKSUM */
    PlContractHeader bad_hdr{};
    pl_contract_header_init(&bad_hdr, PL_FAMILY_CONTROL, PL_OP_PING, req++, 1u, 0u);
    uint8_t raw_in[128], raw_out[128];
    size_t raw_in_len = 0u, raw_out_len = 0u;
    CHECK(pl_contract_encode_frame(&bad_hdr, nullptr, 0u, raw_in, sizeof(raw_in), &raw_in_len) == PL_CSTATUS_OK);
    raw_in[18] ^= 0xA5u; /* Corrupt header bytes covered by CRC-32 */
    CHECK(pl_vusb_controller_handle_frame(ctrl.get(), raw_in, raw_in_len, raw_out, sizeof(raw_out), &raw_out_len) == PL_CSTATUS_BAD_CHECKSUM);
    /* 10. METHOD_BUFFERED aliasing regression: in_frame == out_frame single shared buffer */
    {
        std::vector<uint8_t> shared(PL_CONTRACT_HEADER_SIZE + PL_USB_URB_HEADER_SIZE + PL_VUSB_MAX_URB_DATA + 64u);
        PlVUsbAttachPayload ap{};
        ap.port_index = 0u;
        ap.personality = static_cast<uint8_t>(PL_VUSB_PERSONALITY_PRINTER);
        ap.speed = static_cast<uint8_t>(PL_VUSB_SPEED_FULL);
        ap.flags = PL_VUSB_ATTACH_FLAG_LOOPBACK;
        ap.vid = PL_VUSB_VID_SYNTHETIC;
        ap.pid = PL_VUSB_PID_PRINTER;
        uint8_t ap_raw[PL_VUSB_ATTACH_PAYLOAD_SIZE];
        CHECK(pl_vusb_attach_payload_encode(&ap, ap_raw, sizeof(ap_raw)) == PL_CSTATUS_OK);

        PlContractHeader req_h{}, resp_h{};
        size_t in_len = 0u, out_len = 0u;
        const uint8_t* rpay = nullptr;
        size_t rlen = 0u;

        pl_contract_header_init(&req_h, PL_FAMILY_USB, PL_USB_OP_ATTACH_DEVICE, req++, 1u, 555u);
        CHECK(pl_contract_encode_frame(&req_h, ap_raw, sizeof(ap_raw), shared.data(), shared.size(), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vusb_controller_handle_frame(ctrl.get(), shared.data(), in_len, shared.data(), shared.size(), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(shared.data(), out_len, &resp_h, &rpay, &rlen) == PL_CSTATUS_OK);
        CHECK(resp_h.status == PL_CSTATUS_OK && rlen == 8u && rpay[0] >= 1u && rpay[0] <= PL_VUSB_MAX_PORTS);
        uint32_t alias_gen = resp_h.device_generation;

        /* Submit GET_DEVICE_ID URB with in_frame == out_frame */
        PlUsbUrbHeader urb{};
        urb.endpoint_address = 0x80u;
        urb.transfer_type = static_cast<uint8_t>(PL_USB_XFER_CONTROL);
        urb.transfer_length = 256u;
        urb.setup_packet[0] = 0xA1u;
        urb.setup_packet[1] = 0x00u;
        pl_le16_write(urb.setup_packet + 6u, 256u);
        uint8_t urb_raw[PL_USB_URB_HEADER_SIZE];
        CHECK(pl_usb_urb_header_encode(&urb, urb_raw, sizeof(urb_raw)) == PL_CSTATUS_OK);

        pl_contract_header_init(&req_h, PL_FAMILY_USB, PL_USB_OP_SUBMIT_URB, req++, 1u, 555u);
        req_h.device_generation = alias_gen;
        CHECK(pl_contract_encode_frame(&req_h, urb_raw, sizeof(urb_raw), shared.data(), shared.size(), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vusb_controller_handle_frame(ctrl.get(), shared.data(), in_len, shared.data(), shared.size(), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(shared.data(), out_len, &resp_h, &rpay, &rlen) == PL_CSTATUS_OK);
        CHECK(resp_h.status == PL_CSTATUS_OK && rlen > PL_USB_URB_HEADER_SIZE + 20u);

        /* Detach device with in_frame == out_frame */
        pl_contract_header_init(&req_h, PL_FAMILY_USB, PL_USB_OP_DETACH_DEVICE, req++, 1u, 555u);
        req_h.device_generation = alias_gen;
        CHECK(pl_contract_encode_frame(&req_h, nullptr, 0u, shared.data(), shared.size(), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vusb_controller_handle_frame(ctrl.get(), shared.data(), in_len, shared.data(), shared.size(), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(shared.data(), out_len, &resp_h, nullptr, nullptr) == PL_CSTATUS_OK);
        CHECK(resp_h.status == PL_CSTATUS_OK && resp_h.device_generation > alias_gen);
    }

    /* 7. MS OS 2.0 BOS + Descriptor Set (VENDOR_BULK bcdUSB=0x0210), empty CANCEL, SESSION_CLOSE, DEVICE_REMOVE(0) */
    {
        auto va = attach_personality(ctrl.get(), req++, 601u, PL_VUSB_PERSONALITY_VENDOR_BULK);
        CHECK(va.resp.status == PL_CSTATUS_OK);
        PlVUsbPortState* vp = pl_vusb_controller_find_port_by_device(ctrl.get(), 601u);
        CHECK(vp != nullptr && vp->device_desc[2] == 0x10u && vp->device_desc[3] == 0x02u);

        auto bos = submit_control_urb(ctrl.get(), req++, 601u, va.resp.device_generation, 0x80u, 0x06u, 0x0F00u, 0u, 64u);
        CHECK(bos.resp.status == PL_CSTATUS_OK && bos.payload.size() == PL_USB_URB_HEADER_SIZE + PL_VUSB_BOS_DESC_SIZE);
        const uint8_t* bos_p = bos.payload.data() + PL_USB_URB_HEADER_SIZE;
        CHECK(bos_p[0] == 5u && bos_p[1] == 0x0Fu && pl_le16_read(bos_p + 2u) == PL_VUSB_BOS_DESC_SIZE && bos_p[4] == 2u);
        CHECK(bos_p[5] == 7u && bos_p[6] == 0x10u && bos_p[7] == 0x02u);
        CHECK(pl_le16_read(bos_p + 36u) == PL_VUSB_MSOS20_SET_SIZE && bos_p[38] == PL_VUSB_MSOS20_VENDOR_CODE);

        auto msos = submit_control_urb(ctrl.get(), req++, 601u, va.resp.device_generation,
                                       0xC0u, PL_VUSB_MSOS20_VENDOR_CODE, 0x0000u, 0x0007u, 256u);
        CHECK(msos.resp.status == PL_CSTATUS_OK && msos.payload.size() == PL_USB_URB_HEADER_SIZE + PL_VUSB_MSOS20_SET_SIZE);
        const uint8_t* ms_p = msos.payload.data() + PL_USB_URB_HEADER_SIZE;
        CHECK(pl_le16_read(ms_p + 8u) == PL_VUSB_MSOS20_SET_SIZE && std::memcmp(ms_p + 14u, "WINUSB", 6) == 0);

        auto c0 = send_vusb_frame(ctrl.get(), PL_FAMILY_CONTROL, PL_OP_CANCEL, req++, 0u, 0u, nullptr, 0u);
        CHECK(c0.resp.status == PL_CSTATUS_OK);
        auto sc = send_vusb_frame(ctrl.get(), PL_FAMILY_CONTROL, PL_OP_SESSION_CLOSE, req++, 0u, 0u, nullptr, 0u);
        CHECK(sc.resp.status == PL_CSTATUS_OK && ctrl->event_count == 0u);
        auto dr0 = send_vusb_frame(ctrl.get(), PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, req++, 0u, 0u, nullptr, 0u);
        CHECK(dr0.resp.status == PL_CSTATUS_OK && !vp->attached);
    }
}

void test_vhid_core_and_contract() {
    PlVHidCoreState st{};
    pl_vhid_core_init(&st, 301u);

    /* Verify synthetic identity & default 31-byte report descriptor */
    CHECK(st.vid == PL_VHID_VID_SYNTHETIC && st.pid == PL_VHID_PID_DEFAULT);
    CHECK(st.report_desc_len == 31u && st.report_desc[st.report_desc_len - 1u] == 0xC0u);

    uint8_t in_frame[512], out_frame[512];
    size_t in_len = 0u, out_len = 0u;
    PlContractHeader req{}, resp{};
    const uint8_t* rpay = nullptr;
    size_t rlen = 0u;

    /* 1. HELLO reports fidelity_level == 3 (V3 VHF, distinct from V4 UdeCx) with CANCEL/EVENTS/FAULT_INJECT */
    PlHelloPayload ch{1u, 1u, 0u, 0u, 4096u, 4u,
                      PL_CCAP_EXTENSIONS | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT};
    uint8_t hraw[PL_HELLO_PAYLOAD_SIZE];
    CHECK(pl_hello_encode(&ch, hraw, sizeof(hraw)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, hraw, sizeof(hraw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
    PlHelloPayload neg{};
    CHECK(pl_hello_decode(rpay, rlen, &neg) == PL_CSTATUS_OK && neg.fidelity_level == 3u);
    CHECK((neg.capability_mask & (PL_CCAP_EXTENSIONS | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT)) ==
          (PL_CCAP_EXTENSIONS | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT));

    /* 1b. PING round-trip */
    const uint8_t ping_msg[7] = {'p', 'l', '-', 'v', 'h', 'i', 'd'};
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_PING, 10u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, ping_msg, sizeof(ping_msg), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && rlen == sizeof(ping_msg) && std::memcmp(rpay, ping_msg, sizeof(ping_msg)) == 0);

    /* 2. Input report submission via PLK1 frame: undersized output buffer preserves queued report */
    const uint8_t input_msg[9] = {0x01u, 0xDEu, 0xADu, 0xBEu, 0xEFu, 0x01u, 0x02u, 0x03u, 0x04u};
    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_SUBMIT_INPUT, 2u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, input_msg, sizeof(input_msg), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_INPUT, 3u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    uint8_t tiny_hid[PL_CONTRACT_HEADER_SIZE + 2u] = {};
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, tiny_hid, sizeof(tiny_hid), &out_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
    CHECK(st.input_count == 1u);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && rlen == sizeof(input_msg) && std::memcmp(rpay, input_msg, sizeof(input_msg)) == 0);

    /* 3. Output report write & undersized READ_OUTPUT preserves queued report */
    const uint8_t output_msg[9] = {0x01u, 0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u};
    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_WRITE_OUTPUT, 4u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, output_msg, sizeof(output_msg), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_OUTPUT, 40u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, tiny_hid, sizeof(tiny_hid), &out_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
    CHECK(st.output_count == 1u);

    uint8_t out_rid = 0u;
    uint8_t out_read[16] = {};
    size_t out_read_len = 0u;
    CHECK(pl_vhid_core_read_output_report(&st, &out_rid, out_read, sizeof(out_read), &out_read_len) == PL_CSTATUS_OK);
    CHECK(out_rid == 0x01u && out_read_len == 8u && std::memcmp(out_read, output_msg + 1u, 8u) == 0);

    /* 4. Feature report Set/Get round-trip & missing report ID -> NOT_FOUND */
    const uint8_t feat_msg[5] = {0x02u, 0xAAu, 0xBBu, 0xCCu, 0xDDu};
    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_FEATURE, 5u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, feat_msg, sizeof(feat_msg), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

    uint8_t get_rid = 0x02u;
    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_FEATURE, 6u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, &get_rid, 1u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && rlen == sizeof(feat_msg) && std::memcmp(rpay, feat_msg, sizeof(feat_msg)) == 0);

    uint8_t missing_rid = 0x7Fu;
    CHECK(pl_vhid_core_get_feature_report(&st, missing_rid, out_read, sizeof(out_read), &out_read_len) == PL_CSTATUS_NOT_FOUND);

    /* 4b. METHOD_BUFFERED aliasing regression: in_frame == out_frame single shared buffer */
    {
        uint8_t shared[512];
        const uint8_t alias_input[9] = {0x01u, 0xAAu, 0x55u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u};
        pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_SUBMIT_INPUT, 61u, 1u, 301u);
        CHECK(pl_contract_encode_frame(&req, alias_input, sizeof(alias_input), shared, sizeof(shared), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vhid_core_handle_frame(&st, shared, in_len, shared, sizeof(shared), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(shared, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

        pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_INPUT, 62u, 1u, 301u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, shared, sizeof(shared), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vhid_core_handle_frame(&st, shared, in_len, shared, sizeof(shared), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(shared, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
        CHECK(resp.status == PL_CSTATUS_OK && rlen == sizeof(alias_input) && std::memcmp(rpay, alias_input, sizeof(alias_input)) == 0);
    }

    /* 5. Corrupted CRC rejected */
    in_frame[22] ^= 0x3Cu;
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_BAD_CHECKSUM);

    /* 5b. Last input report cache, personalities (VENDOR_8B, VENDOR_32B, GAMEPAD), events, cancel, fault inject, session close */
    uint8_t last_in[16] = {};
    size_t last_in_len = 0u;
    CHECK(pl_vhid_core_get_last_input_report(&st, 0x01u, last_in, sizeof(last_in), &last_in_len) == PL_CSTATUS_OK);
    CHECK(last_in_len == 8u);

    const uint8_t p_ids[3] = {
        PL_VHID_PERSONALITY_VENDOR_32B,
        PL_VHID_PERSONALITY_GAMEPAD,
        PL_VHID_PERSONALITY_VENDOR_8B
    };
    const uint16_t p_pids[3] = {
        PL_VHID_PID_VENDOR_32B,
        PL_VHID_PID_GAMEPAD,
        PL_VHID_PID_VENDOR_8B
    };
    const uint8_t p_rids[3] = {2u, 3u, 1u};
    const size_t p_desc_lens[3] = {31u, 41u, 31u};
    for (size_t idx = 0u; idx < 3u; ++idx) {
        pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_PERSONALITY, 70u + idx, 1u, 301u);
        CHECK(pl_contract_encode_frame(&req, &p_ids[idx], 1u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
        CHECK(resp.status == PL_CSTATUS_OK && rlen == 6u);
        CHECK(rpay[0] == p_ids[idx] && pl_le16_read(rpay + 3u) == p_pids[idx] && rpay[5] == p_rids[idx]);

        pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_PERSONALITY, 80u + idx, 1u, 301u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
        CHECK(resp.status == PL_CSTATUS_OK && rlen == 6u && pl_le16_read(rpay + 3u) == p_pids[idx]);

        pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, 90u + idx, 1u, 301u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
        CHECK(resp.status == PL_CSTATUS_OK && rlen == p_desc_lens[idx] && rpay[rlen - 1u] == 0xC0u);
    }

    /* Event ring: push -> undersized pop preserves event -> full pop validates PL_CFLAG_EVENT */
    const uint8_t ev_bytes[5] = {0x01u, 0xCAu, 0xFEu, 0xBAu, 0xBEu};
    CHECK(pl_vhid_core_push_event(&st, PL_VHID_FAMILY_ID, PL_VHID_OP_WRITE_OUTPUT, ev_bytes, sizeof(ev_bytes)) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_pop_event_frame(&st, 1u, 100u, tiny_hid, sizeof(tiny_hid), &out_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
    CHECK(st.event_count == 1u);
    CHECK(pl_vhid_core_pop_event_frame(&st, 1u, 100u, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK);
    CHECK((resp.flags & PL_CFLAG_EVENT) != 0u && resp.op_code == PL_VHID_OP_WRITE_OUTPUT &&
          rlen == sizeof(ev_bytes) && std::memcmp(rpay, ev_bytes, sizeof(ev_bytes)) == 0);

    /* PL_OP_CANCEL, PL_OP_FAULT_INJECT one-shot error, PL_OP_SESSION_CLOSE */
    PlCancelPayload cp{100u};
    uint8_t cp_raw[PL_CANCEL_PAYLOAD_SIZE];
    CHECK(pl_cancel_encode(&cp, cp_raw, sizeof(cp_raw)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_CANCEL, 101u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, cp_raw, sizeof(cp_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

    PlFaultInjectPayload fi{1u, 1000000u, 0u, 0u, 1u, 1u};
    uint8_t fi_raw[PL_FAULT_INJECT_SIZE];
    CHECK(pl_fault_inject_encode(&fi, fi_raw, sizeof(fi_raw)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, 102u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, fi_raw, sizeof(fi_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, 103u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_IO_ERROR);

    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &rpay, &rlen) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);

    CHECK(pl_vhid_core_push_event(&st, PL_VHID_FAMILY_ID, PL_VHID_OP_WRITE_OUTPUT, ev_bytes, sizeof(ev_bytes)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_SESSION_CLOSE, 104u, 1u, 301u);
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);
    CHECK(st.event_count == 0u && st.input_count == 0u && st.output_count == 0u);

    /* 6. Surprise removal increments generation & rejects stale-gen frames */
    pl_vhid_core_surprise_remove(&st);
    CHECK(st.generation == 2u && st.surprise_removed);
    CHECK(pl_vhid_core_submit_input_report(&st, 1u, out_read, 4u) == PL_CSTATUS_DEVICE_REMOVED);

    pl_contract_header_init(&req, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, 7u, 1u, 301u);
    req.device_generation = 1u; /* Stale */
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vhid_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_DEVICE_REMOVED);
}

void test_vusb_loopback_sustained_past_ring_size() {
    auto ctrl = std::make_unique<PlVUsbControllerState>();
    pl_vusb_controller_init(ctrl.get(), 3u);
    uint64_t req = 1u;
    auto a = attach_personality(ctrl.get(), req++, 601u, PL_VUSB_PERSONALITY_VENDOR_BULK,
                                PL_VUSB_ATTACH_FLAG_LOOPBACK);
    CHECK(a.transport_status == PL_CSTATUS_OK && a.resp.status == PL_CSTATUS_OK);
    uint32_t gen = a.resp.device_generation;

    /* Loop back 4x PL_VUSB_RING_BYTES (32 KiB) in 4096-byte transfers, reading each back before sending the next. */
    constexpr size_t kChunk = 4096u;
    constexpr size_t kRounds = 8u;
    for (size_t r = 0u; r < kRounds; ++r) {
        std::vector<uint8_t> tx(kChunk);
        for (size_t i = 0u; i < kChunk; ++i) {
            tx[i] = static_cast<uint8_t>((r * 37u + i * 13u + 0xA5u) & 0xFFu);
        }
        auto w = submit_data_urb(ctrl.get(), req++, 601u, gen, 0x01u, PL_USB_XFER_BULK,
                                 static_cast<uint32_t>(kChunk), tx.data(), tx.size());
        CHECK(w.transport_status == PL_CSTATUS_OK && w.resp.status == PL_CSTATUS_OK);
        if (w.resp.status != PL_CSTATUS_OK) {
            break;
        }
        PlUsbUrbHeader wurb{};
        CHECK(pl_usb_urb_header_decode(w.payload.data(), w.payload.size(), &wurb) == PL_CSTATUS_OK);
        CHECK(wurb.actual_length == kChunk);

        auto rd = submit_data_urb(ctrl.get(), req++, 601u, gen, 0x81u, PL_USB_XFER_BULK,
                                  static_cast<uint32_t>(kChunk));
        CHECK(rd.transport_status == PL_CSTATUS_OK && rd.resp.status == PL_CSTATUS_OK);
        CHECK(rd.payload.size() == PL_USB_URB_HEADER_SIZE + kChunk);
        if (rd.payload.size() == PL_USB_URB_HEADER_SIZE + kChunk) {
            CHECK(std::memcmp(rd.payload.data() + PL_USB_URB_HEADER_SIZE, tx.data(), kChunk) == 0);
        }
    }
}

} // namespace

int main() {
    test_vusb_hello_and_personalities();
    test_vusb_printer_ops_bulk_stall_faults_and_detach();
    test_vusb_loopback_sustained_past_ring_size();
    test_vhid_core_and_contract();
    if (g_fail > 0) {
        std::cerr << "Virtualization USB/HID driver-core tests FAILED (" << g_fail << ")\n";
        return 1;
    }
    std::cout << "Virtualization USB/HID driver-core unit tests PASSED (in-process UdeCx USB + VHF HID cores).\n";
    return 0;
}
