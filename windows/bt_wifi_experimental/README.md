# Windows Native Bluetooth & Wi-Fi Virtual Controller Research (Experimental)

**Status:** `experimental` (native Windows host controller virtualization) / `blocked` on stock developer hosts without WDK + disposable test-signing VM  
**Scope:** Experimental Windows Bluetooth & Wi-Fi virtualization feasibility research.  
**Supported Today:** V2 user-mode simulation on Windows (`PeripheralLink` Simulation Engine) and V4 controller virtualization inside Linux / QEMU guests (`linux/bluetooth/pl_bt_virt.sh`, `linux/wifi/pl_wifi_virt.sh`, `qemu/pl_qemu_orchestrator`).

---

## 1. Honest Summary & Platform Parity Statement

Platform capabilities are documented independently without claiming parity where underlying operating systems do not expose equivalent APIs.

Mainline Linux ships two audited, in-tree software virtual radio subsystems (`hci_vhci` at `/dev/vhci` for Bluetooth Classic + Low Energy, currently **V3** until traffic crosses in this repo's rig, and `mac80211_hwsim` for 802.11 Wi-Fi, **V4**) that allow user-mode tools (`btvirt`, `hostapd`, `wpa_supplicant`) to exercise the native OS Bluetooth and WLAN stacks with zero custom kernel code.

Stock Windows 10 and Windows 11 ship **no equivalent public in-box software radio simulator** for either Bluetooth HCI or IEEE 802.11 PHY/MAC emulation. Implementing native Windows V4 virtual controllers requires custom KMDF kernel-mode transport or miniport drivers, WDK + HLK/WHQL-class signing barriers, and substantial in-kernel state machines. Native Windows Bluetooth and Wi-Fi controller virtualization is therefore scoped as **time-boxed experimental research** with clear, supported V4 (Linux/QEMU) and V2 (user-mode) alternatives.

| Capability | Windows Native Host | Linux / QEMU Guest (V4) | User-Mode Sim (V2) |
|---|---|---|---|
| Bluetooth Classic (RFCOMM/SPP) + LE (GATT) | **Experimental / Blocked** (no in-box virtual HCI; requires custom BTHX KMDF or UdeCx USB-HCI bridge) | **V3** via `hci_vhci` + BlueZ (`linux/bluetooth/pl_bt_virt.sh`) | **Verified V2** (`PeripheralLink` BT/GATT + Wi-Fi Provisioning Service model) |
| Wi-Fi (802.11 scan, WPA2/WPA3 auth, roaming) | **Experimental / Blocked** (no in-box virtual PHY; requires custom WiFiCx/WDI KMDF miniport) | **V4** via `mac80211_hwsim` + `hostapd` + `wpa_supplicant` (`linux/wifi/pl_wifi_virt.sh`) | **Verified V2** (`PeripheralLink` Wi-Fi state & provisioning model) |

---

## 2. Windows Native Bluetooth Virtualization Constraints

### 2.1 Public Windows Bluetooth Driver Architecture (`BTHXDDIs`)
Windows separates the core Bluetooth protocol stack (`bthport.sys`, `rfcomm.sys`, `bthleenum.sys`, `Microsoft.Bluetooth.Profiles.*`) from physical radio hardware via **Bluetooth HCI Transport Drivers** implementing the documented **BTHXDDIs** (`bthxddi.h`):

- A root-enumerated or bus-enumerated KMDF transport driver registers beneath `bthport.sys` and handles the `IOCTL_BTHX_*` control/data contract:
  - `IOCTL_BTHX_GET_VERSION` / `IOCTL_BTHX_SET_VERSION`
  - `IOCTL_BTHX_QUERY_CAPABILITIES` (declaring SCO/ACL packet limits, Classic + LE support)
  - `IOCTL_BTHX_WRITE_HCI` and `IOCTL_BTHX_READ_HCI` (`BTHX_HCI_READ_WRITE_CONTEXT` carrying HCI Command, ACL Data, SCO, and Event packets)
  - `IOCTL_BTHX_SET_POWER_STATE` / PnP surprise removal
- **Clarification on WDK samples:** Microsoft's public `BthEcho` sample demonstrates a *profile* driver above an existing Bluetooth radio, not a virtual Bluetooth controller. There is no turnkey in-box virtual HCI sample equivalent to Linux `/dev/vhci`.

### 2.2 Engineering, Security, and Signing Constraints
1. **Full HCI Controller State Machine Required:** Even if the KMDF BTHX transport driver stays minimal (forwarding `BTHX_HCI_READ_WRITE_CONTEXT` frames over `PeripheralLink-Contract` `PLK1` to a user-mode broker), `bthport.sys` expects strict compliance with Bluetooth Core Specification HCI initialization (`HCI_Reset`, `Read_Local_Supported_Features`, `Read_Local_Extended_Features`, `LE_Read_Buffer_Size`, `LE_Set_Event_Mask`, SSP / LE Secure Connections pairing events, and connection-handle lifecycle).
2. **Kernel Surface & IRQL Complexity:** `IOCTL_BTHX_READ_HCI` / `WRITE_HCI` cancellation, power transitions (D0/Dx), and surprise removal must be verified under Driver Verifier and WDF Verifier strictly inside disposable VMs.
3. **Code Signing Barrier:** Loading a custom KMDF Bluetooth transport driver on Windows 10/11 requires test-signing inside a disposable VM (Secure Boot disabled on VM only — **never** on a developer host) for development, and an EV certificate + Microsoft Hardware Dev Center attestation / WHQL HLK Bluetooth suite for production. PeripheralLink makes zero claim of WHQL/EV signing.
4. **BLE Security Caveat:** When testing BLE GATT-based Wi-Fi provisioning services, unauthenticated "Just Works" LE pairing exposes credentials traversing the GATT write channel to active MITM attacks. Any virtual controller or simulator must surface the negotiated pairing security level explicitly to callers and never mask unauthenticated links as authenticated.

### 2.3 Alternative Windows Research Path: Virtual USB Bluetooth Dongle over `pl_vusb_udecx`
Because `PeripheralLink-Virtualization` already specifies a KMDF **UdeCx** virtual USB host controller (`windows/usb_udecx/`), a promising lower-kernel-surface research path on Windows is attaching a virtual **USB Bluetooth HCI Class** device (`bDeviceClass = 0xE0`, `bDeviceSubClass = 0x01`, `bDeviceProtocol = 0x01`, pid.codes private test `VID 0x1209`, `PID 0x0008` — for private testing only, not unique, never for physical hardware redistribution) to the UdeCx controller so stock in-box **`bthusb.sys`** binds automatically without authoring a second KMDF BTHX transport driver.

Even with `bthusb.sys` reuse, this path remains **experimental** because it still requires:
- A complete user-mode HCI Classic + LE controller emulator behind UdeCx EP0 (HCI Commands), Interrupt IN (HCI Events), and Bulk IN/OUT (ACL Data);
- Disposable test-signing Windows VM execution with WDK + Driver Verifier;
- Incremental proof plan:
  1. Stage 1 — Adapter enumeration & HCI initialization under `bthusb.sys` / `bthport.sys`
  2. Stage 2 — Classic inquiry & LE advertisement scanning
  3. Stage 3 — Pairing, bonding, security-level reporting, and stale-bond replacement
  4. Stage 4 — RFCOMM/SPP and GATT characteristic read/write/notify data path

---

## 3. Windows Native Wi-Fi Virtualization Constraints

### 3.1 Public Windows WLAN Driver Architecture (`WDI` & `WiFiCx`)
Modern Windows 10/11 Wi-Fi adapters bind to `wlansvc` (Native Wi-Fi API) through one of two kernel driver models:

- **WDI (Windows Driver Interface):** NDIS 6.x WLAN miniport architecture introduced in Windows 10.
- **WiFiCx (Wi-Fi WDF Class Extension):** Modern Windows 11 model layered over KMDF + NetAdapterCx 2.x (`wificx.h`, `WifiDeviceInitConfig`, `WifiDeviceInitialize`, `EVT_WIFI_DEVICE_SEND_COMMAND`, `WIFI_ADAPTER_TX_DEMUX`), communicating via TLV-encoded WDI commands/tasks (`WDI_TASK_SCAN`, `WDI_TASK_CONNECT`, `WDI_TASK_ROAM`, `WDI_TASK_DISCONNECT`, `WDI_SET_ADD_CIPHER_KEYS`, `WDI_INDICATION_BSS_ENTRY_LIST`, `WDI_INDICATION_ASSOCIATION_RESULT`).

### 3.2 Why Native Windows Virtual Wi-Fi Is Not Built in This Release
1. **No In-Box Software 802.11 PHY Simulator:** Windows has no `mac80211_hwsim` equivalent. Stock WDK WiFiCx samples target hardware PCIe/SDIO skeletons rather than a virtual RF medium.
2. **Large 802.11 MLME & Crypto Integration Surface:** A virtual WiFiCx miniport must synthesize realistic BSS scan lists, 802.11 authentication/association state transitions, EAPOL 4-way handshake / SAE (WPA3) key installation, link quality/RSSI updates, and NetAdapterCx TX/RX 802.11/802.3 frame translation cleanly at `DISPATCH_LEVEL`.
3. **Host Wireless Safety:** Testing against the host's live `wlansvc` risks altering saved wireless profiles, triggering unwanted auto-connect transitions, or disrupting the host's active Wi-Fi session. Any future native WiFiCx experiment must run **strictly inside an isolated disposable Windows VM** with zero host Wi-Fi interfaces attached and synthetic test SSIDs only (e.g., `PL-Virtual-AP`).
4. **Signing & HLK Barrier:** Same EV + WHQL/HLK WLAN signing requirements as Bluetooth; zero production signing is claimed.

---

## 4. Recommended Fallback & Verification Paths (Available Now)

To verify Bluetooth and Wi-Fi client logic cleanly and truthfully without destabilizing a Windows host:

1. **V4 Hardware-Controller / Kernel-Stack Fidelity (QEMU + Linux Guest):**
   - Provision a minimal isolated Linux guest image using [`qemu/scripts/build_guest_image.sh`](../../qemu/scripts/build_guest_image.sh) with stock `hci_vhci` and `mac80211_hwsim` kernel modules.
   - Orchestrate the guest VM lifecycle, snapshots, and isolated networking (`-netdev user,restrict=on`) using [`qemu/pl_qemu_orchestrator.hpp`](../../qemu/pl_qemu_orchestrator.hpp).
   - Inside the guest, run [`linux/bluetooth/pl_bt_virt.sh`](../../linux/bluetooth/pl_bt_virt.sh) for genuine BlueZ Classic + LE HCI controllers + `btsnoop` capture, and [`linux/wifi/pl_wifi_virt.sh`](../../linux/wifi/pl_wifi_virt.sh) for isolated `PL-Virtual-AP` scanning, WPA2/WPA3 association, and auth-rejection testing.
2. **V2 Out-of-Process User-Mode Simulation (Native Windows Host, Zero Drivers):**
   - Use `PeripheralLink`'s user-mode simulation engine directly on Windows 10/11 to test RFCOMM/SPP sessions, BLE GATT attribute discovery/reads/writes/notifications, the BLE Wi-Fi Provisioning Service protobuf codec, stale bond replacement, RSSI variation, association rejection, and connection-loss recovery deterministically with zero elevation or driver installation.

---

## 5. Gate Criteria for Promoting Native Windows Experiments

Before writing production-targeted kernel code in this directory, every gate below must be satisfied inside an isolated, snapshot-capable Windows test-signing VM:

1. WDK for Windows 11 + Visual Studio + HLK/Driver Verifier available inside a disposable VM (never on the host).
2. Formal `PLK1` family op-codes verified with fuzzing and boundary checks in `PeripheralLink-Contract` for HCI H4 and 802.11 MLME frame forwarding.
3. Stage-by-stage verification record (enumeration -> scan -> pair/associate -> data path) with Driver Verifier (`Standard Settings` + `Special Pool` + `Force IRQL Checking` + `Deadlock Detection`) and WDF Verifier producing zero bugchecks or leaks.
