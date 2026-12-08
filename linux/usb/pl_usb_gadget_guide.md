# PeripheralLink-Virtualization — Linux USB Virtualization Guide

This guide documents native Linux USB virtualization using mainline kernel subsystems orchestrated by [`pl_usb_virt.sh`](pl_usb_virt.sh). Following `PeripheralLink-Virtualization` architecture principles, mainline Linux subsystems are used directly without out-of-tree USB kernel drivers.

---

## 1. Fidelity Matrix: V4 USB Bus Emulation vs. V3 Virtual HID

| Mechanism | Kernel Subsystems | Fidelity | OS Class Drivers Exercised | Use When |
|---|---|---|---|---|
| **`dummy_hcd` + USB Gadget ConfigFS** | `dummy_hcd`, `libcomposite`, `usb_f_printer`, `usb_f_acm`, `usb_f_hid` | **V4** | `usbcore`, `usblp`, `cdc_acm`, `usbhid` | Standard USB Printer, CDC-ACM, HID, or Composite verification with unmodified Linux clients |
| **`dummy_hcd` + FunctionFS (`ffs.usb0`)** | `dummy_hcd`, `libcomposite`, `usb_f_fs` | **V4** | `usbcore`, `usblp`, `usbfs` | Full control over EP0 setup packets (`GET_DEVICE_ID`, `GET_PORT_STATUS`, configurable `SOFT_RESET` STALL), endpoint STALLs, and malformed descriptors |
| **USB/IP Loopback (`usbipd` + `vhci-hcd`)** | `usbip_core`, `vhci-hcd` | **V4** | `usbcore` + stock class drivers | Attaching loopback USB/IP devices over `127.0.0.1` via `usbipd`/`usbip` (note: a `PLK1`-to-USB/IP user-mode bridge is planned work and not yet implemented) |
| **UHID (`/dev/uhid`)** | `uhid`, `hid-generic`, `hidraw` | **V3** | `hid-generic`, `hidraw` | Lightweight HID report-descriptor and report-exchange testing (**NOT** USB bus emulation; Linux counterpart to Windows VHF) |

> **Architectural Distinction:** `UHID` (`/dev/uhid`) is strictly **Fidelity V3** (virtual HID directly under `hid-generic`/`hidraw`). It does **not** exercise `usbcore`, USB descriptors, endpoints, or URB stalls. Use `dummy_hcd` or `vhci-hcd` whenever **Fidelity V4** USB-bus verification is needed.

---

## 2. Synthetic USB Identity Allocation

All Linux virtual USB gadgets use strictly synthetic identifiers (zero real vendor names or VIDs):

| Personality | `idVendor` | `idProduct` | ConfigFS Function(s) | Target Linux Driver / Node |
|---|---|---|---|---|
| Printer (`PL-REF-LP1`) | `0x1209` | `0x0001` | `functions/printer.usb0` | `usblp` (`/dev/usb/lp*`) + `/dev/g_printer0` |
| CDC-ACM (`PL-VCDC-01`) | `0x1209` | `0x0002` | `functions/acm.usb0` | `cdc_acm` (`/dev/ttyACM*`) + `/dev/ttyGS0` |
| USB HID (`PL-VHID-01`) | `0x1209` | `0x0003` | `functions/hid.usb0` | `usbhid` (`/dev/hidraw*`) + `/dev/hidg0` |
| FunctionFS (`PL-VBLK-01`) | `0x1209` | `0x0004` | `functions/ffs.usb0` | User-mode EP0/Bulk daemon at `/run/pl_vusb_ffs` |
| Composite (`PL-VCMP-01`) | `0x1209` | `0x0005` | `printer.usb0` + `acm.usb0` | `usblp` + `cdc_acm` simultaneously |

> **USB Test ID Notice:** `0x1209:0x0001`–`0x000F` are [pid.codes](https://pid.codes/1209/0001/) private test identifiers. They are **for private testing only, are not unique, and must not be redistributed on physical hardware**.

---

## 3. Kernel Prerequisites & Honest Environment Check

Required kernel options inside a disposable Linux VM (e.g. Debian/Ubuntu/Fedora LTS kernel `6.6+`):

- `CONFIG_CONFIGFS_FS=y`
- `CONFIG_USB_GADGET=y`
- `CONFIG_USB_DUMMY_HCD=m`
- `CONFIG_USB_LIBCOMPOSITE=m`
- `CONFIG_USB_CONFIGFS=m`
- `CONFIG_USB_CONFIGFS_F_PRINTER=y`
- `CONFIG_USB_CONFIGFS_ACM=y`
- `CONFIG_USB_CONFIGFS_F_HID=y`
- `CONFIG_USB_CONFIGFS_F_FS=y`
- Optional for USB/IP: `CONFIG_USBIP_CORE=m`, `CONFIG_USBIP_VHCI_HCD=m`
- Optional for V3 UHID: `CONFIG_UHID=m`

Run the non-destructive preflight first:

```sh
./linux/usb/pl_usb_virt.sh preflight
```

If executed without root privileges or on a stripped kernel (such as default WSL2 without `dummy_hcd`/`usb_f_printer`), `pl_usb_virt.sh` exits non-zero and reports each missing prerequisite explicitly.

---

## 4. Operating Procedures

### 4.1 Virtual USB Printer (`PL-REF-LP1`, `0x1209:0x0001`)

```sh
sudo ./linux/usb/pl_usb_virt.sh gadget-up printer
lsusb -d 1209:0001 -v
ls -l /dev/usb/lp* /dev/g_printer*
```

- Unmodified host clients open `/dev/usb/lp0` (via mainline `usblp.ko`) while a user-mode gadget responder services `/dev/g_printer0` (direct `PeripheralLink` simulator integration with `/dev/g_printer0` is planned work).
- Clean teardown:

```sh
sudo ./linux/usb/pl_usb_virt.sh gadget-down printer
```

### 4.2 CDC-ACM, HID, Composite, and FunctionFS Fault Injection

```sh
# CDC-ACM virtual USB serial (0x1209:0x0002)
sudo ./linux/usb/pl_usb_virt.sh gadget-up acm

# USB HID over dummy_hcd (V4, 0x1209:0x0003)
sudo ./linux/usb/pl_usb_virt.sh gadget-up hid

# Composite Printer + CDC-ACM (0x1209:0x0005)
sudo ./linux/usb/pl_usb_virt.sh gadget-up composite

# FunctionFS mount for custom EP0 SOFT_RESET STALL / descriptor faults (0x1209:0x0004)
sudo ./linux/usb/pl_usb_virt.sh gadget-up ffs
# User-mode broker writes USB descriptors + strings to /run/pl_vusb_ffs/ep0,
# then binds dummy_udc.0 to /sys/kernel/config/usb_gadget/pl_vusb_ffs/UDC.

# Tear down all PeripheralLink gadgets cleanly
sudo ./linux/usb/pl_usb_virt.sh gadget-down all
```

### 4.3 USB/IP Loopback Virtual Attachment (V4)

```sh
sudo ./linux/usb/pl_usb_virt.sh usbip-check
# Start a loopback-only USB/IP exporter bound strictly to 127.0.0.1:3240, then:
sudo ./linux/usb/pl_usb_virt.sh usbip-attach 127.0.0.1 1-1
sudo ./linux/usb/pl_usb_virt.sh usbip-detach 0
```

### 4.4 UHID Virtual HID Check (V3)

```sh
./linux/usb/pl_usb_virt.sh uhid-check
```

---

## 5. Safety & Isolation Rules

- Run USB gadget / USB/IP kernel orchestration strictly inside a **disposable Linux VM**.
- Never unbind or re-bind physical host USB devices (`usbip bind` must never target physical hardware).
- Restrict `/dev/uhid`, `/dev/g_printer*`, and `/run/pl_vusb_ffs` permissions to `root` or a dedicated `peripherallink` service group (`0660`), never world-writable.
