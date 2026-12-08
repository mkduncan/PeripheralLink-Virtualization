# Verification Ledger — `PeripheralLink-Virtualization` (`v0.1.0`)

Every build, driver-core unit test, mock-QMP test, Linux V3 run, and preflight check cited for `PeripheralLink-Virtualization` is recorded below from clean, committed trees. Local runs replace cloud CI workflows.

**Host Machine:** Windows 10 Pro x64 (`Intel Core i5-1135G7`, 4C/8T) + WSL2 Ubuntu 26.04 LTS (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`).

---

## 1. Recorded Clean-Tree Verification Runs (`2026-12-07`)

| Run | Tree State | Command | Toolchain & Version | Machine / Env | Date | Duration | Counts (Pass / Fail / Skip) | Fidelity Established | Log Path (local, gitignored) |
|---|---|---|---|---|---|---|---|---|---|
| **MSVC x64 Release Driver-Core & Mock-QMP CTest** | Clean committed tree (`prepare-publication` pre-rebuild) | `cmake -S . -B build/msvc-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/msvc-x64 -j 4 && ctest --test-dir build/msvc-x64 --output-on-failure -j 2` | MSVC `19.51.36263` x64, CMake `4.4.4`, Ninja `1.13.2` | Windows 10 Pro x64 (`i5-1135G7`) | 2026-12-07 | CTest `0.26 s` | **3 / 0 / 0** (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`) | **Unit (in-process driver cores)** + **V2 Mock-QMP** (local mock server only; WDF drivers NOT compiled) | `../PeripheralLink/build/verify-msvc-x64.log` |
| **Clang 23 ASan + UBSan Driver-Core & Mock-QMP CTest** | Same clean tree | `cmake -S . -B build/clang-asan-ubsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && cmake --build build/clang-asan-ubsan -j 4 && ctest --test-dir build/clang-asan-ubsan --output-on-failure -j 2` | Clang `23.1.6` x64 (ASan + UBSan; LSan unavailable on Windows Clang) | Windows 10 Pro x64 (`i5-1135G7`) | 2026-12-07 | 30.5 s (CTest `0.59 s`) | **3 / 0 / 0** (0 ASan/UBSan errors) | **Unit (driver cores)** + **V2 Mock-QMP** | `build/verify-clang-asan.log` |
| **Linux GCC 15.2 Driver-Core & Mock-QMP Tests** | Same clean tree | `sh ../PeripheralLink/scripts/verify_linux_full.sh` (`test_virt_serial_net`, `test_virt_usb_hid`, `test_virt_qemu_qmp`) | GCC `15.2.0` (`Ubuntu 15.2.0-16ubuntu1`) | WSL2 Ubuntu 26.04 (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`) | 2026-12-07 | Included in Linux batch | **3 / 0 / 0** | **Unit (driver cores)** + **V2 Mock-QMP** | `../PeripheralLink/build/verify-wsl-linux.log` |
| **Linux V3 PTY Serial & Two-Namespace `veth` Live Run** | Clean committed tree (`v0.1.0` tree) | `sh scripts/verify_linux_v3.sh` | GCC `15.2.0`, `stty`, Python 3 `termios`/`socket`, `iproute2` | WSL2 Ubuntu 26.04 (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`) | 2026-12-07 | 257.9 s | **PASS** (PTY `/dev/pts/2` via `stty` + Python + `pl-cli`; two-namespace `veth` `198.51.100.1 <-> 198.51.100.2` via Python + `pl-cli`, netlink `rx_packets=10 tx_packets=14`) | **V3** (OS-visible Linux PTY & cross-namespace `veth`) | `build/verify-wsl-v3.log` |
| **Linux V4 Subsystem & Guest-Recipe Preflights (Read-Only)** | Clean committed tree (`v0.1.0` tree) | `sh -n <script> && sh <script> preflight` across `linux/usb/pl_usb_virt.sh`, `linux/bluetooth/pl_bt_virt.sh`, `linux/wifi/pl_wifi_virt.sh`, `qemu/scripts/build_guest_image.sh` | POSIX `/bin/sh` (`dash`) | WSL2 Ubuntu 26.04 (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`) | 2026-12-07 | < 2 s | **4 / 0 / 0** (`sh -n` PASS; all 4 `preflight` exited cleanly with code `3`) | **Syntax & read-only preflight only** (NOT V4 execution) | `build/verify-wsl-v3.log` |
| **Hygiene & Process-Language Scan** | Clean committed tree | `python ../PeripheralLink/scripts/hygiene_scan.py --no-history --check-process-language --denylist <external-denylist> --allowed-vid 1209 .` | Python 3 | Windows 10 Pro x64 | 2026-12-07 | < 1 s | **PASS (0 findings)** | **Publication hygiene** | Console verified |

---

## 2. Blocked & Unverified Runs (Explicit)

| Target / Run | Status | Reason Blocked / Missing Prerequisite |
|---|---|---|
| **Windows WDK Driver Compilation (`pl_vserial`, `pl_vnet`, `pl_vusb`, `pl_vhid`)** | **Blocked / Not Yet Buildable** | Windows Driver Kit (WDK 10.0.26100) is absent on this host, WDK `.vcxproj` build definitions do not exist yet, and WDF-gated driver compilation defects remain open (see `README.md`). |
| **Windows `InfVerif`, Test-Signing, Driver Verifier, WDF Verifier, USBView & Spooler Job (`V3`/`V4`)** | **Blocked** | Requires WDK build and an isolated disposable Windows test-signing VM (never run on the developer host). |
| **Linux V4 USB Gadget (`dummy_hcd` + ConfigFS / USB-IP / UHID)** | **Blocked** | Required kernel modules (`dummy_hcd`, `libcomposite`, `usb_f_printer`) are absent in the default WSL2 kernel; requires a dedicated Linux 6.x VM. |
| **Linux V4 Virtual Bluetooth (`hci_vhci` `/dev/vhci` + BlueZ `btvirt`)** | **Blocked** | `/dev/vhci` and BlueZ tools are absent in WSL2; requires a dedicated Linux 6.x VM. |
| **Linux V4 Virtual Wi-Fi (`mac80211_hwsim` + `hostapd` + `wpa_supplicant`)** | **Blocked** | Root privileges, `hostapd`, `wpa_supplicant`, and `iw` are absent in WSL2; requires a dedicated Linux 6.x VM. |
| **Live QEMU 8.2+ Full-System Emulation & Hot-Plug (`V4`)** | **Blocked** | QEMU binaries and guest images are not installed on host/WSL2. Only mock-QMP client tests have run. |
| **macOS Builds & Verification** | **Blocked** | No macOS host available. |
