# PeripheralLink-Virtualization (`v0.1.1`)

**Pre-1.0 virtual peripheral laboratory: Linux V3 PTY serial & isolated `netns`/`veth` tooling, in-process C11 driver-core state machines, `/W4 /WX` WDK-compiled & unsigned linked Windows drivers (never loaded), preflighted Linux V4 kernel-module scripts, and a QEMU QMP orchestrator**, sharing the canonical freestanding C11 [`PeripheralLink-Contract`](https://github.com/mkduncan/PeripheralLink-Contract) (`v0.1.1`, `PLK1` wire major `1`) with [`PeripheralLink`](https://github.com/mkduncan/PeripheralLink).

> **Pre-1.0 Status Notice (Read First):**
> - **Runnable & verified in CI and locally today:** Linux V3 virtual serial PTY bridge (`pl_pty_bridge.cpp`), two-namespace Linux `veth` helper (`linux/network/pl_net_virt.sh` `demo` & `netem` + `scripts/verify_linux_v3.sh`), user-mode C11 unit tests of the driver state-machine cores (`virt_serial_net_cores`, `virt_usb_hid_cores`), mock-QMP client tests (`virt_qemu_qmp`), Clang 19 ASan + fatal UBSan + `fuzz_virt_cores` (60s push & 10m weekly), and **WDK `/W4 /WX` compilation & unsigned driver linking** of all 4 WDF drivers (`pl_vhid.sys`, `pl_vnet.sys`, `pl_vusb.sys` Native x64; `pl_vserial.dll` UMDF 2.35 x64) + `pl_contract_wire.c` under Microsoft NuGet WDK `10.0.28000.3231` in Windows CI. See [`docs/VERIFICATION.md`](docs/VERIFICATION.md).
> - **Windows WDF drivers are unsigned & NEVER loaded (VM verification blocked):** All 5 WDK `.c` files compile with `/W4 /WX` (0 errors) and link cleanly against NuGet WDK `10.0.28000.3231` into unsigned `.sys`/`.dll` binaries in CI, but they remain **unsigned and never loaded**: `.vcxproj` files, `InfVerif`, test-signing, Driver Verifier, `pl_vnet.c`'s host packet datapath (currently drains/drops queued TX/RX packets), and user-mode broker forwarding inside a disposable Windows VM remain open/blocked.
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
| **Windows UMDF2 Virtual Serial** (`windows/serial_umdf/pl_vserial.{h,c,inf}`) | Windows 10/11 UMDF 2.x | **V3** | **WDK `/W4 /WX` compiled + `pl_vserial.dll` linked unsigned in CI (`10.0.28000.3231` UMDF 2.35, never loaded) + C11 core unit-tested; `InfVerif` & VM runtime BLOCKED** |
| **Windows NetAdapterCx Virtual NIC** (`windows/net_netadaptercx/pl_vnet.{h,c,inf}`) | Windows 10/11 NetAdapterCx (LAA MAC, never bridged) | **V3** | **WDK `/W4 /WX` compiled (`NetTxQueueGetRingCollection`/`NetRxQueueGetRingCollection`) + `pl_vnet.sys` linked unsigned in CI (KMDF 1.35 + NetAdapterCx 2.6, never loaded) + C11 core unit-tested; `pl_vnet.c` packet path drops queued frames, host datapath & VM runtime BLOCKED** |
| **Windows KMDF UdeCx Virtual USB Controller** (`windows/usb_udecx/pl_vusb.{h,c,inf}`) | Windows 10/11 KMDF UdeCx (pid.codes `0x1209:0x0001`–`0x000F`) | **V4** | **WDK `/W4 /WX` compiled + `pl_vusb.sys` linked unsigned in CI (KMDF 1.35 + UdeCx 1.1, never loaded) + C11 core unit-tested; broker forwarding & VM runtime BLOCKED** |
| **Windows KMDF VHF Virtual HID** (`windows/hid_vhf/pl_vhid.{h,c,inf}`) | Windows 10/11 Virtual HID Framework (**V3 only, NOT USB emulation**) | **V3** | **WDK `/W4 /WX` compiled + `pl_vhid.sys` linked unsigned in CI (KMDF 1.35 + VHF, never loaded) + C11 core unit-tested; `InfVerif` & VM runtime BLOCKED** |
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
Runs 3 CTest suites (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`). These test the platform-independent C11 state machines and the QMP client against a local mock QMP server; they do **not** install or load Windows WDF drivers. Recorded runs cover GitHub Actions CI (`windows-2025` MSVC `19.52` + Microsoft NuGet WDK `10.0.28000.3231` `/W4 /WX` compile and unsigned link of `pl_vhid.sys`, `pl_vnet.sys`, `pl_vusb.sys`, and `pl_vserial.dll`; `ubuntu-24.04` GCC `13.3` + live V3 PTY & two-namespace `pl_net_virt.sh`; `ubuntu-24.04` Clang 19 ASan + fatal UBSan + `fuzz_virt_cores`) and local Windows `x64` / WSL2 Linux `x86_64` runs; `32-bit x86`, `macOS`, `ARM64`, and VM driver loading have **not** been run.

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
