/*
 * PeripheralLink Virtual USB Host Controller Driver Core + KMDF/UdeCx Entry Points.
 *
 * The core state machine (`pl_vusb_*`) is unit-tested and fuzzed in user mode;
 * the KMDF + UdeCx WDK path (`PL_BUILD_WDK_KMDF`) compiles at /W4 /WX and links
 * unsigned (`pl_vusb.sys`) in CI against NuGet WDK (never loaded; broker URB
 * forwarding and VM runtime verification pending).
 *
 * Test USB identity policy: pid.codes VID 0x1209, PIDs 0x0001..0x000F
 * (for private testing only; not unique; must not be redistributed on physical hardware).
 */

#include "pl_vusb.h"
#include <string.h>

/* Default synthetic IEEE 1284 Device ID for PL-REF-LP1 (USB Printer Class 0x07/0x01/0x02) */
static const char kDefaultIeee1284Id[] =
    "MFG:PeripheralLink;MDL:PL-REF-LP1;CMD:PLDL;CLS:PRINTER;"
    "DES:PeripheralLink Reference Label Printer;";

/* Default synthetic HID report descriptor (31 bytes: Vendor-Defined 0xFF00, Report ID 1) */
static const uint8_t kDefaultUsbHidReportDesc[31] = {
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

/* --- Internal Ring & Endpoint Helpers --- */

static size_t usb_ring_push(uint8_t* ring, size_t* head, size_t* count,
                            const uint8_t* src, size_t len) {
    size_t pushed = 0u;
    if (!src || len == 0u) {
        return 0u;
    }
    while (pushed < len && *count < PL_VUSB_RING_BYTES) {
        ring[*head] = src[pushed++];
        *head = (*head + 1u) % PL_VUSB_RING_BYTES;
        (*count)++;
    }
    return pushed;
}

static size_t usb_ring_pop(const uint8_t* ring, size_t* tail, size_t* count,
                           uint8_t* dst, size_t cap) {
    size_t popped = 0u;
    if (!dst || cap == 0u) {
        return 0u;
    }
    while (popped < cap && *count > 0u) {
        dst[popped++] = ring[*tail];
        *tail = (*tail + 1u) % PL_VUSB_RING_BYTES;
        (*count)--;
    }
    return popped;
}

static size_t usb_ep_slot_index(uint8_t ep_addr) {
    size_t num = (size_t)(ep_addr & 0x0Fu);
    size_t dir_offset = ((ep_addr & 0x80u) != 0u) ? 16u : 0u;
    return num + dir_offset;
}

static PlVUsbEndpointState* usb_find_ep(PlVUsbPortState* port, uint8_t ep_addr) {
    size_t slot = usb_ep_slot_index(ep_addr);
    if (!port || slot >= PL_VUSB_MAX_EP_SLOTS) {
        return NULL;
    }
    if (!port->endpoints[slot].configured) {
        return NULL;
    }
    return &port->endpoints[slot];
}

static void usb_register_ep(PlVUsbPortState* port, uint8_t ep_addr,
                            uint8_t transfer_type, uint16_t max_packet_size) {
    size_t slot = usb_ep_slot_index(ep_addr);
    if (!port || slot >= PL_VUSB_MAX_EP_SLOTS) {
        return;
    }
    port->endpoints[slot].configured = true;
    port->endpoints[slot].stalled = false;
    port->endpoints[slot].address = ep_addr;
    port->endpoints[slot].transfer_type = transfer_type;
    port->endpoints[slot].max_packet_size = max_packet_size;
    port->endpoints[slot].packets_transferred = 0u;
    port->endpoints[slot].bytes_transferred = 0u;
}

static uint16_t usb_default_pid_for_personality(PlVUsbPersonality p) {
    switch (p) {
        case PL_VUSB_PERSONALITY_PRINTER:     return PL_VUSB_PID_PRINTER;
        case PL_VUSB_PERSONALITY_CDC_ACM:     return PL_VUSB_PID_CDC_ACM;
        case PL_VUSB_PERSONALITY_HID:         return PL_VUSB_PID_HID;
        case PL_VUSB_PERSONALITY_VENDOR_BULK: return PL_VUSB_PID_VENDOR_BULK;
        case PL_VUSB_PERSONALITY_COMPOSITE:   return PL_VUSB_PID_COMPOSITE;
        default:                              return 0u;
    }
}

static const char* usb_product_name_for_personality(PlVUsbPersonality p) {
    switch (p) {
        case PL_VUSB_PERSONALITY_PRINTER:     return "PL-REF-LP1";
        case PL_VUSB_PERSONALITY_CDC_ACM:     return "PL-VCDC-01";
        case PL_VUSB_PERSONALITY_HID:         return "PL-VHID-01";
        case PL_VUSB_PERSONALITY_VENDOR_BULK: return "PL-VBLK-01";
        case PL_VUSB_PERSONALITY_COMPOSITE:   return "PL-VCMP-01";
        default:                              return "PL-VUSB-00";
    }
}

/* Populate port->endpoints[] from validated Device + Configuration descriptors */
static void usb_populate_endpoints_from_descriptors(PlVUsbPortState* port) {
    size_t off = 0u;
    memset(port->endpoints, 0, sizeof(port->endpoints));

    /* Control EP0 OUT (0x00) and IN (0x80) */
    usb_register_ep(port, 0x00u, (uint8_t)PL_USB_XFER_CONTROL, port->device_desc[7]);
    usb_register_ep(port, 0x80u, (uint8_t)PL_USB_XFER_CONTROL, port->device_desc[7]);

    while (off + 2u <= port->config_desc_len) {
        uint8_t blen = port->config_desc[off];
        uint8_t btype = port->config_desc[off + 1u];
        if (blen < 2u || off + (size_t)blen > port->config_desc_len) {
            break;
        }
        if (btype == 0x05u && blen == 7u) {
            uint8_t addr = port->config_desc[off + 2u];
            uint8_t xfer = (uint8_t)(port->config_desc[off + 3u] & 0x03u);
            uint16_t mps = pl_le16_read(port->config_desc + off + 4u);
            usb_register_ep(port, addr, xfer, mps);
        }
        off += (size_t)blen;
    }
}

/* Synthesize canonical USB 2.0 Full-Speed Device & Configuration descriptors per personality */
static PlContractStatus usb_synthesize_descriptors(PlVUsbPortState* port,
                                                   PlVUsbPersonality p,
                                                   uint16_t vid,
                                                   uint16_t pid) {
    uint8_t* dev = port->device_desc;
    uint8_t* cfg = port->config_desc;
    size_t n = 0u;

    memset(dev, 0, 18u);
    memset(cfg, 0, sizeof(port->config_desc));
    port->hid_report_desc_len = 0u;

    /* Common 18-byte USB 2.0 Device Descriptor skeleton */
    dev[0] = 18u;   /* bLength */
    dev[1] = 0x01u; /* bDescriptorType = DEVICE */
    dev[2] = 0x00u; /* bcdUSB = 0x0200 (USB 2.0) */
    dev[3] = 0x02u;
    dev[4] = 0x00u; /* bDeviceClass (overridden per personality) */
    dev[5] = 0x00u; /* bDeviceSubClass */
    dev[6] = 0x00u; /* bDeviceProtocol */
    dev[7] = (p == PL_VUSB_PERSONALITY_PRINTER) ? PL_VUSB_EP0_MPS_PRINTER : PL_VUSB_EP0_MPS_DEFAULT;
    pl_le16_write(dev + 8u, vid);
    pl_le16_write(dev + 10u, pid);
    dev[12] = 0x00u; /* bcdDevice = 0x0100 */
    dev[13] = 0x01u;
    dev[14] = 1u;    /* iManufacturer */
    dev[15] = 2u;    /* iProduct */
    dev[16] = 3u;    /* iSerialNumber */
    dev[17] = 1u;    /* bNumConfigurations */

    switch (p) {
        case PL_VUSB_PERSONALITY_PRINTER: {
            /* 32-byte Config: Interface 0x07/0x01/0x02 (Bidirectional Printer) + Bulk 0x01/0x81 (64B) */
            static const uint8_t kPrinterCfg[32] = {
                /* Configuration Descriptor (9) */
                9u, 0x02u, 32u, 0u, 1u, 1u, 0u, 0xC0u, 50u,
                /* Interface 0: Printer / Printers / Bidirectional (9) */
                9u, 0x04u, 0u, 0u, 2u, 0x07u, 0x01u, 0x02u, 0u,
                /* Endpoint 0x01 Bulk OUT, 64B full-speed (7) */
                7u, 0x05u, 0x01u, 0x02u, 64u, 0u, 0u,
                /* Endpoint 0x81 Bulk IN, 64B full-speed (7) */
                7u, 0x05u, 0x81u, 0x02u, 64u, 0u, 0u
            };
            memcpy(cfg, kPrinterCfg, sizeof(kPrinterCfg));
            n = sizeof(kPrinterCfg);
            break;
        }
        case PL_VUSB_PERSONALITY_CDC_ACM: {
            dev[4] = 0x02u; /* CDC */
            dev[5] = 0x02u; /* ACM */
            dev[6] = 0x00u;
            /* 67-byte Config: Comm IF 0 (0x02/0x02/0x01) + CDC functional descs + EP 0x82 + Data IF 1 (0x0A) + EP 0x01/0x81 */
            static const uint8_t kCdcCfg[67] = {
                /* Configuration Descriptor (9) */
                9u, 0x02u, 67u, 0u, 2u, 1u, 0u, 0xC0u, 50u,
                /* Interface 0: CDC Comm / ACM / AT (9) */
                9u, 0x04u, 0u, 0u, 1u, 0x02u, 0x02u, 0x01u, 0u,
                /* CDC Header Functional Descriptor (5) */
                5u, 0x24u, 0x00u, 0x10u, 0x01u,
                /* CDC Call Management Functional Descriptor (5) */
                5u, 0x24u, 0x01u, 0x00u, 0x01u,
                /* CDC ACM Functional Descriptor (4) */
                4u, 0x24u, 0x02u, 0x02u,
                /* CDC Union Functional Descriptor (5) */
                5u, 0x24u, 0x06u, 0x00u, 0x01u,
                /* Endpoint 0x82 Interrupt IN, 16B (7) */
                7u, 0x05u, 0x82u, 0x03u, 16u, 0u, 16u,
                /* Interface 1: CDC Data (9) */
                9u, 0x04u, 1u, 0u, 2u, 0x0Au, 0x00u, 0x00u, 0u,
                /* Endpoint 0x01 Bulk OUT, 64B (7) */
                7u, 0x05u, 0x01u, 0x02u, 64u, 0u, 0u,
                /* Endpoint 0x81 Bulk IN, 64B (7) */
                7u, 0x05u, 0x81u, 0x02u, 64u, 0u, 0u
            };
            memcpy(cfg, kCdcCfg, sizeof(kCdcCfg));
            n = sizeof(kCdcCfg);
            break;
        }
        case PL_VUSB_PERSONALITY_HID: {
            /* 41-byte Config: HID IF 0 (0x03/0x00/0x00) + HID Class Desc + Intr EP 0x81/0x01 */
            static const uint8_t kHidCfg[41] = {
                /* Configuration Descriptor (9) */
                9u, 0x02u, 41u, 0u, 1u, 1u, 0u, 0xC0u, 50u,
                /* Interface 0: HID (9) */
                9u, 0x04u, 0u, 0u, 2u, 0x03u, 0x00u, 0x00u, 0u,
                /* HID Class Descriptor (9): bcdHID=1.11, 1 Report Desc (31 bytes) */
                9u, 0x21u, 0x11u, 0x01u, 0x00u, 0x01u, 0x22u, 31u, 0u,
                /* Endpoint 0x81 Interrupt IN, 64B (7) */
                7u, 0x05u, 0x81u, 0x03u, 64u, 0u, 10u,
                /* Endpoint 0x01 Interrupt OUT, 64B (7) */
                7u, 0x05u, 0x01u, 0x03u, 64u, 0u, 10u
            };
            memcpy(cfg, kHidCfg, sizeof(kHidCfg));
            n = sizeof(kHidCfg);
            memcpy(port->hid_report_desc, kDefaultUsbHidReportDesc, sizeof(kDefaultUsbHidReportDesc));
            port->hid_report_desc_len = sizeof(kDefaultUsbHidReportDesc);
            break;
        }
        case PL_VUSB_PERSONALITY_VENDOR_BULK: {
            /* 32-byte Config: Vendor-Specific IF 0 (0xFF/0x00/0x00) + Bulk 0x01/0x81 */
            static const uint8_t kVendorCfg[32] = {
                /* Configuration Descriptor (9) */
                9u, 0x02u, 32u, 0u, 1u, 1u, 0u, 0xC0u, 50u,
                /* Interface 0: Vendor Specific (9) */
                9u, 0x04u, 0u, 0u, 2u, 0xFFu, 0x00u, 0x00u, 0u,
                /* Endpoint 0x01 Bulk OUT, 64B (7) */
                7u, 0x05u, 0x01u, 0x02u, 64u, 0u, 0u,
                /* Endpoint 0x81 Bulk IN, 64B (7) */
                7u, 0x05u, 0x81u, 0x02u, 64u, 0u, 0u
            };
            memcpy(cfg, kVendorCfg, sizeof(kVendorCfg));
            n = sizeof(kVendorCfg);
            break;
        }
        case PL_VUSB_PERSONALITY_COMPOSITE: {
            /* Miscellaneous / Common Class / Interface Association Descriptor (IAD) */
            dev[4] = 0xEFu;
            dev[5] = 0x02u;
            dev[6] = 0x01u;
            /* 106-byte Composite Config: IAD0(Printer IF 0) + IAD1(CDC-ACM IF 1 & 2) */
            static const uint8_t kCompCfg[106] = {
                /* Configuration Descriptor (9) */
                9u, 0x02u, 106u, 0u, 3u, 1u, 0u, 0xC0u, 50u,
                /* IAD 0: Printer Function (IF 0, 1 interface) (8) */
                8u, 0x0Bu, 0u, 1u, 0x07u, 0x01u, 0x02u, 0u,
                /* Interface 0: Printer Class (9) */
                9u, 0x04u, 0u, 0u, 2u, 0x07u, 0x01u, 0x02u, 0u,
                /* Endpoint 0x01 Bulk OUT, 64B (7) */
                7u, 0x05u, 0x01u, 0x02u, 64u, 0u, 0u,
                /* Endpoint 0x81 Bulk IN, 64B (7) */
                7u, 0x05u, 0x81u, 0x02u, 64u, 0u, 0u,
                /* IAD 1: CDC-ACM Function (IF 1..2, 2 interfaces) (8) */
                8u, 0x0Bu, 1u, 2u, 0x02u, 0x02u, 0x01u, 0u,
                /* Interface 1: CDC Comm / ACM (9) */
                9u, 0x04u, 1u, 0u, 1u, 0x02u, 0x02u, 0x01u, 0u,
                /* CDC Header (5) */
                5u, 0x24u, 0x00u, 0x10u, 0x01u,
                /* CDC Call Management (5, data IF=2) */
                5u, 0x24u, 0x01u, 0x00u, 0x02u,
                /* CDC ACM (4) */
                4u, 0x24u, 0x02u, 0x02u,
                /* CDC Union (5, ctrl=1, sub=2) */
                5u, 0x24u, 0x06u, 0x01u, 0x02u,
                /* Endpoint 0x82 Interrupt IN, 16B (7) */
                7u, 0x05u, 0x82u, 0x03u, 16u, 0u, 16u,
                /* Interface 2: CDC Data (9) */
                9u, 0x04u, 2u, 0u, 2u, 0x0Au, 0x00u, 0x00u, 0u,
                /* Endpoint 0x03 Bulk OUT, 64B (7) */
                7u, 0x05u, 0x03u, 0x02u, 64u, 0u, 0u,
                /* Endpoint 0x83 Bulk IN, 64B (7) */
                7u, 0x05u, 0x83u, 0x02u, 64u, 0u, 0u
            };
            memcpy(cfg, kCompCfg, sizeof(kCompCfg));
            n = sizeof(kCompCfg);
            break;
        }
        default:
            return PL_CSTATUS_INVALID_ARG;
    }

    port->config_desc_len = n;
    return PL_CSTATUS_OK;
}

static size_t usb_encode_string_desc_ascii(const char* ascii, uint8_t* out, size_t cap) {
    size_t slen = strlen(ascii);
    size_t total = 2u + slen * 2u;
    size_t i;
    if (total > 254u) {
        slen = 126u;
        total = 2u + slen * 2u;
    }
    if (cap < 2u) {
        return 0u;
    }
    out[0] = (uint8_t)total;
    out[1] = 0x03u; /* STRING descriptor */
    for (i = 0u; i < slen; ++i) {
        size_t pos = 2u + i * 2u;
        if (pos + 2u > cap) {
            return pos;
        }
        out[pos] = (uint8_t)ascii[i];
        out[pos + 1u] = 0x00u;
    }
    return total;
}

/* --- Public Codecs & Descriptor Validation --- */

PlContractStatus pl_vusb_attach_payload_encode(const PlVUsbAttachPayload* in,
                                               uint8_t* out,
                                               size_t cap) {
    if (!in || !out) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (cap < PL_VUSB_ATTACH_PAYLOAD_SIZE) {
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }
    if (in->port_index > PL_VUSB_MAX_PORTS ||
        in->personality < (uint8_t)PL_VUSB_PERSONALITY_PRINTER ||
        in->personality > (uint8_t)PL_VUSB_PERSONALITY_COMPOSITE ||
        in->reserved != 0u) {
        return PL_CSTATUS_INVALID_ARG;
    }
    out[0] = in->port_index;
    out[1] = in->personality;
    out[2] = in->speed;
    out[3] = in->flags;
    pl_le16_write(out + 4u,  in->vid);
    pl_le16_write(out + 6u,  in->pid);
    pl_le16_write(out + 8u,  in->dev_desc_len);
    pl_le16_write(out + 10u, in->cfg_desc_len);
    pl_le32_write(out + 12u, 0u);
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vusb_attach_payload_decode(const uint8_t* in,
                                               size_t len,
                                               PlVUsbAttachPayload* out) {
    uint32_t resv;
    if (!in || !out) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (len < PL_VUSB_ATTACH_PAYLOAD_SIZE) {
        return PL_CSTATUS_BUFFER_TOO_SMALL;
    }
    resv = pl_le32_read(in + 12u);
    if (resv != 0u ||
        in[0] > PL_VUSB_MAX_PORTS ||
        in[1] < (uint8_t)PL_VUSB_PERSONALITY_PRINTER ||
        in[1] > (uint8_t)PL_VUSB_PERSONALITY_COMPOSITE) {
        return PL_CSTATUS_INVALID_ARG;
    }
    out->port_index   = in[0];
    out->personality  = in[1];
    out->speed        = in[2];
    out->flags        = in[3];
    out->vid          = pl_le16_read(in + 4u);
    out->pid          = pl_le16_read(in + 6u);
    out->dev_desc_len = pl_le16_read(in + 8u);
    out->cfg_desc_len = pl_le16_read(in + 10u);
    out->reserved     = 0u;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vusb_validate_descriptors(const uint8_t* dev_desc,
                                              size_t dev_len,
                                              const uint8_t* cfg_desc,
                                              size_t cfg_len) {
    uint8_t mps0;
    uint16_t vid, pid, total_len;
    size_t off = 0u;
    uint8_t num_ifaces_declared;
    uint8_t iface_count = 0u;

    if (!dev_desc || !cfg_desc) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (dev_len != 18u || cfg_len < 9u || cfg_len > PL_VUSB_MAX_CONFIG_DESC) {
        return PL_CSTATUS_INVALID_ARG;
    }

    /* Validate 18-byte USB Device Descriptor */
    if (dev_desc[0] != 18u || dev_desc[1] != 0x01u) {
        return PL_CSTATUS_INVALID_ARG;
    }
    mps0 = dev_desc[7];
    if (mps0 != 8u && mps0 != 16u && mps0 != 32u && mps0 != 64u) {
        return PL_CSTATUS_INVALID_ARG;
    }
    vid = pl_le16_read(dev_desc + 8u);
    pid = pl_le16_read(dev_desc + 10u);
    /* Strictly enforce pid.codes private test VID 0x1209 and PID 0x0001..0x000F */
    if (vid != PL_VUSB_VID_SYNTHETIC || pid < PL_VUSB_PID_MIN || pid > PL_VUSB_PID_MAX) {
        return PL_CSTATUS_PERMISSION_DENIED;
    }
    if (dev_desc[17] == 0u) {
        return PL_CSTATUS_INVALID_ARG;
    }

    /* Validate Configuration Descriptor header */
    if (cfg_desc[0] != 9u || cfg_desc[1] != 0x02u) {
        return PL_CSTATUS_INVALID_ARG;
    }
    total_len = pl_le16_read(cfg_desc + 2u);
    if ((size_t)total_len != cfg_len) {
        return PL_CSTATUS_INVALID_ARG;
    }
    num_ifaces_declared = cfg_desc[4];
    if (num_ifaces_declared == 0u) {
        return PL_CSTATUS_INVALID_ARG;
    }

    /* Walk every nested descriptor checking bounds & structural invariants */
    while (off < cfg_len) {
        uint8_t blen;
        uint8_t btype;
        size_t next_off = 0u;
        if (off + 2u > cfg_len) {
            return PL_CSTATUS_INVALID_ARG;
        }
        blen = cfg_desc[off];
        btype = cfg_desc[off + 1u];
        if (blen < 2u || !pl_checked_add_size(off, (size_t)blen, &next_off) || next_off > cfg_len) {
            return PL_CSTATUS_INVALID_ARG;
        }
        if (btype == 0x04u) { /* Interface */
            if (blen != 9u) {
                return PL_CSTATUS_INVALID_ARG;
            }
            iface_count++;
        } else if (btype == 0x05u) { /* Endpoint */
            uint8_t ep_addr;
            uint8_t xfer;
            uint16_t mps;
            if (blen != 7u) {
                return PL_CSTATUS_INVALID_ARG;
            }
            ep_addr = cfg_desc[off + 2u];
            xfer = (uint8_t)(cfg_desc[off + 3u] & 0x03u);
            mps = pl_le16_read(cfg_desc + off + 4u);
            if ((ep_addr & 0x0Fu) == 0u || mps == 0u || mps > 1024u) {
                return PL_CSTATUS_INVALID_ARG;
            }
            if (xfer == (uint8_t)PL_USB_XFER_BULK && mps > PL_VUSB_FS_BULK_MPS) {
                /* Full-speed bulk endpoints are capped at 64 bytes */
                return PL_CSTATUS_INVALID_ARG;
            }
        }
        off = next_off;
    }

    if (iface_count < num_ifaces_declared) {
        return PL_CSTATUS_INVALID_ARG;
    }
    return PL_CSTATUS_OK;
}

/* --- Controller Lifecycle & Port Operations --- */

void pl_vusb_controller_init(PlVUsbControllerState* ctrl, uint64_t controller_id) {
    uint8_t i;
    if (!ctrl) {
        return;
    }
    memset(ctrl, 0, sizeof(*ctrl));
    ctrl->controller_id = controller_id;
    ctrl->next_generation = 1u;
    for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
        ctrl->ports[i].port_index = (uint8_t)(i + 1u);
    }
}

PlVUsbPortState* pl_vusb_controller_find_port_by_device(PlVUsbControllerState* ctrl,
                                                        uint64_t device_id) {
    size_t i;
    if (!ctrl || device_id == 0u) {
        return NULL;
    }
    /* Prefer currently attached port matching device_id */
    for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
        if (ctrl->ports[i].attached && ctrl->ports[i].device_id == device_id) {
            return &ctrl->ports[i];
        }
    }
    /* Fall back to most recently detached slot with matching device_id (for stale-gen checks) */
    for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
        if (ctrl->ports[i].ever_used && ctrl->ports[i].device_id == device_id) {
            return &ctrl->ports[i];
        }
    }
    return NULL;
}

PlContractStatus pl_vusb_controller_attach_port(PlVUsbControllerState* ctrl,
                                                uint64_t device_id,
                                                const PlVUsbAttachPayload* cfg,
                                                const uint8_t* custom_dev_desc,
                                                const uint8_t* custom_cfg_desc,
                                                uint8_t* out_port_index,
                                                uint32_t* out_generation) {
    PlVUsbPortState* slot = NULL;
    PlVUsbPersonality p;
    uint16_t vid, pid;
    uint8_t speed;
    size_t i;
    PlContractStatus st;

    if (!ctrl || !cfg || device_id == 0u) {
        return PL_CSTATUS_INVALID_ARG;
    }

    p = (PlVUsbPersonality)cfg->personality;
    if (p < PL_VUSB_PERSONALITY_PRINTER || p > PL_VUSB_PERSONALITY_COMPOSITE) {
        return PL_CSTATUS_INVALID_ARG;
    }

    /* Strictly enforce pid.codes private test VID 0x1209 and PID 0x0001..0x000F */
    vid = (cfg->vid == 0u) ? PL_VUSB_VID_SYNTHETIC : cfg->vid;
    if (vid != PL_VUSB_VID_SYNTHETIC) {
        return PL_CSTATUS_PERMISSION_DENIED;
    }
    pid = (cfg->pid == 0u) ? usb_default_pid_for_personality(p) : cfg->pid;
    if (pid < PL_VUSB_PID_MIN || pid > PL_VUSB_PID_MAX) {
        return PL_CSTATUS_PERMISSION_DENIED;
    }
    speed = (cfg->speed == 0u) ? (uint8_t)PL_VUSB_SPEED_FULL : cfg->speed;

    /* Reject duplicate active device_id */
    for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
        if (ctrl->ports[i].attached && ctrl->ports[i].device_id == device_id) {
            return PL_CSTATUS_BUSY;
        }
    }

    /* Pick requested port or first available slot */
    if (cfg->port_index > 0u) {
        if (cfg->port_index > PL_VUSB_MAX_PORTS) {
            return PL_CSTATUS_INVALID_ARG;
        }
        slot = &ctrl->ports[cfg->port_index - 1u];
        if (slot->attached) {
            return PL_CSTATUS_BUSY;
        }
    } else {
        /* Prefer reusing an inactive slot that previously held device_id, else first free */
        for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
            if (!ctrl->ports[i].attached && ctrl->ports[i].device_id == device_id) {
                slot = &ctrl->ports[i];
                break;
            }
        }
        if (!slot) {
            for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
                if (!ctrl->ports[i].attached) {
                    slot = &ctrl->ports[i];
                    break;
                }
            }
        }
        if (!slot) {
            return PL_CSTATUS_NO_MEMORY;
        }
    }

    /* Validate custom descriptors before mutating port state */
    if (cfg->dev_desc_len > 0u || cfg->cfg_desc_len > 0u) {
        if (!custom_dev_desc || !custom_cfg_desc) {
            return PL_CSTATUS_INVALID_ARG;
        }
        st = pl_vusb_validate_descriptors(custom_dev_desc, (size_t)cfg->dev_desc_len,
                                          custom_cfg_desc, (size_t)cfg->cfg_desc_len);
        if (st != PL_CSTATUS_OK) {
            return st;
        }
    }

    {
        uint8_t saved_port_index = slot->port_index;
        uint32_t prev_gen = slot->generation;
        memset(slot, 0, sizeof(*slot));
        slot->port_index = saved_port_index;
        slot->generation = (ctrl->next_generation > prev_gen) ? ctrl->next_generation : (prev_gen + 1u);
        ctrl->next_generation = slot->generation + 1u;
    }

    slot->attached = true;
    slot->surprise_detached = false;
    slot->ever_used = true;
    slot->device_id = device_id;
    slot->personality = p;
    slot->speed = speed;
    slot->vid = vid;
    slot->pid = pid;
    slot->configuration_value = 1u;
    slot->bulk_loopback = ((cfg->flags & PL_VUSB_ATTACH_FLAG_LOOPBACK) != 0u);
    slot->fault_soft_reset_stall = ((cfg->flags & PL_VUSB_ATTACH_FLAG_SOFT_RESET_STALL) != 0u);
    slot->fault_malformed_descriptor = ((cfg->flags & PL_VUSB_ATTACH_FLAG_MALFORMED_DESC) != 0u);

    /* Initialize Printer Class defaults */
    slot->ieee1284_device_id_len = strlen(kDefaultIeee1284Id);
    memcpy(slot->ieee1284_device_id, kDefaultIeee1284Id, slot->ieee1284_device_id_len + 1u);
    slot->printer_port_status = (uint8_t)(PL_VUSB_PRINTER_STATUS_SELECTED | PL_VUSB_PRINTER_STATUS_NOT_ERROR);

    /* Initialize CDC-ACM line coding defaults: 115200 8N1 */
    pl_le32_write(slot->cdc_line_coding, 115200u);
    slot->cdc_line_coding[4] = 0u; /* 1 stop bit */
    slot->cdc_line_coding[5] = 0u; /* no parity */
    slot->cdc_line_coding[6] = 8u; /* 8 data bits */

    /* Initialize HID protocol default (Report protocol = 1) */
    slot->hid_protocol = 1u;

    if (cfg->dev_desc_len > 0u) {
        memcpy(slot->device_desc, custom_dev_desc, 18u);
        memcpy(slot->config_desc, custom_cfg_desc, (size_t)cfg->cfg_desc_len);
        slot->config_desc_len = (size_t)cfg->cfg_desc_len;
    } else {
        st = usb_synthesize_descriptors(slot, p, vid, pid);
        if (st != PL_CSTATUS_OK) {
            slot->attached = false;
            return st;
        }
        st = pl_vusb_validate_descriptors(slot->device_desc, 18u,
                                          slot->config_desc, slot->config_desc_len);
        if (st != PL_CSTATUS_OK) {
            slot->attached = false;
            return st;
        }
    }

    usb_populate_endpoints_from_descriptors(slot);

    if (out_port_index) {
        *out_port_index = slot->port_index;
    }
    if (out_generation) {
        *out_generation = slot->generation;
    }
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vusb_controller_detach_device(PlVUsbControllerState* ctrl,
                                                  uint64_t device_id,
                                                  bool surprise_detach,
                                                  uint32_t* out_new_generation) {
    PlVUsbPortState* port;
    if (!ctrl || device_id == 0u) {
        return PL_CSTATUS_INVALID_ARG;
    }
    port = pl_vusb_controller_find_port_by_device(ctrl, device_id);
    if (!port || !port->attached) {
        return PL_CSTATUS_NOT_FOUND;
    }

    port->attached = false;
    port->surprise_detached = surprise_detach;
    port->configuration_value = 0u;
    port->bulk_out_head = port->bulk_out_tail = port->bulk_out_count = 0u;
    port->bulk_in_head = port->bulk_in_tail = port->bulk_in_count = 0u;
    port->intr_in_ready = false;
    port->intr_in_len = 0u;

    /* Always increment generation monotonically on detach / surprise removal */
    port->generation = ctrl->next_generation++;
    if (out_new_generation) {
        *out_new_generation = port->generation;
    }
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vusb_port_set_stall(PlVUsbPortState* port, uint8_t ep_addr, bool stalled) {
    PlVUsbEndpointState* ep;
    if (!port) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (!port->attached) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    ep = usb_find_ep(port, ep_addr);
    if (!ep) {
        return PL_CSTATUS_NOT_FOUND;
    }
    ep->stalled = stalled;
    return PL_CSTATUS_OK;
}

PlContractStatus pl_vusb_port_bus_reset(PlVUsbControllerState* ctrl, PlVUsbPortState* port) {
    size_t i;
    if (!ctrl || !port) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (!port->attached) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }
    for (i = 0u; i < PL_VUSB_MAX_EP_SLOTS; ++i) {
        port->endpoints[i].stalled = false;
    }
    port->configuration_value = 0u;
    port->interface_alt_setting = 0u;
    port->bulk_out_head = port->bulk_out_tail = port->bulk_out_count = 0u;
    port->bulk_in_head = port->bulk_in_tail = port->bulk_in_count = 0u;
    port->intr_in_ready = false;
    port->intr_in_len = 0u;
    port->bus_reset_count++;
    port->generation = ctrl->next_generation++;
    return PL_CSTATUS_OK;
}

/* --- Control Transfer Processing (EP0) --- */

static size_t usb_min_size(size_t a, size_t b) {
    return (a < b) ? a : b;
}

static PlContractStatus usb_handle_control_urb(PlVUsbPortState* port,
                                               const PlUsbUrbHeader* req_urb,
                                               const uint8_t* req_data,
                                               size_t req_data_len,
                                               PlUsbUrbHeader* out_urb,
                                               uint8_t* out_data,
                                               size_t out_data_cap) {
    uint8_t bmRequestType = req_urb->setup_packet[0];
    uint8_t bRequest      = req_urb->setup_packet[1];
    uint16_t wValue       = pl_le16_read(req_urb->setup_packet + 2u);
    uint16_t wIndex       = pl_le16_read(req_urb->setup_packet + 4u);
    uint16_t wLength      = pl_le16_read(req_urb->setup_packet + 6u);
    size_t max_in = usb_min_size(usb_min_size((size_t)wLength, (size_t)req_urb->transfer_length), out_data_cap);

    /* USB 2.0 Section 8.5.3.4: a new SETUP packet clears any prior EP0 protocol STALL */
    port->endpoints[0].stalled = false;
    port->endpoints[16].stalled = false;

    /* 1. USB Printer Class 1.1 Requests (Printer & Composite personalities) */
    if (port->personality == PL_VUSB_PERSONALITY_PRINTER ||
        port->personality == PL_VUSB_PERSONALITY_COMPOSITE) {
        if (bmRequestType == 0xA1u && bRequest == 0x00u) {
            /* GET_DEVICE_ID: 2-byte big-endian total length (including 2 header bytes) + IEEE 1284 ASCII */
            size_t total_len = 2u + port->ieee1284_device_id_len;
            uint8_t tmp[PL_VUSB_MAX_DEVICE_ID_STR + 2u];
            size_t copy_len;
            tmp[0] = (uint8_t)((total_len >> 8) & 0xFFu);
            tmp[1] = (uint8_t)(total_len & 0xFFu);
            memcpy(tmp + 2u, port->ieee1284_device_id, port->ieee1284_device_id_len);
            copy_len = usb_min_size(total_len, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, tmp, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0xA1u && bRequest == 0x01u) {
            /* GET_PORT_STATUS: 1-byte status (Paper Empty | Select | Not Error) */
            if (max_in >= 1u && out_data) {
                out_data[0] = port->printer_port_status;
                out_urb->actual_length = 1u;
            } else {
                out_urb->actual_length = 0u;
            }
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0x21u && bRequest == 0x02u) {
            /* SOFT_RESET: configurable STALL fault to verify usbprint / client recovery */
            if (port->fault_soft_reset_stall) {
                port->urbs_stalled++;
                out_urb->actual_length = 0u;
                out_urb->urb_status = PL_CSTATUS_STALLED;
                return PL_CSTATUS_STALLED;
            }
            port->bulk_out_head = port->bulk_out_tail = port->bulk_out_count = 0u;
            port->bulk_in_head = port->bulk_in_tail = port->bulk_in_count = 0u;
            {
                PlVUsbEndpointState* ep_out = usb_find_ep(port, 0x01u);
                PlVUsbEndpointState* ep_in  = usb_find_ep(port, 0x81u);
                if (ep_out) ep_out->stalled = false;
                if (ep_in)  ep_in->stalled = false;
            }
            port->soft_reset_count++;
            out_urb->actual_length = 0u;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
    }

    /* 2. USB CDC-ACM Class Requests (CDC_ACM & Composite) */
    if (port->personality == PL_VUSB_PERSONALITY_CDC_ACM ||
        port->personality == PL_VUSB_PERSONALITY_COMPOSITE) {
        if (bmRequestType == 0x21u && bRequest == 0x20u) { /* SET_LINE_CODING */
            if (req_urb->transfer_length < 7u || req_data_len < 7u || !req_data) {
                out_urb->urb_status = PL_CSTATUS_BUFFER_TOO_SMALL;
                return PL_CSTATUS_BUFFER_TOO_SMALL;
            }
            memcpy(port->cdc_line_coding, req_data, 7u);
            out_urb->actual_length = 7u;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0xA1u && bRequest == 0x21u) { /* GET_LINE_CODING */
            size_t copy_len = usb_min_size(7u, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, port->cdc_line_coding, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0x21u && bRequest == 0x22u) { /* SET_CONTROL_LINE_STATE */
            port->cdc_control_line_state = wValue;
            out_urb->actual_length = 0u;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
    }

    /* 3. USB HID Class Requests (HID personality) */
    if (port->personality == PL_VUSB_PERSONALITY_HID) {
        if (bmRequestType == 0x81u && bRequest == 0x06u && ((wValue >> 8) == 0x22u)) {
            /* GET_DESCRIPTOR (HID Report Descriptor) */
            size_t copy_len = usb_min_size(port->hid_report_desc_len, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, port->hid_report_desc, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0x21u && bRequest == 0x09u) { /* SET_REPORT */
            size_t copy_len = usb_min_size(req_data_len, sizeof(port->hid_last_report));
            if (copy_len > 0u && req_data) {
                memcpy(port->hid_last_report, req_data, copy_len);
            }
            port->hid_last_report_len = copy_len;
            out_urb->actual_length = (uint32_t)usb_min_size(copy_len, (size_t)req_urb->transfer_length);
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0xA1u && bRequest == 0x01u) { /* GET_REPORT */
            size_t copy_len = usb_min_size(port->hid_last_report_len, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, port->hid_last_report, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0x21u && bRequest == 0x0Au) { /* SET_IDLE */
            port->hid_idle_rate = (uint8_t)(wValue >> 8);
            out_urb->actual_length = 0u;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0xA1u && bRequest == 0x03u) { /* GET_PROTOCOL */
            if (max_in >= 1u && out_data) {
                out_data[0] = port->hid_protocol;
                out_urb->actual_length = 1u;
            }
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (bmRequestType == 0x21u && bRequest == 0x0Bu) { /* SET_PROTOCOL */
            port->hid_protocol = (uint8_t)(wValue & 0xFFu);
            out_urb->actual_length = 0u;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
    }

    /* 4. Standard USB 2.0 Device / Interface / Endpoint Requests */
    if (bmRequestType == 0x80u && bRequest == 0x06u) {
        /* GET_DESCRIPTOR */
        uint8_t desc_type = (uint8_t)(wValue >> 8);
        uint8_t desc_idx  = (uint8_t)(wValue & 0xFFu);
        if (desc_type == 0x01u) { /* DEVICE */
            if (port->fault_malformed_descriptor) {
                /* On-demand malformed descriptor fault: truncated with corrupted bLength/bDescriptorType */
                uint8_t bad_dev[9];
                size_t copy_len;
                memcpy(bad_dev, port->device_desc, sizeof(bad_dev));
                bad_dev[0] = 4u;    /* Invalid bLength for device descriptor */
                bad_dev[1] = 0xFFu; /* Invalid bDescriptorType */
                copy_len = usb_min_size(sizeof(bad_dev), max_in);
                if (copy_len > 0u && out_data) {
                    memcpy(out_data, bad_dev, copy_len);
                }
                out_urb->actual_length = (uint32_t)copy_len;
                out_urb->urb_status = PL_CSTATUS_OK;
                return PL_CSTATUS_OK;
            }
            size_t copy_len = usb_min_size(18u, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, port->device_desc, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (desc_type == 0x02u) { /* CONFIGURATION */
            if (port->fault_malformed_descriptor) {
                /* On-demand malformed config descriptor: wTotalLength claims 0xFFFF but truncated to 12B */
                uint8_t bad_cfg[12];
                size_t src_len = usb_min_size(sizeof(bad_cfg), port->config_desc_len);
                size_t copy_len;
                memset(bad_cfg, 0, sizeof(bad_cfg));
                memcpy(bad_cfg, port->config_desc, src_len);
                bad_cfg[2] = 0xFFu;
                bad_cfg[3] = 0xFFu;
                copy_len = usb_min_size(sizeof(bad_cfg), max_in);
                if (copy_len > 0u && out_data) {
                    memcpy(out_data, bad_cfg, copy_len);
                }
                out_urb->actual_length = (uint32_t)copy_len;
                out_urb->urb_status = PL_CSTATUS_OK;
                return PL_CSTATUS_OK;
            }
            size_t copy_len = usb_min_size(port->config_desc_len, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, port->config_desc, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
        if (desc_type == 0x03u) { /* STRING */
            uint8_t str_buf[128];
            size_t slen = 0u;
            size_t copy_len;
            if (desc_idx == 0u) {
                str_buf[0] = 4u;
                str_buf[1] = 0x03u;
                str_buf[2] = 0x09u;
                str_buf[3] = 0x04u;
                slen = 4u;
            } else if (desc_idx == 1u) {
                slen = usb_encode_string_desc_ascii("PeripheralLink Virtualization Lab", str_buf, sizeof(str_buf));
            } else if (desc_idx == 2u) {
                slen = usb_encode_string_desc_ascii(usb_product_name_for_personality(port->personality),
                                                    str_buf, sizeof(str_buf));
            } else if (desc_idx == 3u) {
                slen = usb_encode_string_desc_ascii("PL-VUSB-0001", str_buf, sizeof(str_buf));
            } else {
                port->urbs_stalled++;
                out_urb->urb_status = PL_CSTATUS_STALLED;
                return PL_CSTATUS_STALLED;
            }
            copy_len = usb_min_size(slen, max_in);
            if (copy_len > 0u && out_data) {
                memcpy(out_data, str_buf, copy_len);
            }
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            return PL_CSTATUS_OK;
        }
    }

    if (bmRequestType == 0x00u && bRequest == 0x09u) { /* SET_CONFIGURATION */
        port->configuration_value = (uint8_t)(wValue & 0xFFu);
        out_urb->actual_length = 0u;
        out_urb->urb_status = PL_CSTATUS_OK;
        return PL_CSTATUS_OK;
    }
    if (bmRequestType == 0x80u && bRequest == 0x08u) { /* GET_CONFIGURATION */
        if (max_in >= 1u && out_data) {
            out_data[0] = port->configuration_value;
            out_urb->actual_length = 1u;
        }
        out_urb->urb_status = PL_CSTATUS_OK;
        return PL_CSTATUS_OK;
    }
    if (bmRequestType == 0x01u && bRequest == 0x0Bu) { /* SET_INTERFACE */
        port->interface_alt_setting = (uint8_t)(wValue & 0xFFu);
        out_urb->actual_length = 0u;
        out_urb->urb_status = PL_CSTATUS_OK;
        return PL_CSTATUS_OK;
    }
    if ((bmRequestType == 0x80u || bmRequestType == 0x81u || bmRequestType == 0x82u) &&
        bRequest == 0x00u) { /* GET_STATUS */
        uint16_t status_bits = 0u;
        if (bmRequestType == 0x82u) {
            PlVUsbEndpointState* ep = usb_find_ep(port, (uint8_t)(wIndex & 0xFFu));
            if (!ep) {
                port->urbs_stalled++;
                out_urb->urb_status = PL_CSTATUS_STALLED;
                return PL_CSTATUS_STALLED;
            }
            status_bits = ep->stalled ? 0x0001u : 0x0000u;
        } else if (bmRequestType == 0x80u) {
            status_bits = 0x0001u; /* Self-powered */
        }
        if (max_in >= 2u && out_data) {
            pl_le16_write(out_data, status_bits);
            out_urb->actual_length = 2u;
        }
        out_urb->urb_status = PL_CSTATUS_OK;
        return PL_CSTATUS_OK;
    }
    if (bmRequestType == 0x02u && bRequest == 0x01u && wValue == 0x0000u) {
        /* CLEAR_FEATURE(ENDPOINT_HALT) */
        PlVUsbEndpointState* ep = usb_find_ep(port, (uint8_t)(wIndex & 0xFFu));
        if (!ep) {
            port->urbs_stalled++;
            out_urb->urb_status = PL_CSTATUS_STALLED;
            return PL_CSTATUS_STALLED;
        }
        ep->stalled = false;
        out_urb->actual_length = 0u;
        out_urb->urb_status = PL_CSTATUS_OK;
        return PL_CSTATUS_OK;
    }
    if (bmRequestType == 0x02u && bRequest == 0x03u && wValue == 0x0000u) {
        /* SET_FEATURE(ENDPOINT_HALT) */
        PlVUsbEndpointState* ep = usb_find_ep(port, (uint8_t)(wIndex & 0xFFu));
        if (!ep) {
            port->urbs_stalled++;
            out_urb->urb_status = PL_CSTATUS_STALLED;
            return PL_CSTATUS_STALLED;
        }
        ep->stalled = true;
        out_urb->actual_length = 0u;
        out_urb->urb_status = PL_CSTATUS_OK;
        return PL_CSTATUS_OK;
    }

    /* Unsupported control request stalls EP0 */
    port->urbs_stalled++;
    out_urb->actual_length = 0u;
    out_urb->urb_status = PL_CSTATUS_STALLED;
    return PL_CSTATUS_STALLED;
}

/* --- Unified URB Submission (Control, Bulk 64B Full-Speed, Interrupt) --- */

PlContractStatus pl_vusb_port_submit_urb(PlVUsbPortState* port,
                                         const PlUsbUrbHeader* req_urb,
                                         const uint8_t* req_data,
                                         size_t req_data_len,
                                         PlUsbUrbHeader* out_urb,
                                         uint8_t* out_data,
                                         size_t out_data_cap) {
    PlVUsbEndpointState* ep;
    bool is_in;

    if (!port || !req_urb || !out_urb) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (out_data_cap > 0u && !out_data) {
        return PL_CSTATUS_INVALID_ARG;
    }
    if (!port->attached) {
        return PL_CSTATUS_DEVICE_REMOVED;
    }

    *out_urb = *req_urb;
    out_urb->actual_length = 0u;
    out_urb->urb_status = PL_CSTATUS_OK;
    out_urb->reserved = 0u;

    port->urbs_submitted++;

    if (req_urb->transfer_type == (uint8_t)PL_USB_XFER_CONTROL) {
        PlContractStatus st = usb_handle_control_urb(port, req_urb, req_data, req_data_len,
                                                     out_urb, out_data, out_data_cap);
        port->urbs_completed++;
        return st;
    }

    ep = usb_find_ep(port, req_urb->endpoint_address);
    if (!ep) {
        out_urb->urb_status = PL_CSTATUS_NOT_FOUND;
        return PL_CSTATUS_NOT_FOUND;
    }
    if (ep->transfer_type != req_urb->transfer_type) {
        out_urb->urb_status = PL_CSTATUS_INVALID_ARG;
        return PL_CSTATUS_INVALID_ARG;
    }
    if (ep->stalled) {
        port->urbs_stalled++;
        out_urb->urb_status = PL_CSTATUS_STALLED;
        port->urbs_completed++;
        return PL_CSTATUS_STALLED;
    }

    is_in = ((req_urb->endpoint_address & 0x80u) != 0u);

    if (req_urb->transfer_type == (uint8_t)PL_USB_XFER_BULK) {
        uint16_t mps = (ep->max_packet_size > 0u) ? ep->max_packet_size : PL_VUSB_FS_BULK_MPS;
        if (!is_in) {
            /* Bulk OUT: slice into 64-byte full-speed packets */
            size_t total = (size_t)req_urb->transfer_length;
            size_t offset = 0u;
            if (total > req_data_len || (total > 0u && !req_data)) {
                out_urb->urb_status = PL_CSTATUS_BUFFER_TOO_SMALL;
                return PL_CSTATUS_BUFFER_TOO_SMALL;
            }
            if (total == 0u) {
                /* Zero-Length Packet (ZLP) */
                ep->packets_transferred++;
            }
            while (offset < total) {
                size_t chunk = usb_min_size(total - offset, (size_t)mps);
                size_t pushed = usb_ring_push(port->bulk_out_ring, &port->bulk_out_head,
                                              &port->bulk_out_count, req_data + offset, chunk);
                if (port->bulk_loopback && pushed > 0u) {
                    (void)usb_ring_push(port->bulk_in_ring, &port->bulk_in_head,
                                        &port->bulk_in_count, req_data + offset, pushed);
                }
                offset += pushed;
                ep->packets_transferred++;
                ep->bytes_transferred += pushed;
                if (pushed < chunk) {
                    break;
                }
            }
            out_urb->actual_length = (uint32_t)offset;
            out_urb->urb_status = (offset == total) ? PL_CSTATUS_OK : PL_CSTATUS_NO_MEMORY;
            port->urbs_completed++;
            return (PlContractStatus)out_urb->urb_status;
        } else {
            /* Bulk IN: pop up to requested transfer_length in 64-byte full-speed packets */
            size_t want = usb_min_size((size_t)req_urb->transfer_length, out_data_cap);
            size_t offset = 0u;
            if (port->fault_short_packet && want > 1u && port->bulk_in_count > 1u) {
                size_t short_cap = (size_t)mps / 4u;
                if (short_cap == 0u) short_cap = 1u;
                if (want > short_cap) want = short_cap;
            }
            while (offset < want && port->bulk_in_count > 0u) {
                size_t chunk = usb_min_size(want - offset, (size_t)mps);
                size_t popped = usb_ring_pop(port->bulk_in_ring, &port->bulk_in_tail,
                                             &port->bulk_in_count, out_data + offset, chunk);
                if (popped == 0u) {
                    break;
                }
                offset += popped;
                ep->packets_transferred++;
                ep->bytes_transferred += popped;
                if (popped < (size_t)mps) {
                    /* USB full-speed short packet terminates the Bulk IN transfer */
                    break;
                }
            }
            out_urb->actual_length = (uint32_t)offset;
            out_urb->urb_status = PL_CSTATUS_OK;
            port->urbs_completed++;
            return PL_CSTATUS_OK;
        }
    }

    if (req_urb->transfer_type == (uint8_t)PL_USB_XFER_INTERRUPT) {
        uint16_t mps = (ep->max_packet_size > 0u) ? ep->max_packet_size : 64u;
        if (!is_in) {
            size_t want = usb_min_size((size_t)req_urb->transfer_length, (size_t)mps);
            if (want > req_data_len || (want > 0u && !req_data)) {
                out_urb->urb_status = PL_CSTATUS_BUFFER_TOO_SMALL;
                return PL_CSTATUS_BUFFER_TOO_SMALL;
            }
            if (want > sizeof(port->intr_out_buf)) {
                want = sizeof(port->intr_out_buf);
            }
            if (want > 0u) {
                memcpy(port->intr_out_buf, req_data, want);
            }
            port->intr_out_len = want;
            if (port->bulk_loopback) {
                if (want > 0u) {
                    memcpy(port->intr_in_buf, req_data, want);
                }
                port->intr_in_len = want;
                port->intr_in_ready = true;
            }
            ep->packets_transferred++;
            ep->bytes_transferred += want;
            out_urb->actual_length = (uint32_t)want;
            out_urb->urb_status = PL_CSTATUS_OK;
            port->urbs_completed++;
            return PL_CSTATUS_OK;
        } else {
            if (!port->intr_in_ready) {
                out_urb->actual_length = 0u;
                out_urb->urb_status = PL_CSTATUS_TIMEOUT;
                port->urbs_completed++;
                return PL_CSTATUS_TIMEOUT;
            }
            size_t copy_len = usb_min_size(usb_min_size(port->intr_in_len, (size_t)req_urb->transfer_length),
                                           usb_min_size((size_t)mps, out_data_cap));
            if (copy_len > 0u && out_data) {
                memcpy(out_data, port->intr_in_buf, copy_len);
            }
            port->intr_in_ready = false;
            port->intr_in_len = 0u;
            ep->packets_transferred++;
            ep->bytes_transferred += copy_len;
            out_urb->actual_length = (uint32_t)copy_len;
            out_urb->urb_status = PL_CSTATUS_OK;
            port->urbs_completed++;
            return PL_CSTATUS_OK;
        }
    }

    out_urb->urb_status = PL_CSTATUS_UNSUPPORTED_OP;
    return PL_CSTATUS_UNSUPPORTED_OP;
}

/* --- Canonical PLK1 Wire Frame Handler --- */

PlContractStatus pl_vusb_controller_handle_frame(PlVUsbControllerState* ctrl,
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
    uint8_t* reply_buf = NULL;
    size_t reply_len = 0u;

    if (!ctrl || !in_frame || !out_frame || !out_written) {
        return PL_CSTATUS_INVALID_ARG;
    }
    reply_buf = ctrl->scratch_reply;
    *out_written = 0u;

    vst = pl_contract_validate_frame(in_frame, in_len, &req, &payload, &payload_len);
    if (vst != PL_CSTATUS_OK) {
        return vst;
    }

    pl_contract_header_init(&resp, req.family_id, req.op_code, req.request_id, req.session_id, req.device_id);
    resp.flags = PL_CFLAG_RESPONSE;
    resp.event_seq = ++ctrl->event_seq;

    /* Enforce stale device_generation rejection for device-scoped operations (except re-attach) */
    if (req.device_id != 0u &&
        !(req.family_id == PL_FAMILY_USB && req.op_code == PL_USB_OP_ATTACH_DEVICE)) {
        PlVUsbPortState* target = pl_vusb_controller_find_port_by_device(ctrl, req.device_id);
        if (target) {
            resp.device_generation = target->generation;
            if (req.device_generation != 0u && req.device_generation != target->generation) {
                return PL_CSTATUS_DEVICE_REMOVED;
            }
            if (!target->attached && target->surprise_detached) {
                return PL_CSTATUS_DEVICE_REMOVED;
            }
        }
    }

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
                    server_h.fidelity_level = 4u; /* V4: UdeCx Virtual USB Host Controller */
                    server_h.capability_mask = PL_CCAP_USB | PL_CCAP_FAULT_INJECT;
                    st2 = pl_contract_negotiate(&client_h, &server_h, &neg);
                    if (st2 == PL_CSTATUS_OK) {
                        st2 = pl_hello_encode(&neg, reply_buf, PL_VUSB_MAX_REPLY_BYTES);
                        if (st2 == PL_CSTATUS_OK) {
                            reply_len = PL_HELLO_PAYLOAD_SIZE;
                        }
                    }
                }
                resp.status = st2;
                break;
            }
            case PL_OP_PING: {
                size_t echo_len = usb_min_size(payload_len, PL_VUSB_MAX_REPLY_BYTES);
                if (echo_len > 0u && payload) {
                    memcpy(reply_buf, payload, echo_len);
                }
                reply_len = echo_len;
                resp.status = PL_CSTATUS_OK;
                break;
            }
            case PL_OP_CANCEL: {
                PlCancelPayload cancel;
                PlContractStatus st2 = pl_cancel_decode(payload, payload_len, &cancel);
                if (st2 == PL_CSTATUS_OK) {
                    ctrl->cancelled_requests++;
                }
                resp.status = st2;
                break;
            }
            case PL_OP_DEVICE_REMOVE: {
                uint32_t new_gen = 0u;
                PlContractStatus st2 = pl_vusb_controller_detach_device(ctrl, req.device_id, true, &new_gen);
                resp.device_generation = new_gen;
                resp.status = st2;
                break;
            }
            case PL_OP_FAULT_INJECT: {
                PlFaultInjectPayload fi;
                PlContractStatus st2 = pl_fault_inject_decode(payload, payload_len, &fi);
                if (st2 != PL_CSTATUS_OK) {
                    resp.status = st2;
                    break;
                }
                PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(ctrl, req.device_id);
                if (!port || !port->attached) {
                    resp.status = PL_CSTATUS_NOT_FOUND;
                    break;
                }
                bool enable = (fi.probability_ppm > 0u);
                switch ((PlVUsbFaultCode)fi.fault_code) {
                    case PL_VUSB_FAULT_NONE:
                        port->fault_malformed_descriptor = false;
                        port->fault_soft_reset_stall = false;
                        port->fault_short_packet = false;
                        resp.status = PL_CSTATUS_OK;
                        break;
                    case PL_VUSB_FAULT_MALFORMED_DESCRIPTOR:
                        port->fault_malformed_descriptor = enable;
                        resp.status = PL_CSTATUS_OK;
                        break;
                    case PL_VUSB_FAULT_SOFT_RESET_STALL:
                        port->fault_soft_reset_stall = enable;
                        resp.status = PL_CSTATUS_OK;
                        break;
                    case PL_VUSB_FAULT_BULK_STALL:
                        resp.status = pl_vusb_port_set_stall(port, (uint8_t)(fi.flags & 0xFFu), enable);
                        break;
                    case PL_VUSB_FAULT_SHORT_PACKET:
                        port->fault_short_packet = enable;
                        resp.status = PL_CSTATUS_OK;
                        break;
                    case PL_VUSB_FAULT_SURPRISE_DETACH: {
                        uint32_t new_gen = 0u;
                        resp.status = pl_vusb_controller_detach_device(ctrl, req.device_id, true, &new_gen);
                        resp.device_generation = new_gen;
                        break;
                    }
                    default:
                        resp.status = PL_CSTATUS_INVALID_ARG;
                        break;
                }
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else if (req.family_id == PL_FAMILY_USB) {
        switch (req.op_code) {
            case PL_USB_OP_ATTACH_DEVICE: {
                PlVUsbAttachPayload ap;
                PlContractStatus st2 = pl_vusb_attach_payload_decode(payload, payload_len, &ap);
                if (st2 != PL_CSTATUS_OK) {
                    resp.status = st2;
                    break;
                }
                const uint8_t* custom_dev = NULL;
                const uint8_t* custom_cfg = NULL;
                size_t needed = PL_VUSB_ATTACH_PAYLOAD_SIZE;
                if (!pl_checked_add_size(needed, (size_t)ap.dev_desc_len, &needed) ||
                    !pl_checked_add_size(needed, (size_t)ap.cfg_desc_len, &needed)) {
                    resp.status = PL_CSTATUS_OVERFLOW;
                    break;
                }
                if (payload_len < needed) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                    break;
                }
                if (ap.dev_desc_len > 0u) {
                    custom_dev = payload + PL_VUSB_ATTACH_PAYLOAD_SIZE;
                }
                if (ap.cfg_desc_len > 0u) {
                    custom_cfg = payload + PL_VUSB_ATTACH_PAYLOAD_SIZE + ap.dev_desc_len;
                }
                uint8_t assigned_port = 0u;
                uint32_t assigned_gen = 0u;
                st2 = pl_vusb_controller_attach_port(ctrl, req.device_id, &ap,
                                                     custom_dev, custom_cfg,
                                                     &assigned_port, &assigned_gen);
                resp.status = st2;
                if (st2 == PL_CSTATUS_OK) {
                    PlVUsbPortState* attached = &ctrl->ports[assigned_port - 1u];
                    resp.device_generation = assigned_gen;
                    reply_buf[0] = assigned_port;
                    reply_buf[1] = (uint8_t)attached->personality;
                    pl_le16_write(reply_buf + 2u, attached->vid);
                    pl_le16_write(reply_buf + 4u, attached->pid);
                    pl_le16_write(reply_buf + 6u, 0u);
                    reply_len = 8u;
                }
                break;
            }
            case PL_USB_OP_DETACH_DEVICE: {
                bool surprise = true;
                if (payload_len >= 4u && payload) {
                    surprise = ((pl_le32_read(payload) & PL_VUSB_DETACH_FLAG_SURPRISE) != 0u);
                }
                uint32_t new_gen = 0u;
                PlContractStatus st2 = pl_vusb_controller_detach_device(ctrl, req.device_id, surprise, &new_gen);
                resp.device_generation = new_gen;
                resp.status = st2;
                break;
            }
            case PL_USB_OP_SUBMIT_URB: {
                PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(ctrl, req.device_id);
                if (!port || !port->attached) {
                    resp.status = PL_CSTATUS_DEVICE_REMOVED;
                    break;
                }
                PlUsbUrbHeader req_urb, out_urb;
                PlContractStatus st2 = pl_usb_urb_header_decode(payload, payload_len, &req_urb);
                if (st2 != PL_CSTATUS_OK) {
                    resp.status = st2;
                    break;
                }
                bool returns_data =
                    (req_urb.transfer_type == (uint8_t)PL_USB_XFER_CONTROL &&
                     (req_urb.setup_packet[0] & 0x80u) != 0u) ||
                    (req_urb.transfer_type != (uint8_t)PL_USB_XFER_CONTROL &&
                     (req_urb.endpoint_address & 0x80u) != 0u);
                size_t expected_in_bytes = 0u;
                if (returns_data) {
                    if (req_urb.transfer_type == (uint8_t)PL_USB_XFER_BULK) {
                        size_t want = usb_min_size((size_t)req_urb.transfer_length, PL_VUSB_MAX_URB_DATA);
                        expected_in_bytes = usb_min_size(want, port->bulk_in_count);
                    } else if (req_urb.transfer_type == (uint8_t)PL_USB_XFER_INTERRUPT && port->intr_in_ready) {
                        size_t want = usb_min_size((size_t)req_urb.transfer_length, PL_VUSB_MAX_URB_DATA);
                        expected_in_bytes = usb_min_size(want, port->intr_in_len);
                    }
                }
                /* Check caller output capacity BEFORE popping bulk/interrupt IN rings so undersized buffers lose zero bytes */
                if (out_cap < PL_CONTRACT_HEADER_SIZE + PL_USB_URB_HEADER_SIZE + expected_in_bytes) {
                    return PL_CSTATUS_BUFFER_TOO_SMALL;
                }
                const uint8_t* urb_data = (payload_len > PL_USB_URB_HEADER_SIZE)
                                        ? (payload + PL_USB_URB_HEADER_SIZE)
                                        : NULL;
                size_t urb_data_len = payload_len - PL_USB_URB_HEADER_SIZE;
                st2 = pl_vusb_port_submit_urb(port, &req_urb, urb_data, urb_data_len,
                                              &out_urb,
                                              reply_buf + PL_USB_URB_HEADER_SIZE,
                                              PL_VUSB_MAX_URB_DATA);
                resp.device_generation = port->generation;
                resp.status = st2;
                if (pl_usb_urb_header_encode(&out_urb, reply_buf, PL_VUSB_MAX_REPLY_BYTES) == PL_CSTATUS_OK) {
                    reply_len = PL_USB_URB_HEADER_SIZE + (returns_data ? (size_t)out_urb.actual_length : 0u);
                }
                break;
            }
            case PL_USB_OP_COMPLETE_URB: {
                /* Broker injects IN completion payload into port Bulk/Interrupt IN queue */
                PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(ctrl, req.device_id);
                if (!port || !port->attached) {
                    resp.status = PL_CSTATUS_DEVICE_REMOVED;
                    break;
                }
                PlUsbUrbHeader comp_urb;
                PlContractStatus st2 = pl_usb_urb_header_decode(payload, payload_len, &comp_urb);
                if (st2 != PL_CSTATUS_OK) {
                    resp.status = st2;
                    break;
                }
                const uint8_t* in_data = (payload_len > PL_USB_URB_HEADER_SIZE)
                                       ? (payload + PL_USB_URB_HEADER_SIZE)
                                       : NULL;
                size_t in_data_len = payload_len - PL_USB_URB_HEADER_SIZE;
                if (comp_urb.urb_status == PL_CSTATUS_STALLED) {
                    resp.status = pl_vusb_port_set_stall(port, comp_urb.endpoint_address, true);
                } else if (comp_urb.transfer_type == (uint8_t)PL_USB_XFER_BULK) {
                    size_t pushed = usb_ring_push(port->bulk_in_ring, &port->bulk_in_head,
                                                  &port->bulk_in_count, in_data, in_data_len);
                    resp.status = (pushed == in_data_len) ? PL_CSTATUS_OK : PL_CSTATUS_NO_MEMORY;
                } else if (comp_urb.transfer_type == (uint8_t)PL_USB_XFER_INTERRUPT) {
                    size_t copy_len = usb_min_size(in_data_len, sizeof(port->intr_in_buf));
                    if (copy_len > 0u && in_data) {
                        memcpy(port->intr_in_buf, in_data, copy_len);
                    }
                    port->intr_in_len = copy_len;
                    port->intr_in_ready = true;
                    resp.status = PL_CSTATUS_OK;
                } else {
                    resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                }
                resp.device_generation = port->generation;
                break;
            }
            case PL_USB_OP_SET_STALL:
            case PL_USB_OP_CLEAR_STALL: {
                PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(ctrl, req.device_id);
                if (!port || !port->attached) {
                    resp.status = PL_CSTATUS_DEVICE_REMOVED;
                    break;
                }
                if (payload_len < 1u || !payload) {
                    resp.status = PL_CSTATUS_BUFFER_TOO_SMALL;
                    break;
                }
                resp.device_generation = port->generation;
                resp.status = pl_vusb_port_set_stall(port, payload[0],
                                                     req.op_code == PL_USB_OP_SET_STALL);
                break;
            }
            case PL_USB_OP_BUS_RESET: {
                PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(ctrl, req.device_id);
                if (!port || !port->attached) {
                    resp.status = PL_CSTATUS_DEVICE_REMOVED;
                    break;
                }
                resp.status = pl_vusb_port_bus_reset(ctrl, port);
                resp.device_generation = port->generation;
                break;
            }
            default:
                resp.status = PL_CSTATUS_UNSUPPORTED_OP;
                break;
        }
    } else {
        resp.status = PL_CSTATUS_UNSUPPORTED_OP;
    }

    ctrl->completed_frames++;
    return pl_contract_encode_frame(&resp, reply_buf, reply_len, out_frame, out_cap, out_written);
}

#if defined(PL_BUILD_WDK_KMDF)
/*
 * Windows KMDF + UdeCx Virtual USB Host Controller Entry Points.
 * Compiled when WDK 10.0.26100+ with UdeCx 1.1 is installed (`PL_BUILD_WDK_KMDF`).
 *
 * IRQL & Security Invariants:
 *   - Control device enforces restrictive SDDL `D:P(A;;GA;;;SY)(A;;GA;;;BA)`.
 *   - All allocations touched at DISPATCH_LEVEL use `NonPagedPoolNx` (never executable pool).
 *   - Spinlocks are NEVER held across `WdfRequestCompleteWithInformation` or `UdecxUrbComplete*`.
 */
#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>
#include <usb.h>
#include <usbdlib.h>
#include <wdfusb.h>
#include <udecx.h>
#include <initguid.h>

/* {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E03} — PL_GUID_VUSB_STR */
DEFINE_GUID(GUID_DEVINTERFACE_PL_VUSB_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x03u);

#define PL_VUSB_POOL_TAG 0x62737556UL /* 'Vusb' */

typedef struct _PL_VUSB_CONTROLLER_WDF_CTX {
    WDFSPINLOCK            Lock;
    PlVUsbControllerState* Core;
    UDECXUSBDEVICE         PortDevices[PL_VUSB_MAX_PORTS];
} PL_VUSB_CONTROLLER_WDF_CTX, *PPL_VUSB_CONTROLLER_WDF_CTX;

typedef struct _PL_VUSB_EP_WDF_CTX {
    WDFDEVICE ControllerDevice;
    uint8_t   PortIndex;
    uint8_t   EndpointAddress;
    uint8_t   TransferType;
} PL_VUSB_EP_WDF_CTX, *PPL_VUSB_EP_WDF_CTX;

typedef struct _PL_VUSB_EP_QUEUE_CTX {
    WDFDEVICE ControllerDevice;
    uint8_t   PortIndex;
    uint8_t   EndpointAddress;
    uint8_t   TransferType;
} PL_VUSB_EP_QUEUE_CTX, *PPL_VUSB_EP_QUEUE_CTX;

typedef struct _PL_VUSB_UDE_DEV_CTX {
    WDFDEVICE        ControllerDevice;
    uint8_t          PortIndex;
    UDECXUSBENDPOINT Endpoints[PL_VUSB_MAX_EP_SLOTS];
} PL_VUSB_UDE_DEV_CTX, *PPL_VUSB_UDE_DEV_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VUSB_CONTROLLER_WDF_CTX, PlVUsbGetControllerCtx)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VUSB_EP_WDF_CTX, PlVUsbGetEpCtx)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VUSB_EP_QUEUE_CTX, PlVUsbGetEpQueueCtx)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PL_VUSB_UDE_DEV_CTX, PlVUsbGetUdeDevCtx)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtControllerCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtCtlIoDeviceControl;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL PlVUsbEvtEndpointIoInternalDeviceControl;
static EVT_UDECX_USB_ENDPOINT_RESET EvtUdecxUsbEndpointReset;
static EVT_UDECX_USB_DEVICE_DEFAULT_ENDPOINT_ADD EvtUsbDeviceDefaultEndpointAdd;
static EVT_UDECX_USB_DEVICE_ENDPOINT_ADD EvtUsbDeviceEndpointAdd;
static EVT_UDECX_USB_DEVICE_ENDPOINTS_CONFIGURE EvtUsbDeviceEndpointsConfigure;
static EVT_UDECX_WDF_DEVICE_QUERY_USB_CAPABILITY EvtUdecxWdfDeviceQueryUsbCapability;
static EVT_UDECX_WDF_DEVICE_RESET EvtUdecxWdfDeviceReset;

_Use_decl_annotations_
static VOID EvtUdecxUsbEndpointReset(UDECXUSBENDPOINT UdecxUsbEndpoint, WDFREQUEST Request) {
    PPL_VUSB_EP_WDF_CTX epCtx = PlVUsbGetEpCtx(UdecxUsbEndpoint);
    PPL_VUSB_CONTROLLER_WDF_CTX ctrlCtx = PlVUsbGetControllerCtx(epCtx->ControllerDevice);

    WdfSpinLockAcquire(ctrlCtx->Lock);
    if (ctrlCtx->Core != NULL && epCtx->PortIndex >= 1u && epCtx->PortIndex <= PL_VUSB_MAX_PORTS) {
        (void)pl_vusb_port_set_stall(&ctrlCtx->Core->ports[epCtx->PortIndex - 1u],
                                     epCtx->EndpointAddress, false);
    }
    WdfSpinLockRelease(ctrlCtx->Lock);

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID PlVUsbEvtEndpointIoInternalDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                                     size_t OutputBufferLength, size_t InputBufferLength,
                                                     ULONG IoControlCode) {
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(IoControlCode);

    PPL_VUSB_EP_QUEUE_CTX qCtx = PlVUsbGetEpQueueCtx(Queue);
    PPL_VUSB_CONTROLLER_WDF_CTX ctrlCtx = PlVUsbGetControllerCtx(qCtx->ControllerDevice);

    PlUsbUrbHeader reqUrb;
    PlUsbUrbHeader outUrb;
    PUCHAR transferBuf = NULL;
    ULONG transferLen = 0u;
    WDF_USB_CONTROL_SETUP_PACKET setupPkt;
    PlContractStatus cst = PL_CSTATUS_INVALID_ARG;
    NTSTATUS ntStatus = STATUS_SUCCESS;

    memset(&reqUrb, 0, sizeof(reqUrb));
    memset(&outUrb, 0, sizeof(outUrb));
    reqUrb.endpoint_address = qCtx->EndpointAddress;
    reqUrb.transfer_type = qCtx->TransferType;

    if (qCtx->TransferType == (uint8_t)PL_USB_XFER_CONTROL) {
        ntStatus = UdecxUrbRetrieveControlSetupPacket(Request, &setupPkt);
        if (NT_SUCCESS(ntStatus)) {
            memcpy(reqUrb.setup_packet, setupPkt.Generic.Bytes, 8u);
        }
    }
    if (!NT_SUCCESS(UdecxUrbRetrieveBuffer(Request, &transferBuf, &transferLen)) || !transferBuf) {
        transferBuf = NULL;
        transferLen = 0u;
    }
    reqUrb.transfer_length = (transferLen <= PL_VUSB_MAX_URB_DATA) ? transferLen : PL_VUSB_MAX_URB_DATA;

    if (NT_SUCCESS(ntStatus) && qCtx->PortIndex >= 1u && qCtx->PortIndex <= PL_VUSB_MAX_PORTS) {
        WdfSpinLockAcquire(ctrlCtx->Lock);
        if (ctrlCtx->Core != NULL) {
            cst = pl_vusb_port_submit_urb(&ctrlCtx->Core->ports[qCtx->PortIndex - 1u],
                                          &reqUrb,
                                          transferBuf, (size_t)reqUrb.transfer_length,
                                          &outUrb,
                                          transferBuf, (size_t)reqUrb.transfer_length);
        } else {
            cst = PL_CSTATUS_DEVICE_REMOVED;
        }
        WdfSpinLockRelease(ctrlCtx->Lock);
    }

    UdecxUrbSetBytesCompleted(Request, outUrb.actual_length);
    if (cst == PL_CSTATUS_OK) {
        UdecxUrbCompleteWithNtStatus(Request, STATUS_SUCCESS);
    } else if (cst == PL_CSTATUS_STALLED) {
        UdecxUrbComplete(Request, USBD_STATUS_STALL_PID);
    } else if (cst == PL_CSTATUS_DEVICE_REMOVED) {
        UdecxUrbCompleteWithNtStatus(Request, STATUS_DEVICE_REMOVED);
    } else {
        UdecxUrbCompleteWithNtStatus(Request, STATUS_UNSUCCESSFUL);
    }
}

static NTSTATUS PlVUsbCreateAndAttachEndpoint(WDFDEVICE ControllerDevice,
                                              UDECXUSBDEVICE UdeDevice,
                                              uint8_t PortIndex,
                                              uint8_t EndpointAddress,
                                              uint8_t TransferType,
                                              PUDECXUSBENDPOINT_INIT* EpInitInOut) {
    PPL_VUSB_UDE_DEV_CTX devCtx = PlVUsbGetUdeDevCtx(UdeDevice);
    UDECX_USB_ENDPOINT_CALLBACKS epCbs;
    WDF_OBJECT_ATTRIBUTES epAttrs;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_IO_QUEUE_CONFIG qCfg;
    UDECXUSBENDPOINT epObj = NULL;
    WDFQUEUE epQueue = NULL;
    PPL_VUSB_EP_WDF_CTX epCtx;
    PPL_VUSB_EP_QUEUE_CTX qCtx;
    size_t slot = usb_ep_slot_index(EndpointAddress);
    NTSTATUS status;

    if (!EpInitInOut || !*EpInitInOut || slot >= PL_VUSB_MAX_EP_SLOTS) {
        return STATUS_INVALID_PARAMETER;
    }

    UdecxUsbEndpointInitSetEndpointAddress(*EpInitInOut, EndpointAddress);
    UDECX_USB_ENDPOINT_CALLBACKS_INIT(&epCbs, EvtUdecxUsbEndpointReset);
    UdecxUsbEndpointInitSetCallbacks(*EpInitInOut, &epCbs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&epAttrs, PL_VUSB_EP_WDF_CTX);
    status = UdecxUsbEndpointCreate(EpInitInOut, &epAttrs, &epObj);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    epCtx = PlVUsbGetEpCtx(epObj);
    epCtx->ControllerDevice = ControllerDevice;
    epCtx->PortIndex = PortIndex;
    epCtx->EndpointAddress = EndpointAddress;
    epCtx->TransferType = TransferType;

    WDF_IO_QUEUE_CONFIG_INIT(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoInternalDeviceControl = PlVUsbEvtEndpointIoInternalDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, PL_VUSB_EP_QUEUE_CTX);
    qAttrs.ParentObject = epObj;

    status = WdfIoQueueCreate(ControllerDevice, &qCfg, &qAttrs, &epQueue);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(epObj);
        return status;
    }

    qCtx = PlVUsbGetEpQueueCtx(epQueue);
    qCtx->ControllerDevice = ControllerDevice;
    qCtx->PortIndex = PortIndex;
    qCtx->EndpointAddress = EndpointAddress;
    qCtx->TransferType = TransferType;

    UdecxUsbEndpointSetWdfIoQueue(epObj, epQueue);
    devCtx->Endpoints[slot] = epObj;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS EvtUsbDeviceDefaultEndpointAdd(UDECXUSBDEVICE UdecxUsbDevice,
                                               PUDECXUSBENDPOINT_INIT UdecxEndpointInit) {
    PPL_VUSB_UDE_DEV_CTX devCtx = PlVUsbGetUdeDevCtx(UdecxUsbDevice);
    PUDECXUSBENDPOINT_INIT epInit = UdecxEndpointInit;
    return PlVUsbCreateAndAttachEndpoint(devCtx->ControllerDevice,
                                         UdecxUsbDevice,
                                         devCtx->PortIndex,
                                         0x00u,
                                         (uint8_t)PL_USB_XFER_CONTROL,
                                         &epInit);
}

_Use_decl_annotations_
static NTSTATUS EvtUsbDeviceEndpointAdd(UDECXUSBDEVICE UdecxUsbDevice,
                                        PUDECX_USB_ENDPOINT_INIT_AND_METADATA EndpointToCreate) {
    PPL_VUSB_UDE_DEV_CTX devCtx = PlVUsbGetUdeDevCtx(UdecxUsbDevice);
    PUSB_ENDPOINT_DESCRIPTOR epDesc;
    uint8_t epAddr;
    uint8_t xferType;

    if (!EndpointToCreate || !EndpointToCreate->EndpointDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }
    epDesc = EndpointToCreate->EndpointDescriptor;
    epAddr = epDesc->bEndpointAddress;
    xferType = (uint8_t)(epDesc->bmAttributes & 0x03u);

    return PlVUsbCreateAndAttachEndpoint(devCtx->ControllerDevice,
                                         UdecxUsbDevice,
                                         devCtx->PortIndex,
                                         epAddr,
                                         xferType,
                                         &EndpointToCreate->UdecxUsbEndpointInit);
}

_Use_decl_annotations_
static VOID EvtUsbDeviceEndpointsConfigure(UDECXUSBDEVICE UdecxUsbDevice,
                                           WDFREQUEST Request,
                                           PUDECX_ENDPOINTS_CONFIGURE_PARAMS Params) {
    PPL_VUSB_UDE_DEV_CTX devCtx = PlVUsbGetUdeDevCtx(UdecxUsbDevice);
    PPL_VUSB_CONTROLLER_WDF_CTX ctrlCtx = PlVUsbGetControllerCtx(devCtx->ControllerDevice);
    ULONG i;

    if (Params != NULL) {
        /* Release endpoints torn down by configuration/alternate-setting changes */
        for (i = 0u; i < Params->ReleasedEndpointsCount; ++i) {
            UDECXUSBENDPOINT relEp = Params->ReleasedEndpoints[i];
            if (relEp != NULL) {
                PPL_VUSB_EP_WDF_CTX epCtx = PlVUsbGetEpCtx(relEp);
                size_t slot = usb_ep_slot_index(epCtx->EndpointAddress);
                if (slot < PL_VUSB_MAX_EP_SLOTS && devCtx->Endpoints[slot] == relEp) {
                    devCtx->Endpoints[slot] = NULL;
                }
            }
        }

        WdfSpinLockAcquire(ctrlCtx->Lock);
        if (ctrlCtx->Core != NULL && devCtx->PortIndex >= 1u && devCtx->PortIndex <= PL_VUSB_MAX_PORTS) {
            PlVUsbPortState* port = &ctrlCtx->Core->ports[devCtx->PortIndex - 1u];
            if (Params->ConfigureType == UdecxEndpointsConfigureTypeDeviceConfigurationChange) {
                port->configuration_value = Params->NewConfigurationValue;
            } else if (Params->ConfigureType == UdecxEndpointsConfigureTypeInterfaceSettingChange) {
                port->interface_alt_setting = Params->NewInterfaceSetting;
            }
        }
        WdfSpinLockRelease(ctrlCtx->Lock);
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static NTSTATUS PlVUsbWdfPlugInPort(WDFDEVICE ControllerDevice, uint8_t PortIndex) {
    PPL_VUSB_CONTROLLER_WDF_CTX ctrlCtx = PlVUsbGetControllerCtx(ControllerDevice);
    uint8_t devDescCopy[18];
    uint8_t cfgDescCopy[PL_VUSB_MAX_CONFIG_DESC];
    size_t cfgDescLen = 0u;
    PUDECXUSBDEVICE_INIT devInit = NULL;
    UDECXUSBDEVICE udeDevice = NULL;
    UDECX_USB_DEVICE_STATE_CHANGE_CALLBACKS stateCbs;
    UDECX_USB_DEVICE_PLUG_IN_OPTIONS plugInOpts;
    WDF_OBJECT_ATTRIBUTES devAttrs;
    PPL_VUSB_UDE_DEV_CTX devCtx;
    NTSTATUS status;

    WdfSpinLockAcquire(ctrlCtx->Lock);
    if (ctrlCtx->Core == NULL || PortIndex < 1u || PortIndex > PL_VUSB_MAX_PORTS ||
        !ctrlCtx->Core->ports[PortIndex - 1u].attached) {
        WdfSpinLockRelease(ctrlCtx->Lock);
        return STATUS_INVALID_PARAMETER;
    }
    memcpy(devDescCopy, ctrlCtx->Core->ports[PortIndex - 1u].device_desc, sizeof(devDescCopy));
    cfgDescLen = ctrlCtx->Core->ports[PortIndex - 1u].config_desc_len;
    if (cfgDescLen > sizeof(cfgDescCopy)) {
        cfgDescLen = sizeof(cfgDescCopy);
    }
    memcpy(cfgDescCopy, ctrlCtx->Core->ports[PortIndex - 1u].config_desc, cfgDescLen);
    WdfSpinLockRelease(ctrlCtx->Lock);

    devInit = UdecxUsbDeviceInitAllocate(ControllerDevice);
    if (!devInit) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UdecxUsbDeviceInitSetSpeed(devInit, UdecxUsbFullSpeed);
    UdecxUsbDeviceInitSetEndpointsType(devInit, UdecxEndpointTypeDynamic);

    UDECX_USB_DEVICE_CALLBACKS_INIT(&stateCbs);
    stateCbs.EvtUsbDeviceDefaultEndpointAdd = EvtUsbDeviceDefaultEndpointAdd;
    stateCbs.EvtUsbDeviceEndpointAdd = EvtUsbDeviceEndpointAdd;
    stateCbs.EvtUsbDeviceEndpointsConfigure = EvtUsbDeviceEndpointsConfigure;
    UdecxUsbDeviceInitSetStateChangeCallbacks(devInit, &stateCbs);

    status = UdecxUsbDeviceInitAddDescriptor(devInit, devDescCopy, (USHORT)sizeof(devDescCopy));
    if (NT_SUCCESS(status)) {
        status = UdecxUsbDeviceInitAddDescriptor(devInit, cfgDescCopy, (USHORT)cfgDescLen);
    }
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, PL_VUSB_UDE_DEV_CTX);
        status = UdecxUsbDeviceCreate(&devInit, &devAttrs, &udeDevice);
    }
    if (!NT_SUCCESS(status)) {
        if (devInit) UdecxUsbDeviceInitFree(devInit);
        return status;
    }

    devCtx = PlVUsbGetUdeDevCtx(udeDevice);
    memset(devCtx, 0, sizeof(*devCtx));
    devCtx->ControllerDevice = ControllerDevice;
    devCtx->PortIndex = PortIndex;

    UDECX_USB_DEVICE_PLUG_IN_OPTIONS_INIT(&plugInOpts);
    plugInOpts.Usb20PortNumber = PortIndex;
    status = UdecxUsbDevicePlugIn(udeDevice, &plugInOpts);
    if (NT_SUCCESS(status)) {
        WdfSpinLockAcquire(ctrlCtx->Lock);
        ctrlCtx->PortDevices[PortIndex - 1u] = udeDevice;
        WdfSpinLockRelease(ctrlCtx->Lock);
    } else {
        WdfObjectDelete(udeDevice);
    }
    return status;
}

static VOID PlVUsbWdfPlugOutPort(WDFDEVICE ControllerDevice, uint8_t PortIndex) {
    PPL_VUSB_CONTROLLER_WDF_CTX ctrlCtx = PlVUsbGetControllerCtx(ControllerDevice);
    UDECXUSBDEVICE udeDevice = NULL;

    if (ctrlCtx->Lock == NULL || PortIndex < 1u || PortIndex > PL_VUSB_MAX_PORTS) {
        return;
    }

    WdfSpinLockAcquire(ctrlCtx->Lock);
    udeDevice = ctrlCtx->PortDevices[PortIndex - 1u];
    ctrlCtx->PortDevices[PortIndex - 1u] = NULL;
    WdfSpinLockRelease(ctrlCtx->Lock);

    if (udeDevice != NULL) {
        /* UdecxUsbDevicePlugOutAndDelete must run outside spinlock */
        (void)UdecxUsbDevicePlugOutAndDelete(udeDevice);
    }
}

_Use_decl_annotations_
static VOID EvtControllerCleanup(WDFOBJECT DeviceObject) {
    WDFDEVICE device = (WDFDEVICE)DeviceObject;
    PPL_VUSB_CONTROLLER_WDF_CTX ctx = PlVUsbGetControllerCtx(device);
    PlVUsbControllerState* coreToFree = NULL;
    uint8_t portIdx;
    for (portIdx = 1u; portIdx <= PL_VUSB_MAX_PORTS; ++portIdx) {
        PlVUsbWdfPlugOutPort(device, portIdx);
    }
    if (ctx->Lock != NULL) {
        WdfSpinLockAcquire(ctx->Lock);
        coreToFree = ctx->Core;
        ctx->Core = NULL;
        WdfSpinLockRelease(ctx->Lock);
    } else {
        coreToFree = ctx->Core;
        ctx->Core = NULL;
    }
    if (coreToFree != NULL) {
        ExFreePoolWithTag(coreToFree, PL_VUSB_POOL_TAG);
    }
}

_Use_decl_annotations_
static NTSTATUS EvtUdecxWdfDeviceQueryUsbCapability(WDFDEVICE UdecxWdfDevice,
                                                   PGUID CapabilityType,
                                                   ULONG OutputBufferLength,
                                                   PVOID OutputBuffer,
                                                   PULONG ResultLength) {
    UNREFERENCED_PARAMETER(UdecxWdfDevice);
    UNREFERENCED_PARAMETER(CapabilityType);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(OutputBuffer);
    if (ResultLength) *ResultLength = 0u;
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID EvtUdecxWdfDeviceReset(WDFDEVICE UdecxWdfDevice) {
    PPL_VUSB_CONTROLLER_WDF_CTX ctx = PlVUsbGetControllerCtx(UdecxWdfDevice);
    size_t i;
    WdfSpinLockAcquire(ctx->Lock);
    if (ctx->Core != NULL) {
        for (i = 0u; i < PL_VUSB_MAX_PORTS; ++i) {
            if (ctx->Core->ports[i].attached) {
                (void)pl_vusb_port_bus_reset(ctx->Core, &ctx->Core->ports[i]);
            }
        }
    }
    WdfSpinLockRelease(ctx->Lock);
    UdecxWdfDeviceResetComplete(UdecxWdfDevice);
}

_Use_decl_annotations_
static VOID EvtCtlIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                  size_t OutputBufferLength, size_t InputBufferLength,
                                  ULONG IoControlCode) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PPL_VUSB_CONTROLLER_WDF_CTX ctx = PlVUsbGetControllerCtx(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0u;

    if (IoControlCode == IOCTL_PL_TRANSACT) {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        PlContractHeader reqHdr;
        PlContractHeader respHdr;
        bool reqHdrOk = false;
        bool isDetachOp = false;
        uint8_t preDetachPort = 0u;
        uint8_t plugPort = 0u;
        uint8_t unplugPort = 0u;

        status = WdfRequestRetrieveInputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, PL_CONTRACT_HEADER_SIZE, &outBuf, NULL);
        }
        if (NT_SUCCESS(status)) {
            PlContractStatus cst;

            /*
             * METHOD_BUFFERED aliasing invariant: inBuf == outBuf (single SystemBuffer).
             * Decode the incoming request header BEFORE pl_vusb_controller_handle_frame
             * overwrites outBuf with the response frame.
             */
            reqHdrOk = (pl_contract_decode_header((const uint8_t*)inBuf, InputBufferLength, &reqHdr) == PL_CSTATUS_OK);
            isDetachOp = reqHdrOk &&
                ((reqHdr.family_id == PL_FAMILY_USB && reqHdr.op_code == PL_USB_OP_DETACH_DEVICE) ||
                 (reqHdr.family_id == PL_FAMILY_CONTROL && reqHdr.op_code == PL_OP_DEVICE_REMOVE));

            WdfSpinLockAcquire(ctx->Lock);
            if (ctx->Core == NULL) {
                cst = PL_CSTATUS_DEVICE_REMOVED;
            } else {
                if (isDetachOp && reqHdr.device_id != 0u) {
                    PlVUsbPortState* target = pl_vusb_controller_find_port_by_device(ctx->Core, reqHdr.device_id);
                    if (target && target->attached) {
                        preDetachPort = target->port_index;
                    }
                }

                cst = pl_vusb_controller_handle_frame(ctx->Core,
                                                      (const uint8_t*)inBuf, InputBufferLength,
                                                      (uint8_t*)outBuf, OutputBufferLength,
                                                      &bytesReturned);

                if (cst == PL_CSTATUS_OK && reqHdrOk &&
                    pl_contract_decode_header((const uint8_t*)outBuf, bytesReturned, &respHdr) == PL_CSTATUS_OK &&
                    respHdr.status == PL_CSTATUS_OK) {
                    if (reqHdr.family_id == PL_FAMILY_USB &&
                        reqHdr.op_code == PL_USB_OP_ATTACH_DEVICE &&
                        bytesReturned >= PL_CONTRACT_HEADER_SIZE + 1u) {
                        plugPort = ((const uint8_t*)outBuf)[PL_CONTRACT_HEADER_SIZE];
                    } else if (isDetachOp && preDetachPort >= 1u && preDetachPort <= PL_VUSB_MAX_PORTS) {
                        unplugPort = preDetachPort;
                    }
                }
            }
            WdfSpinLockRelease(ctx->Lock);

            if (plugPort >= 1u && plugPort <= PL_VUSB_MAX_PORTS) {
                (void)PlVUsbWdfPlugInPort(device, plugPort);
            }
            if (unplugPort >= 1u && unplugPort <= PL_VUSB_MAX_PORTS) {
                PlVUsbWdfPlugOutPort(device, unplugPort);
            }
            status = (cst == PL_CSTATUS_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        }
    } else if (UdecxWdfDeviceTryHandleUserIoctl(device, Request)) {
        return;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

_Use_decl_annotations_
static NTSTATUS EvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    UNREFERENCED_PARAMETER(Driver);
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device = NULL;
    UDECX_WDF_DEVICE_CONFIG udeCfg;
    WDF_IO_QUEUE_CONFIG qCfg;
    PPL_VUSB_CONTROLLER_WDF_CTX ctx;
    PlVUsbControllerState* core = NULL;
    NTSTATUS status;

    status = UdecxInitializeWdfDeviceInit(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Unnamed UdeCx PnP FDO inherits HKR,,Security,,"D:P(A;;GA;;;SY)(A;;GA;;;BA)"
     * from [PlVUsb_Security_AddReg] in pl_vusb.inf; calling WdfDeviceInitAssignSDDLString
     * on an unnamed FDO fails PnP add with CM_PROB_FAILED_ADD (STATUS_INVALID_SECURITY_DESCR).
     */

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PL_VUSB_CONTROLLER_WDF_CTX);
    attrs.EvtCleanupCallback = EvtControllerCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = PlVUsbGetControllerCtx(device);
    ctx->Lock = NULL;
    ctx->Core = NULL;
    memset(ctx->PortDevices, 0, sizeof(ctx->PortDevices));
    core = (PlVUsbControllerState*)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PlVUsbControllerState), PL_VUSB_POOL_TAG);
    if (core == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(core, 0, sizeof(*core));
    pl_vusb_controller_init(core, 1u);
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

    UDECX_WDF_DEVICE_CONFIG_INIT(&udeCfg, EvtUdecxWdfDeviceQueryUsbCapability);
    udeCfg.NumberOfUsb20Ports = PL_VUSB_MAX_PORTS;
    udeCfg.NumberOfUsb30Ports = 1u;
    udeCfg.ResetAction = UdecxWdfDeviceResetActionResetWdfDevice;
    udeCfg.EvtUdecxWdfDeviceReset = EvtUdecxWdfDeviceReset;
    status = UdecxWdfDeviceAddUsbDeviceEmulation(device, &udeCfg);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_PL_VUSB_CTL, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.PowerManaged = WdfFalse;
    qCfg.EvtIoDeviceControl = EvtCtlIoDeviceControl;
    return WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDriverDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
#endif /* PL_BUILD_WDK_KMDF */
