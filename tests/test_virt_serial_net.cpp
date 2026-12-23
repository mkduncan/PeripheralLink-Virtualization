#include <cstring>
#include <iostream>
#include <vector>

#include "pl_contract/pl_contract_wire.h"
#include "pl_vserial.h"
#include "pl_vnet.h"

namespace {

int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #c "\n"; ++g_fail; } } while (0)

void test_windows_vserial_driver_core() {
    PlVSerialCoreState st;
    pl_vserial_core_init(&st, 101u);

    /* 0. Control HELLO & PING handshake + aliased METHOD_BUFFERED buffer */
    {
        PlContractHeader hreq;
        PlContractHeader hresp;
        PlHelloPayload ch{1u, 1u, 0u, 0u, 65536u, 3u, PL_CCAP_SERIAL | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
        uint8_t hraw[PL_HELLO_PAYLOAD_SIZE];
        CHECK(pl_hello_encode(&ch, hraw, sizeof(hraw)) == PL_CSTATUS_OK);
        pl_contract_header_init(&hreq, PL_FAMILY_CONTROL, PL_OP_HELLO, 901u, 1u, 101u);
        uint8_t hbuf[256];
        size_t h_in_len = 0u, h_out_len = 0u;
        CHECK(pl_contract_encode_frame(&hreq, hraw, sizeof(hraw), hbuf, sizeof(hbuf), &h_in_len) == PL_CSTATUS_OK);
        CHECK(pl_vserial_core_handle_frame(&st, hbuf, h_in_len, hbuf, sizeof(hbuf), &h_out_len) == PL_CSTATUS_OK);
        const uint8_t* hpay = nullptr;
        size_t hpay_len = 0u;
        CHECK(pl_contract_validate_frame(hbuf, h_out_len, &hresp, &hpay, &hpay_len) == PL_CSTATUS_OK);
        PlHelloPayload neg{};
        CHECK(hresp.status == PL_CSTATUS_OK && pl_hello_decode(hpay, hpay_len, &neg) == PL_CSTATUS_OK);
        CHECK(neg.fidelity_level == 3u && (neg.capability_mask & PL_CCAP_SERIAL) != 0u);
        CHECK((neg.capability_mask & PL_CCAP_FAULT_INJECT) != 0u);
        CHECK((neg.capability_mask & (PL_CCAP_CANCEL | PL_CCAP_EVENTS)) == (PL_CCAP_CANCEL | PL_CCAP_EVENTS));

        const uint8_t ping_msg[] = "pl-vserial";
        pl_contract_header_init(&hreq, PL_FAMILY_CONTROL, PL_OP_PING, 902u, 1u, 101u);
        CHECK(pl_contract_encode_frame(&hreq, ping_msg, 10u, hbuf, sizeof(hbuf), &h_in_len) == PL_CSTATUS_OK);
        CHECK(pl_vserial_core_handle_frame(&st, hbuf, h_in_len, hbuf, sizeof(hbuf), &h_out_len) == PL_CSTATUS_OK);
        const uint8_t* ppay = nullptr;
        size_t ppay_len = 0u;
        CHECK(pl_contract_validate_frame(hbuf, h_out_len, &hresp, &ppay, &ppay_len) == PL_CSTATUS_OK);
        CHECK(hresp.status == PL_CSTATUS_OK && ppay_len == 10u && std::memcmp(ppay, ping_msg, 10u) == 0);
    }

    /* 1. Configure 19200 8N1 RTS/CTS via canonical PLK1 frame */
    PlSerialLineCoding lc{19200u, 8u, 0u, 0u, 1u, 0u, 0u};
    uint8_t lc_raw[PL_SERIAL_LINE_CODING_SIZE];
    CHECK(pl_serial_line_coding_encode(&lc, lc_raw, sizeof(lc_raw)) == PL_CSTATUS_OK);

    PlContractHeader req;
    pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_LINE_CODING, 1u, 1u, 101u);
    uint8_t in_frame[256], out_frame[256];
    size_t in_len = 0, out_len = 0;
    CHECK(pl_contract_encode_frame(&req, lc_raw, sizeof(lc_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);

    PlContractHeader resp;
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK);
    CHECK(st.line_coding.baud_rate == 19200u && st.line_coding.flow_control == 1u);

    /* 2. App writes bytes -> undersized output buffer MUST return BUFFER_TOO_SMALL without losing bytes */
    const uint8_t msg[] = "@ID?\r\n";
    PlContractStatus wst = PL_CSTATUS_OK;
    CHECK(pl_vserial_core_app_write(&st, msg, 6u, &wst) == 6u && wst == PL_CSTATUS_OK);

    pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, 2u, 1u, 101u);
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    uint8_t tiny_out[PL_CONTRACT_HEADER_SIZE + 2u] = {};
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, tiny_out, sizeof(tiny_out), &out_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
    CHECK(st.tx_count == 6u);

    /* Retry with sufficient output buffer drains all 6 bytes intact */
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    const uint8_t* tx_payload = nullptr;
    size_t tx_len = 0;
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &tx_payload, &tx_len) == PL_CSTATUS_OK);
    CHECK(tx_len == 6u && std::memcmp(tx_payload, msg, 6u) == 0);

    /* 3. Simulator injects RX reply -> app reads cleanly */
    const uint8_t reply[] = "PL-REF-LP1\r\n";
    pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_RX_DATA, 3u, 1u, 101u);
    CHECK(pl_contract_encode_frame(&req, reply, 12u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);

    uint8_t app_rx[32] = {};
    PlContractStatus rst = PL_CSTATUS_OK;
    CHECK(pl_vserial_core_app_read(&st, app_rx, sizeof(app_rx), &rst) == 12u && rst == PL_CSTATUS_OK);
    CHECK(std::memcmp(app_rx, reply, 12u) == 0);

    /* 4. Floating CTS with RTS/CTS enabled blocks writes cleanly (PL_CSTATUS_BUSY) */
    PlSerialModemLines ml{PL_MODEM_DTR | PL_MODEM_RTS, 0u}; /* CTS cleared! */
    uint8_t ml_raw[PL_SERIAL_MODEM_SIZE];
    CHECK(pl_serial_modem_encode(&ml, ml_raw, sizeof(ml_raw)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_MODEM_LINES, 4u, 1u, 101u);
    CHECK(pl_contract_encode_frame(&req, ml_raw, sizeof(ml_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_app_write(&st, msg, 6u, &wst) == 0u && wst == PL_CSTATUS_BUSY);

    /* 5. Corrupted frame rejected with PL_CSTATUS_BAD_CHECKSUM */
    in_frame[20] ^= 0x55u;
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_BAD_CHECKSUM);

    /* 6. METHOD_BUFFERED aliasing (in_frame == out_frame) & PL_OP_DEVICE_REMOVE updates resp.device_generation */
    uint8_t shared_buf[256];
    pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_GET_LINE_CODING, 5u, 1u, 101u);
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, shared_buf, sizeof(shared_buf), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_handle_frame(&st, shared_buf, in_len, shared_buf, sizeof(shared_buf), &out_len) == PL_CSTATUS_OK);
    const uint8_t* lc_pay = nullptr;
    size_t lc_pay_len = 0u;
    CHECK(pl_contract_validate_frame(shared_buf, out_len, &resp, &lc_pay, &lc_pay_len) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && lc_pay_len == PL_SERIAL_LINE_CODING_SIZE);
    PlSerialLineCoding lc_out{};
    CHECK(pl_serial_line_coding_decode(lc_pay, lc_pay_len, &lc_out) == PL_CSTATUS_OK && lc_out.baud_rate == 19200u);

    st.has_pending_read = true;
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, 6u, 1u, 101u);
    req.device_generation = 1u;
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, shared_buf, sizeof(shared_buf), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_handle_frame(&st, shared_buf, in_len, shared_buf, sizeof(shared_buf), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(shared_buf, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && st.generation == 2u && resp.device_generation == 2u && st.cancelled_count == 1u);
    CHECK(pl_vserial_core_app_read(&st, app_rx, sizeof(app_rx), &rst) == 0u && rst == PL_CSTATUS_DEVICE_REMOVED);

    pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_GET_LINE_CODING, 7u, 1u, 101u);
    req.device_generation = 1u; /* Stale generation! */
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vserial_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_DEVICE_REMOVED);

    /* 7. Events ring, INJECT_ERROR, FAULT_INJECT, IMMEDIATE_CHAR, handflow & session cleanup */
    {
        PlVSerialCoreState st2;
        pl_vserial_core_init(&st2, 102u);
        st2.wait_mask = PL_SERIAL_EV_RXCHAR | PL_SERIAL_EV_CTS | PL_SERIAL_EV_ERR | PL_SERIAL_EV_BREAK | PL_SERIAL_EV_TXEMPTY;
        st2.event_history_mask = 0u;

        /* Push & pop event frame */
        uint8_t ev_pay[4] = {1u, 2u, 3u, 4u};
        CHECK(pl_vserial_core_push_event(&st2, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, ev_pay, 4u) == PL_CSTATUS_OK);
        size_t ev_len = 0u;
        CHECK(pl_vserial_core_pop_event_frame(&st2, 7u, 42u, tiny_out, sizeof(tiny_out), &ev_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
        CHECK(st2.event_count == 1u);
        CHECK(pl_vserial_core_pop_event_frame(&st2, 7u, 42u, out_frame, sizeof(out_frame), &ev_len) == PL_CSTATUS_OK);
        const uint8_t* epay = nullptr;
        size_t epay_len = 0u;
        CHECK(pl_contract_validate_frame(out_frame, ev_len, &resp, &epay, &epay_len) == PL_CSTATUS_OK);
        CHECK((resp.flags & PL_CFLAG_EVENT) != 0u && epay_len == 4u && std::memcmp(epay, ev_pay, 4u) == 0);
        CHECK(st2.event_count == 0u);

        /* INJECT_ERROR sets error_mask, stats & EV_ERR | EV_BREAK */
        uint8_t err_raw[4];
        pl_le32_write(err_raw, PL_SERERR_FRAMING | PL_SERERR_BREAK);
        pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_INJECT_ERROR, 8u, 7u, 102u);
        CHECK(pl_contract_encode_frame(&req, err_raw, 4u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vserial_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(st2.frame_errors == 1u && (st2.modem.error_mask & PL_SERERR_FRAMING) != 0u);
        CHECK((st2.event_history_mask & (PL_SERIAL_EV_ERR | PL_SERIAL_EV_BREAK)) == (PL_SERIAL_EV_ERR | PL_SERIAL_EV_BREAK));

        /* FAULT_INJECT one-shot IO error */
        PlFaultInjectPayload fi{1u, 1000000u, 0u, 0u, 0u, 1u};
        uint8_t fi_raw[PL_FAULT_INJECT_SIZE];
        CHECK(pl_fault_inject_encode(&fi, fi_raw, sizeof(fi_raw)) == PL_CSTATUS_OK);
        pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, 9u, 7u, 102u);
        CHECK(pl_contract_encode_frame(&req, fi_raw, sizeof(fi_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vserial_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_GET_MODEM_LINES, 10u, 7u, 102u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vserial_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_IO_ERROR);
        CHECK(!st2.inject_next_io_error);

        /* IMMEDIATE_CHAR jumps ahead of queued TX */
        const uint8_t bc[] = "BC";
        CHECK(pl_vserial_core_app_write(&st2, bc, 2u, &wst) == 2u);
        CHECK(pl_vserial_core_app_write_immediate(&st2, 'A') == PL_CSTATUS_OK);
        pl_contract_header_init(&req, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, 11u, 7u, 102u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vserial_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &epay, &epay_len) == PL_CSTATUS_OK);
        CHECK(epay_len == 3u && std::memcmp(epay, "ABC", 3u) == 0);
        CHECK((st2.event_history_mask & PL_SERIAL_EV_TXEMPTY) != 0u);

        /* XOFF pause & DSR handshake block TX */
        st2.tx_paused_xoff = true;
        CHECK(pl_vserial_core_is_tx_blocked(&st2));
        st2.tx_paused_xoff = false;
        pl_vserial_core_apply_handflow(&st2, PL_SERIAL_DSR_HANDSHAKE | PL_SERIAL_DTR_CONTROL, PL_SERIAL_RTS_CONTROL, 256, 256);
        st2.modem.lines_mask &= ~PL_MODEM_DSR;
        CHECK(pl_vserial_core_is_tx_blocked(&st2));
        st2.modem.lines_mask |= PL_MODEM_DSR;
        CHECK(!pl_vserial_core_is_tx_blocked(&st2));

        /* Session cleanup clears matching session's event queue & faults, ignores unrelated session */
        st2.active_session_id = 7u;
        st2.inject_next_io_error = true;
        CHECK(pl_vserial_core_push_event(&st2, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, ev_pay, 4u) == PL_CSTATUS_OK);
        pl_vserial_core_session_cleanup(&st2, 99u);
        CHECK(st2.event_count == 1u && st2.inject_next_io_error);
        pl_vserial_core_session_cleanup(&st2, 7u);
        CHECK(st2.event_count == 0u && !st2.inject_next_io_error && st2.active_session_id == 0u);
    }
}

void test_windows_vnet_driver_core() {
    PlVNetCoreState st;
    pl_vnet_core_init(&st, 201u, 0x01u);
    /* Verify Locally Administered Unicast MAC (U/L=1, I/G=0) & override validation */
    CHECK((st.mac_addr[0] & 0x03u) == 0x02u);
    {
        const uint8_t ok_mac_1[6] = {0x02u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0x01u};
        const uint8_t ok_mac_2[6] = {0x02u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0x02u};
        const uint8_t bad_mc[6]   = {0x03u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0x01u};
        const uint8_t bad_glob[6] = {0x00u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0x01u};
        const uint8_t bad_bc[6]   = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
        const uint8_t bad_zero[6] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        const uint8_t bad_null[6] = {0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        CHECK(pl_vnet_mac_is_valid_local_unicast(ok_mac_1));
        CHECK(pl_vnet_mac_is_valid_local_unicast(ok_mac_2));
        CHECK(!pl_vnet_mac_is_valid_local_unicast(bad_mc));
        CHECK(!pl_vnet_mac_is_valid_local_unicast(bad_glob));
        CHECK(!pl_vnet_mac_is_valid_local_unicast(bad_bc));
        CHECK(!pl_vnet_mac_is_valid_local_unicast(bad_zero));
        CHECK(!pl_vnet_mac_is_valid_local_unicast(bad_null));
        CHECK(!pl_vnet_mac_is_valid_local_unicast(nullptr));
    }
    /* Verify 256-slot ring capacity queues 256 TX frames without dropping */
    CHECK(PL_VNET_RING_SLOTS == 256u);
    {
        static PlVNetDatapath ring_dp;
        PlVNetCoreState rst;
        pl_vnet_core_init(&rst, 299u, 0x09u);
        pl_vnet_core_attach_datapath(&rst, &ring_dp);
        uint8_t dummy_eth[60] = {};
        for (size_t i = 0; i < PL_VNET_RING_SLOTS; ++i) {
            CHECK(pl_vnet_core_enqueue_tx(&rst, dummy_eth, sizeof(dummy_eth)) == PL_CSTATUS_OK);
        }
        CHECK(ring_dp.tx_count == PL_VNET_RING_SLOTS && rst.tx_dropped_full == 0u);
    }

    uint8_t in_frame[256], out_frame[256];
    size_t in_len = 0, out_len = 0;

    /* Set impairment via canonical contract */
    PlNetImpairmentPayload imp{25000u, 1000u, 500u, 10000u, 2000u, 100000u};
    uint8_t imp_raw[PL_NET_IMPAIRMENT_SIZE];
    CHECK(pl_net_impairment_encode(&imp, imp_raw, sizeof(imp_raw)) == PL_CSTATUS_OK);
    PlContractHeader req;
    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_SET_IMPAIRMENT, 10u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, imp_raw, sizeof(imp_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(st.impairment.delay_us == 10000u && st.impairment.loss_ppm == 25000u);

    /* Link up accepts TX frame; link down drops frame cleanly */
    uint8_t eth_pkt[64] = {};
    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, 11u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, eth_pkt, sizeof(eth_pkt), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(st.tx_frames == 1u);

    uint8_t link_down[8] = {0, 0, 0, 0, 0xDC, 0x05, 0, 0}; /* link=0, mtu=1500 */
    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, 12u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, link_down, sizeof(link_down), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(!st.link_up);

    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, 13u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, eth_pkt, sizeof(eth_pkt), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    PlContractHeader resp;
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_DISCONNECTED && st.dropped_frames == 1u);

    /* Control ops: HELLO negotiation advertises NETWORK, FAULT_INJECT, CANCEL & EVENTS */
    PlHelloPayload ch{1u, 1u, 0u, 0u, 65536u, 3u, PL_CCAP_NETWORK | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
    uint8_t hraw[PL_HELLO_PAYLOAD_SIZE];
    CHECK(pl_hello_encode(&ch, hraw, sizeof(hraw)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_HELLO, 14u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, hraw, sizeof(hraw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    const uint8_t* hpay = nullptr;
    size_t hpay_len = 0u;
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &hpay, &hpay_len) == PL_CSTATUS_OK);
    PlHelloPayload neg{};
    CHECK(resp.status == PL_CSTATUS_OK && pl_hello_decode(hpay, hpay_len, &neg) == PL_CSTATUS_OK);
    CHECK(neg.fidelity_level == 3u && (neg.capability_mask & PL_CCAP_NETWORK) != 0u);
    CHECK((neg.capability_mask & (PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS)) ==
          (PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS));

    PlCancelPayload cp{11u};
    uint8_t craw[PL_CANCEL_PAYLOAD_SIZE];
    CHECK(pl_cancel_encode(&cp, craw, sizeof(craw)) == PL_CSTATUS_OK);
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_CANCEL, 15u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, craw, sizeof(craw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && st.cancelled_requests == 1u);

    /* SET_LINK_STATE stores speed_mbps (12-byte payload) and rejects out-of-range MTU (< 68 or > 9000) */
    uint8_t link_up_speed[12] = {};
    link_up_speed[0] = 1u;
    pl_le32_write(link_up_speed + 4u, 9000u);
    pl_le32_write(link_up_speed + 8u, 2500u);
    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, 16u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, link_up_speed, sizeof(link_up_speed), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && st.link_up && st.mtu == 9000u && st.speed_mbps == 2500u);

    uint8_t bad_mtu_low[12] = {};
    bad_mtu_low[0] = 0u;
    pl_le32_write(bad_mtu_low + 4u, 67u);
    pl_le32_write(bad_mtu_low + 8u, 100u);
    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, 17u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, bad_mtu_low, sizeof(bad_mtu_low), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_INVALID_ARG && st.link_up && st.mtu == 9000u && st.speed_mbps == 2500u);

    uint8_t bad_mtu_high[12] = {};
    bad_mtu_high[0] = 0u;
    pl_le32_write(bad_mtu_high + 4u, 9001u);
    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, 18u, 1u, 201u);
    CHECK(pl_contract_encode_frame(&req, bad_mtu_high, sizeof(bad_mtu_high), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_INVALID_ARG && st.link_up && st.mtu == 9000u && st.speed_mbps == 2500u);

    /* DEVICE_REMOVE increments generation & stale-generation requests fail cleanly */
    pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, 19u, 1u, 201u);
    req.device_generation = 1u;
    CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
    CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK);
    CHECK(resp.status == PL_CSTATUS_OK && st.generation == 2u && resp.device_generation == 2u && !st.link_up);

    pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, 20u, 1u, 201u);
    req.device_generation = 1u; /* Stale */
    CHECK(pl_contract_encode_frame(&req, eth_pkt, sizeof(eth_pkt), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
    CHECK(pl_vnet_core_handle_frame(&st, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_DEVICE_REMOVED);

    /* Attached datapath: TX enqueue/event/broker pop, RX enqueue/dequeue, PING, FAULT_INJECT, session cleanup */
    {
        static PlVNetDatapath dp;
        PlVNetCoreState st2;
        pl_vnet_core_init(&st2, 202u, 0x02u);
        pl_vnet_core_attach_datapath(&st2, &dp);

        /* PING echo with aliased METHOD_BUFFERED buffer */
        uint8_t shared[256] = {};
        const uint8_t pmsg[] = "pl-vnet-ping";
        pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_PING, 100u, 9u, 202u);
        CHECK(pl_contract_encode_frame(&req, pmsg, 12u, shared, sizeof(shared), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vnet_core_handle_frame(&st2, shared, in_len, shared, sizeof(shared), &out_len) == PL_CSTATUS_OK);
        const uint8_t* pp = nullptr;
        size_t ppl = 0u;
        CHECK(pl_contract_validate_frame(shared, out_len, &resp, &pp, &ppl) == PL_CSTATUS_OK);
        CHECK(resp.status == PL_CSTATUS_OK && ppl == 12u && std::memcmp(pp, pmsg, 12u) == 0);

        /* Enqueue TX frame from guest -> emits event -> undersized broker pop preserves frame -> full pop matches */
        uint8_t tx_frame[60] = {};
        for (size_t i = 0; i < sizeof(tx_frame); ++i) tx_frame[i] = static_cast<uint8_t>(i ^ 0xA5u);
        CHECK(pl_vnet_core_enqueue_tx(&st2, tx_frame, sizeof(tx_frame)) == PL_CSTATUS_OK);
        CHECK(dp.tx_count == 1u && dp.event_count == 1u);

        uint8_t tiny[PL_CONTRACT_HEADER_SIZE + 2u] = {};
        CHECK(pl_vnet_core_pop_event_frame(&st2, 9u, 101u, tiny, sizeof(tiny), &out_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
        CHECK(dp.event_count == 1u);
        CHECK(pl_vnet_core_pop_event_frame(&st2, 9u, 101u, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &pp, &ppl) == PL_CSTATUS_OK);
        CHECK((resp.flags & PL_CFLAG_EVENT) != 0u && resp.op_code == PL_NET_OP_FRAME_TX && ppl == 4u && pl_le32_read(pp) == 60u);

        pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, 102u, 9u, 202u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vnet_core_handle_frame(&st2, in_frame, in_len, tiny, sizeof(tiny), &out_len) == PL_CSTATUS_BUFFER_TOO_SMALL);
        CHECK(dp.tx_count == 1u);
        CHECK(pl_vnet_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, &pp, &ppl) == PL_CSTATUS_OK);
        CHECK(resp.status == PL_CSTATUS_OK && ppl == sizeof(tx_frame) && std::memcmp(pp, tx_frame, sizeof(tx_frame)) == 0);
        CHECK(dp.tx_count == 0u);

        /* Broker RX injection (aliased buffer) -> guest dequeue matches byte-for-byte */
        uint8_t rx_frame[64] = {};
        for (size_t i = 0; i < sizeof(rx_frame); ++i) rx_frame[i] = static_cast<uint8_t>((i * 3u) ^ 0x5Au);
        pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_RX, 103u, 9u, 202u);
        CHECK(pl_contract_encode_frame(&req, rx_frame, sizeof(rx_frame), shared, sizeof(shared), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vnet_core_handle_frame(&st2, shared, in_len, shared, sizeof(shared), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(shared, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_OK);
        CHECK(dp.rx_count == 1u);
        uint8_t rx_out[64] = {};
        size_t rx_out_len = 0u;
        CHECK(pl_vnet_core_dequeue_rx(&st2, rx_out, sizeof(rx_out), &rx_out_len) == PL_CSTATUS_OK);
        CHECK(rx_out_len == sizeof(rx_frame) && std::memcmp(rx_out, rx_frame, sizeof(rx_frame)) == 0);
        CHECK(dp.rx_count == 0u && st2.rx_delivered == 1u);

        /* FAULT_INJECT one-shot IO error + 0-byte CANCEL + SESSION_CLOSE cleanup */
        PlFaultInjectPayload fi{1u, 1000000u, 0u, 0u, 0u, 1u};
        uint8_t fi_raw[PL_FAULT_INJECT_SIZE];
        CHECK(pl_fault_inject_encode(&fi, fi_raw, sizeof(fi_raw)) == PL_CSTATUS_OK);
        pl_contract_header_init(&req, PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, 104u, 9u, 202u);
        CHECK(pl_contract_encode_frame(&req, fi_raw, sizeof(fi_raw), in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vnet_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        pl_contract_header_init(&req, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, 105u, 9u, 202u);
        CHECK(pl_contract_encode_frame(&req, nullptr, 0u, in_frame, sizeof(in_frame), &in_len) == PL_CSTATUS_OK);
        CHECK(pl_vnet_core_handle_frame(&st2, in_frame, in_len, out_frame, sizeof(out_frame), &out_len) == PL_CSTATUS_OK);
        CHECK(pl_contract_validate_frame(out_frame, out_len, &resp, nullptr, nullptr) == PL_CSTATUS_OK && resp.status == PL_CSTATUS_IO_ERROR);

        CHECK(pl_vnet_core_enqueue_tx(&st2, tx_frame, sizeof(tx_frame)) == PL_CSTATUS_OK);
        pl_vnet_core_session_cleanup(&st2, 999u);
        CHECK(dp.tx_count == 1u && dp.event_count == 1u);
        pl_vnet_core_session_cleanup(&st2, 9u);
        CHECK(dp.tx_count == 0u && dp.event_count == 0u && st2.active_session_id == 0u);
    }
}

} // namespace

int main() {
    test_windows_vserial_driver_core();
    test_windows_vnet_driver_core();
    if (g_fail > 0) {
        std::cerr << "Virtualization serial/net driver-core tests FAILED (" << g_fail << ")\n";
        return 1;
    }
    std::cout << "Virtualization serial/net driver-core unit tests PASSED (in-process UMDF2 Serial + NetAdapterCx NIC cores).\n";
    return 0;
}
