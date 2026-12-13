# PeripheralLink-Virtualization (`v0.1.1`)

**Pre-1.0 virtual peripheral laboratory: Linux V3 PTY serial & isolated `netns`/`veth` tooling, in-process C11 driver-core state machines, `/W4 /WX` WDK-compiled Windows drivers (with hosted `pl_vserial` startup, hosted `pl_vhid` load, and `pl_vhid` loaded in a Windows Server 2025 KVM guest under Driver Verifier; `pl_vnet` and `pl_vusb` never loaded), preflighted Linux V4 kernel-module scripts, and a QEMU QMP orchestrator**, sharing the canonical freestanding C11 [`PeripheralLink-Contract`](https://github.com/mkduncan/PeripheralLink-Contract) (`v0.1.1`, `PLK1` wire major `1`) with [`PeripheralLink`](https://github.com/mkduncan/PeripheralLink).

> **Pre-1.0 Status Notice (Read First):**
> - **Runnable & verified on `main` CI today:** Linux V3 virtual serial PTY bridge (`pl_pty_bridge.cpp`), two-namespace Linux `veth` helper (`linux/network/pl_net_virt.sh` `demo` & `netem` + `scripts/verify_linux_v3.sh`), user-mode C11 unit tests of the driver state-machine cores (`virt_serial_net_cores`, `virt_usb_hid_cores`), mock-QMP client tests (`virt_qemu_qmp`), Clang 19 ASan + fatal UBSan + `fuzz_virt_cores` (`60s` push & `10m` weekly), **`linux-guest-rig.yml` (`48895555592`)** booting KVM guests (`--force-9p`, guest `dmesg` KVM check, Ubuntu 6.8 generic via `virtme-ng`, Ubuntu 24.04 cloud image over SSH, and PGP-verified Linux `6.12.121` with `KASAN`+`UBSAN`+`lockdep`) that run project tests + `pl_pty_bridge` and load/unload mainline in-tree modules (`dummy_hcd`, `libcomposite`, `usb_f_printer`, `usb_f_ss_lb`, `uhid`, `hci_vhci`, `mac80211_hwsim`, `usbip`), **`windows-driver-rig.yml` (`48895555545`)** running MSBuild `.vcxproj` (`Release|x64`, `/W4 /WX`, MSVC `/analyze` `0` warnings), `stampinf`, `InfVerif /v /u`, `Inf2Cat`, `signtool verify /v /pa`, CodeQL (`mustfix.qls` 31 rules / `0` findings, `recommended.qls` 106 rules / `0` findings), and hosted `windows-2025` load tests against NuGet WDK `10.0.26100.6584` (`KMDF 1.33`, `UMDF 2.33`, `UdeCx 1.1`, `NetAdapterCx 2.5`) with job-local throwaway certificates (discarded on exit), and **`windows-guest-rig.yml` (`49046030416`)** booting an air-gapped Windows Server 2025 Evaluation KVM guest (`Build 26100` Desktop Experience; `osslsigncode`-verified ISO, ephemeral in-guest throwaway certificate, zero Microsoft/certificate artifacts uploaded, delete-on-exit) with persistent Driver Verifier. See [`docs/VERIFICATION.md`](docs/VERIFICATION.md).
> - **Windows WDF driver load & functional status:** On the hosted `windows-2025` runner (which boots with `TESTSIGNING` on), `pl_vserial` installed via `pnputil` and started (`problem_number=0`, `48899355819`), but its Contract `HELLO` handshake still fails (`hello_err=4294967291`, `-5` `PL_CSTATUS_UNSUPPORTED_OP`) so no data has passed yet. `pl_vhid.sys` was test-signed with a throwaway certificate and loaded on a hosted `windows-2025` runner (`48899355819`; handshake and one input report accepted; Driver Verifier attached after load, counting nothing) and in a Windows Server 2025 Evaluation KVM guest under Driver Verifier (`0x001209bb`, `MODULE: pl_vhid.sys (load: 1 / unload: 1)`, `7/7/7` Special Pool allocations, `0` bugchecks/minidumps, CI run `49046030416`), enumerating `HID\HID_DEVICE_SYSTEM_VHF` and passing `HELLO` + `SUBMIT_INPUT`, with full HID client report round-trip and remaining IOCTLs still open. `pl_vnet.sys` and `pl_vusb.sys` remain **never loaded**; `pl_vnet.c` still drains/drops TX/RX rings pending host datapath integration, and `pl_vusb.c` still completes URBs synchronously under a spinlock. Release archives ship **unsigned** binaries only.
> - **Linux V4 scripts & live QEMU project guests not yet run:** Although KVM guests in `linux-guest-rig.yml` (`48895555592`) run project C++ binaries + `pl_pty_bridge` and load/unload the in-tree Linux kernel modules cleanly, the three device scripts (`pl_usb_virt.sh`, `pl_bt_virt.sh`, `pl_wifi_virt.sh`) have not yet been executed inside the guest rig, and live QEMU orchestrator runs remain open.
> - **License:** [MIT License](LICENSE) (`SPDX: MIT`, Copyright (c) 2026 Michael Duncan). All current files in this repository are MIT-licensed; any future out-of-tree Linux kernel module (`.ko`) calling `EXPORT_SYMBOL_GPL` symbols must carry a separate `GPL-2.0-only` license.
> - **USB Test Identifiers:** Virtual USB devices use [pid.codes](https://pid.codes/1209/0001/) private test IDs (`VID 0x1209`, `PID 0x0001`–`0x000F`). These are **for private testing only, are not unique, and must not be redistributed on physical hardware**.
> - **Host Safety & Certification:** Never install test-signed drivers or modify host networking/Wi-Fi profiles on a daily-driver host. Zero WHQL/EV signing or hardware certification is claimed.

---

## Component Status & Honest Fidelity Table

| Component | Target Platform & Mechanism | Target Fidelity | Current Status & Achieved Fidelity |
|---|---|---|---|
| **Linux Virtual Serial PTY Bridge** (`linux/serial/pl_pty_bridge.cpp`) | Linux POSIX `/dev/ptmx` -> `/dev/pts/*` (5-command PLDL demo responder) | **V3** | **Runnable & verified live in CI & locally (Linux V3 PTY)** via `stty`, independent Python `termios`, and `pl-cli` — see [`docs/VERIFICATION.md`](docs/VERIFICATION.md) |
| **Linux Isolated Network Namespace / veth** (`linux/network/pl_net_virt.sh`, `scripts/verify_linux_v3.sh`) | Linux two-namespace `veth` (`ns_server` `198.51.100.1/24` <-> `ns_client` `198.51.100.2/24`, optional `tc netem`, never touches host routes) | **V3** | **Verified live in Linux CI & locally (Linux V3 two-namespace veth + netem)** — see [`docs/VERIFICATION.md`](docs/VERIFICATION.md) |
| **Windows UMDF2 Virtual Serial** (`windows/serial_umdf/pl_vserial.{h,c,inf}`) | Windows 10/11 UMDF 2.33 | **V3** | **MSBuild (`10.0.26100.6584`, UMDF `2.33`), `/analyze` (`0`), `InfVerif /v /u`, `Inf2Cat`, CodeQL (`0`), & hosted `windows-2025` node startup (`48895555545`, `TESTSIGNING` on); Contract `HELLO` handshake failed (`hello_err=4294967291`, no data passed)** |
| **Windows NetAdapterCx Virtual NIC** (`windows/net_netadaptercx/pl_vnet.{h,c,inf}`) | Windows 10/11 NetAdapterCx 2.5 (LAA MAC, never bridged) | **V3** | **MSBuild (`10.0.26100.6584`, KMDF `1.33` + NetAdapterCx `2.5`), `/analyze` (`0`), `InfVerif /v /u`, `Inf2Cat`, CodeQL (`0`), & C11 core unit-tested; never loaded (`pl_vnet.c` packet path drops queued frames, host datapath & Driver Verifier open)** |
| **Windows KMDF UdeCx Virtual USB Controller** (`windows/usb_udecx/pl_vusb.{h,c,inf}`) | Windows 10/11 KMDF UdeCx 1.1 (pid.codes `0x1209:0x0001`–`0x000F`) | **V4** | **MSBuild (`10.0.26100.6584`, KMDF `1.33` + UdeCx `1.1`), `/analyze` (`0`), `InfVerif /v /u`, `Inf2Cat`, CodeQL (`0`), & C11 core unit-tested; never loaded (broker URB forwarding, OS descriptors & Driver Verifier open)** |
| **Windows KMDF VHF Virtual HID** (`windows/hid_vhf/pl_vhid.{h,c,inf}`) | Windows 10/11 Virtual HID Framework (**target V3 only, NOT USB emulation**) | **V3** | **MSBuild (`10.0.26100.6584`, KMDF `1.33` + VHF), `/analyze` (`0`), `InfVerif /v /u`, `Inf2Cat`, `signtool verify /v /pa`, CodeQL (`0`), C11 core unit-tested; test-signed with a throwaway certificate and loaded on hosted `windows-2025` (`48899355819`; handshake and one input report accepted; Driver Verifier attached after load, counting nothing) and in a Windows Server 2025 Evaluation KVM guest under Driver Verifier (`0x001209bb`, `load: 1 / unload: 1`, `7/7/7` Special Pool, `49046030416`), enumerating `HID\HID_DEVICE_SYSTEM_VHF` & passing `HELLO` + `SUBMIT_INPUT` (`V3` not yet achieved: HID client report round-trip & remaining IOCTLs open)** |
| **Linux USB Gadget / ConfigFS / USB-IP / UHID** (`linux/usb/pl_usb_virt.sh`) | Mainline Linux `dummy_hcd`, ConfigFS, `usbip-vhci`, `/dev/uhid` | **V4** | **In-tree modules load/unload cleanly inside KVM guest rig (`48895555592`, incl. `6.12.121` KASAN+UBSAN+lockdep); `pl_usb_virt.sh` not yet executed in-guest** |
| **Linux Virtual Bluetooth HCI** (`linux/bluetooth/pl_bt_virt.sh`) | Mainline Linux `hci_vhci` (`/dev/vhci`) + BlueZ `btvirt` + `btmon` | **V4** | **`hci_vhci` loads/unloads cleanly inside KVM guest rig (`48895555592`); `pl_bt_virt.sh` not yet executed in-guest** |
| **Linux Virtual Wi-Fi** (`linux/wifi/pl_wifi_virt.sh`) | Mainline Linux `mac80211_hwsim` + `hostapd` + `wpa_supplicant` in isolated namespaces | **V4** | **`mac80211_hwsim` loads/unloads cleanly inside KVM guest rig (`48895555592`); `pl_wifi_virt.sh` not yet executed in-guest** |
| **Windows Native BT & Wi-Fi Research** (`windows/bt_wifi_experimental/README.md`) | BTHXDDIs / WDI / WiFiCx design notes | **V4** | **Experimental / Design notes only** (no Windows code; use Linux V4 VM or SDK V1/V2 simulation) |
| **QEMU QMP Orchestrator & Guest Recipe** (`qemu/pl_qemu_orchestrator.{hpp,cpp}`, `qemu/scripts/build_guest_image.sh`) | Cross-platform C++23 QMP client & guest image script | **V4** | **Mock-QMP client unit/loopback tested (`V2` mock only); QEMU/KVM runs in CI guest rigs (`linux-guest-rig.yml`, `windows-guest-rig.yml`), while live `pl_qemu_orchestrator` guest execution remains open (note real QEMU ISA hot-plug limits)** |

---

## Build & Local Verification (Hardware-Free, Standard User)

### 1. In-Process Driver-Core & Mock-QMP Tests (Windows `x64` & Linux `x86_64`, No Drivers or Admin Needed)
```powershell
cmake -S . -B build/msvc-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/msvc-x64 -j 4
ctest --test-dir build/msvc-x64 --output-on-failure
```
Runs 3 CTest suites (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`). These test the platform-independent C11 state machines and the QMP client against a local mock QMP server; they do **not** install or load Windows WDF drivers. Recorded runs cover GitHub Actions CI (`windows-2025` MSVC `19.52` + Microsoft NuGet WDK `10.0.26100.6584` MSBuild `.vcxproj` `/W4 /WX`, `/analyze`, `InfVerif /v /u`, `Inf2Cat`, `signtool verify /v /pa`, CodeQL, hosted `pl_vserial` startup, and hosted `pl_vhid` load where handshake and one input report succeeded and Driver Verifier attached after load counted nothing; `windows-guest-rig.yml` air-gapped Server 2025 Evaluation KVM guest loading `pl_vhid` across reboot under Persistent Driver Verifier `0x001209bb`; `ubuntu-24.04` GCC `13.3` + live V3 PTY & two-namespace `pl_net_virt.sh`; `ubuntu-24.04` Clang 19 ASan + fatal UBSan + `fuzz_virt_cores`; `linux-guest-rig.yml` KVM guests running project tests + `pl_pty_bridge` and loading mainline modules) and local Windows `x64` / WSL2 Linux `x86_64` runs; `32-bit x86`, `macOS`, `ARM64`, `pl_vnet`/`pl_vusb` loading, and device-script guest execution have **not** been run.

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
