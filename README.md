# PeripheralLink-Virtualization (`v0.1.0`)

**Pre-1.0 virtual peripheral laboratory: Linux V3 PTY serial & isolated `netns`/`veth` tooling, in-process C11 driver-core state machines, preflighted Linux V4 kernel-module scripts, and a QEMU QMP orchestrator**, sharing the canonical freestanding C11 [`PeripheralLink-Contract`](https://github.com/mkduncan/PeripheralLink-Contract) (`v0.1.0`, `PLK1` wire major `1`) with [`PeripheralLink`](https://github.com/mkduncan/PeripheralLink).

> **Pre-1.0 Status Notice (Read First):**
> - **Runnable & verified in CI and locally today:** Linux V3 virtual serial PTY bridge (`pl_pty_bridge.cpp`), two-namespace Linux `veth` helper (`linux/network/pl_net_virt.sh` `demo` & `netem` + `scripts/verify_linux_v3.sh`), user-mode C11 unit tests of the driver state-machine cores (`virt_serial_net_cores`, `virt_usb_hid_cores`), mock-QMP client tests (`virt_qemu_qmp`), and **WDK object compilation** of all 4 WDF driver `.c` sources + `pl_contract_wire.c` under Microsoft NuGet WDK `10.0.28000.3231` in Windows CI. See [`docs/VERIFICATION.md`](docs/VERIFICATION.md).
> - **Windows WDF drivers are object-compiled only (NOT yet linked/signed/VM-tested):** While all 4 WDF driver `.c` sources (`pl_vserial.c` UMDF 2.35, `pl_vnet.c` NetAdapterCx 2.6, `pl_vusb.c` UdeCx 1.1, `pl_vhid.c` VHF) compile cleanly to `.obj` under NuGet WDK `10.0.28000.3231` in CI, they lack `.vcxproj` driver link definitions (no `.sys`/`.dll` binaries linked yet) and have **not** been validated with `InfVerif`, test-signing, or Driver Verifier inside a disposable Windows VM.
> - **Linux V4 kernel modules & live QEMU guests are BLOCKED:** `dummy_hcd`, `hci_vhci`, `mac80211_hwsim`, and live QEMU guest execution require a dedicated Linux/QEMU VM and have not been executed live.
> - **License:** [MIT License](LICENSE) (`SPDX: MIT`, Copyright (c) 2026 Michael Duncan). All current files in this repository are MIT-licensed; any future out-of-tree Linux kernel module (`.ko`) calling `EXPORT_SYMBOL_GPL` symbols must carry a separate `GPL-2.0-only` license.
> - **USB Test Identifiers:** Virtual USB devices use [pid.codes](https://pid.codes/1209/0001/) private test IDs (`VID 0x1209`, `PID 0x0001`–`0x000F`). These are **for private testing only, are not unique, and must not be redistributed on physical hardware**.
> - **Host Safety & Certification:** Never install test-signed drivers or modify host networking/Wi-Fi profiles on a daily-driver host. Zero WHQL/EV signing or hardware certification is claimed.

---

## Component Status & Honest Fidelity Table

| Component | Target Platform & Mechanism | Target Fidelity | Current Status & Achieved Fidelity |
|---|---|---|---|
| **Linux Virtual Serial PTY Bridge** (`linux/serial/pl_pty_bridge.cpp`) | Linux POSIX `/dev/ptmx` -> `/dev/pts/*` (5-command PLDL demo responder) | **V3** | **Runnable & verified live in CI & locally (Linux V3 PTY)** via `stty`, independent Python `termios`, and `pl-cli` — see [`docs/VERIFICATION.md`](docs/VERIFICATION.md) |
| **Linux Isolated Network Namespace / veth** (`linux/network/pl_net_virt.sh`, `scripts/verify_linux_v3.sh`) | Linux two-namespace `veth` (`ns_server` `198.51.100.1/24` <-> `ns_client` `198.51.100.2/24`, optional `tc netem`, never touches host routes) | **V3** | **Verified live in Linux CI & locally (Linux V3 two-namespace veth + netem)** — see [`docs/VERIFICATION.md`](docs/VERIFICATION.md) |
| **Windows UMDF2 Virtual Serial** (`windows/serial_umdf/pl_vserial.{h,c,inf}`) | Windows 10/11 UMDF 2.x | **V3** | **WDK `.obj` compiled in CI (`10.0.28000.3231` UMDF 2.35) + C11 core unit-tested; `.dll` link, `InfVerif` & VM runtime BLOCKED** |
| **Windows NetAdapterCx Virtual NIC** (`windows/net_netadaptercx/pl_vnet.{h,c,inf}`) | Windows 10/11 NetAdapterCx (LAA MAC, never bridged) | **V3** | **WDK `.obj` compiled in CI (`10.0.28000.3231` KMDF 1.35 + NetAdapterCx 2.6) + C11 core unit-tested; `.sys` link, data path & VM runtime BLOCKED** |
| **Windows KMDF UdeCx Virtual USB Controller** (`windows/usb_udecx/pl_vusb.{h,c,inf}`) | Windows 10/11 KMDF UdeCx (pid.codes `0x1209:0x0001`–`0x000F`) | **V4** | **WDK `.obj` compiled in CI (`10.0.28000.3231` KMDF 1.35 + UdeCx 1.1) + C11 core unit-tested; `.sys` link, broker forwarding & VM runtime BLOCKED** |
| **Windows KMDF VHF Virtual HID** (`windows/hid_vhf/pl_vhid.{h,c,inf}`) | Windows 10/11 Virtual HID Framework (**V3 only, NOT USB emulation**) | **V3** | **WDK `.obj` compiled in CI (`10.0.28000.3231` KMDF 1.35 + VHF) + C11 core unit-tested; `.sys` link, `InfVerif` & VM runtime BLOCKED** |
| **Linux USB Gadget / ConfigFS / USB-IP / UHID** (`linux/usb/pl_usb_virt.sh`) | Mainline Linux `dummy_hcd`, ConfigFS, `usbip-vhci`, `/dev/uhid` | **V4** | **BLOCKED on Linux VM** (shell syntax & read-only `preflight` exiting `3` verified locally) |
| **Linux Virtual Bluetooth HCI** (`linux/bluetooth/pl_bt_virt.sh`) | Mainline Linux `hci_vhci` (`/dev/vhci`) + BlueZ `btvirt` + `btmon` | **V4** | **BLOCKED on Linux VM** (shell syntax & read-only `preflight` exiting `3` verified locally) |
| **Linux Virtual Wi-Fi** (`linux/wifi/pl_wifi_virt.sh`) | Mainline Linux `mac80211_hwsim` + `hostapd` + `wpa_supplicant` in isolated namespaces | **V4** | **BLOCKED on Linux VM** (shell syntax & read-only `preflight` exiting `3` verified locally) |
| **Windows Native BT & Wi-Fi Research** (`windows/bt_wifi_experimental/README.md`) | BTHXDDIs / WDI / WiFiCx design notes | **V4** | **Experimental / Design notes only** (no Windows code; use Linux V4 VM or SDK V1/V2 simulation) |
| **QEMU QMP Orchestrator & Guest Recipe** (`qemu/pl_qemu_orchestrator.{hpp,cpp}`, `qemu/scripts/build_guest_image.sh`) | Cross-platform C++23 QMP client & guest image script | **V4** | **Mock-QMP client unit/loopback tested (`V2` mock only); live QEMU V4 guest boot BLOCKED** (QEMU absent; note real QEMU ISA hot-plug limits) |

---

## Build & Local Verification (Hardware-Free, Standard User)

### 1. In-Process Driver-Core & Mock-QMP Tests (Windows `x64` & Linux `x86_64`, No Drivers or Admin Needed)
```powershell
cmake -S . -B build/msvc-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/msvc-x64 -j 4
ctest --test-dir build/msvc-x64 --output-on-failure
```
Runs 3 CTest suites (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`). These test the platform-independent C11 state machines and the QMP client against a local mock QMP server; they do **not** link or load Windows WDF drivers. Recorded runs cover GitHub Actions CI (`windows-latest` MSVC `19.52` + Microsoft NuGet WDK `10.0.28000.3231` `.obj` compilation of all 4 WDF drivers & `pl_contract_wire.c`; `ubuntu-24.04` GCC `13.3` + live V3 PTY & two-namespace `pl_net_virt.sh`) and local Windows `x64` / WSL2 Linux `x86_64` runs; `32-bit x86`, `macOS`, `ARM64`, `.sys`/`.dll` driver linking, and VM driver loading have **not** been run.

### 2. Live Linux V3 Serial PTY & Cross-Namespace `veth` Verification (Linux / WSL2)
```bash
sh scripts/verify_linux_v3.sh
```
Compiles `pl_pty_bridge` and `pl-cli`, verifies a live Linux kernel PTY (`/dev/pts/*`) with `stty`, independent Python POSIX `termios`, and `pl-cli`, and verifies TCP traffic traversing a two-namespace Linux `veth` pair (`198.51.100.1/24` <-> `198.51.100.2/24`) without touching host routes.

### 3. Read-Only Linux Subsystem Preflight Checks (Safe on Any Host)
```bash
sh linux/usb/pl_usb_virt.sh preflight
sh linux/bluetooth/pl_bt_virt.sh preflight
sh linux/wifi/pl_wifi_virt.sh preflight
sh qemu/scripts/build_guest_image.sh preflight
```
Each script checks kernel/tool prerequisites without mutating the host and exits with code `3` when prerequisites are absent.

---

## Documentation & Verification Ledger

- Recorded CI and local verification runs and explicit blocked items: [`docs/VERIFICATION.md`](docs/VERIFICATION.md)
- Architecture & planned broker/driver design: [`docs/specs/virtualization-architecture.md`](docs/specs/virtualization-architecture.md)
- Dry-run Lab Provisioning Kit (not executed on host): [`lab-provisioning/README.md`](lab-provisioning/README.md)

## Authorship Disclosure

Designed and maintained by Michael Duncan (`mkduncan`) with AI engineering assistance for architecture drafting, C/C++/shell implementation, and test tooling. All verified results are backed strictly by reproducible CI and local runs recorded in [`docs/VERIFICATION.md`](docs/VERIFICATION.md).
