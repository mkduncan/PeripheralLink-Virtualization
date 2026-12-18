#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pl_contract/pl_contract_wire.h"
#include "pl_vserial.h"
#include "pl_vnet.h"
#include "pl_vusb.h"
#include "pl_vhid.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static PlVSerialCoreState ser;
    static PlVNetCoreState net;
    static PlVNetDatapath net_dp;
    static PlVHidCoreState hid;
    static PlVUsbControllerState usb;
    static uint8_t out_buf[4096];
    static uint8_t shared_buf[4096];
    uint8_t tiny_out[PL_CONTRACT_HEADER_SIZE + 2u];
    size_t written = 0u;
    size_t pos = 0u;

    pl_vserial_core_init(&ser, 101u);
    pl_vnet_core_init(&net, 201u, 0x01u);
    pl_vnet_core_attach_datapath(&net, &net_dp);
    pl_vhid_core_init(&hid, 301u);
    pl_vusb_controller_init(&usb, 401u);

    /* 1. Direct single-frame dispatch across all 4 C11 driver cores */
    (void)pl_vserial_core_handle_frame(&ser, data, size, out_buf, sizeof(out_buf), &written);
    (void)pl_vnet_core_handle_frame(&net, data, size, out_buf, sizeof(out_buf), &written);
    (void)pl_vhid_core_handle_frame(&hid, data, size, out_buf, sizeof(out_buf), &written);
    (void)pl_vusb_controller_handle_frame(&usb, data, size, out_buf, sizeof(out_buf), &written);

    /* 2. METHOD_BUFFERED in-place aliasing & undersized output buffer paths */
    if (size <= sizeof(shared_buf)) {
        memcpy(shared_buf, data, size);
        (void)pl_vserial_core_handle_frame(&ser, shared_buf, size, shared_buf, sizeof(shared_buf), &written);
    }
    (void)pl_vserial_core_handle_frame(&ser, data, size, tiny_out, sizeof(tiny_out), &written);
    (void)pl_vhid_core_handle_frame(&hid, data, size, tiny_out, sizeof(tiny_out), &written);

    /* 3. Multi-frame sequence exercising stateful attach/URB/HID/serial ring transitions */
    while (pos + 2u < size && pos < 2048u) {
        size_t chunk_len = ((size_t)data[pos] | ((size_t)data[pos + 1u] << 8)) & 0x1FFu;
        pos += 2u;
        if (chunk_len > size - pos) {
            chunk_len = size - pos;
        }
        if (chunk_len == 0u) {
            break;
        }
        (void)pl_vserial_core_handle_frame(&ser, data + pos, chunk_len, out_buf, sizeof(out_buf), &written);
        (void)pl_vnet_core_handle_frame(&net, data + pos, chunk_len, out_buf, sizeof(out_buf), &written);
        (void)pl_vhid_core_handle_frame(&hid, data + pos, chunk_len, out_buf, sizeof(out_buf), &written);
        (void)pl_vusb_controller_handle_frame(&usb, data + pos, chunk_len, out_buf, sizeof(out_buf), &written);
        pos += chunk_len;
    }

    /* 4. Direct attach payload & descriptor validators */
    PlVUsbAttachPayload ap;
    if (pl_vusb_attach_payload_decode(data, size, &ap) == PL_CSTATUS_OK) {
        uint8_t enc[PL_VUSB_ATTACH_PAYLOAD_SIZE];
        (void)pl_vusb_attach_payload_encode(&ap, enc, sizeof(enc));
    }
    if (size >= 18u) {
        (void)pl_vusb_validate_descriptors(data, 18u, data + 18u, size - 18u);
    }

    /* 5. Direct pl_vhid & pl_vserial event push/pop, personality & last-input paths */
    if (size > 0u) {
        uint8_t out_tmp[128];
        size_t out_tmp_len = 0u;
        size_t ev_len = (size > 65u) ? 65u : size;
        size_t sev_len = (size > PL_VSERIAL_MAX_EVENT_PAYLOAD) ? PL_VSERIAL_MAX_EVENT_PAYLOAD : size;
        (void)pl_vhid_core_push_event(&hid, PL_VHID_FAMILY_ID, PL_VHID_OP_WRITE_OUTPUT, data, ev_len);
        (void)pl_vhid_core_pop_event_frame(&hid, 1u, 1u, out_buf, sizeof(out_buf), &written);
        (void)pl_vhid_core_set_personality(&hid, (PlVHidPersonality)(data[0] % 4u));
        (void)pl_vhid_core_get_last_input_report(&hid, data[0], out_tmp, sizeof(out_tmp), &out_tmp_len);
        pl_vhid_core_session_cleanup(&hid, 1u);

        (void)pl_vserial_core_push_event(&ser, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, data, sev_len);
        (void)pl_vserial_core_pop_event_frame(&ser, 1u, 1u, out_buf, sizeof(out_buf), &written);
        pl_vserial_core_inject_errors(&ser, data[0]);
        (void)pl_vserial_core_app_write_immediate(&ser, data[0]);
        pl_vserial_core_session_cleanup(&ser, 1u);

        if (size <= PL_VNET_MAX_FRAME_BYTES) {
            (void)pl_vnet_core_enqueue_tx(&net, data, size);
        }
        (void)pl_vnet_core_pop_event_frame(&net, 1u, 1u, out_buf, sizeof(out_buf), &written);
        (void)pl_vnet_core_dequeue_rx(&net, out_buf, sizeof(out_buf), &out_tmp_len);
        pl_vnet_core_session_cleanup(&net, 1u);
    }

    return 0;
}
