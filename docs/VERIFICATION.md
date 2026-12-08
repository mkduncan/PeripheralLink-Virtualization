# Verification Ledger — `PeripheralLink-Virtualization` (`v0.1.0`)

Every build, driver-core unit test, mock-QMP test, Linux V3 run, and preflight check cited for `PeripheralLink-Virtualization` is recorded below from clean, committed trees. On `2026-12-08`, GitHub Actions was re-enabled on `mkduncan/PeripheralLink-Virtualization` (`gh api repos/mkduncan/PeripheralLink-Virtualization/actions/permissions` -> `"enabled": true`) on standard free GitHub-hosted runners only.

**Host Machine:** Windows 10 Pro x64 (`Intel Core i5-1135G7`, 4C/8T) + WSL2 Ubuntu 26.04 LTS (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`). All timings are host-specific and provisional.

---

## 1. Recorded GitHub Actions CI Runs (`2026-12-08`, Standard Free Hosted Runners)

| Run | Branch / Commit | Workflow / Jobs | Toolchain & Runners | Date | Counts (Pass / Fail / Skip) | Fidelity Established | CI Run URL |
|---|---|---|---|---|---|---|---|
| **Baseline CI (`ci.yml`)** | `ci/baseline` (`a85c8e8`; code identical to published `main` `031f689`, workflow-only trigger/timeout diff) | 2 jobs: Linux GCC Driver Cores, QMP & Shell Validation (`24 s`); Windows MSVC Driver Cores & Mock QMP + 4 read-only dry-run lab scripts (`52 s`) | `ubuntu-24.04` (GCC `13.3.0`), `windows-latest` (MSVC `19.52.37029` x64) | 2026-12-08 | **2 / 0 / 0 jobs** (`3/3` CTest on both Linux & Windows; all `.sh` `sh -n`/LF checks PASS; 4/4 lab scripts `DRY_RUN_COMPLETE`) | **Unit (driver cores)** + **V2 Mock-QMP** + **shell syntax** (WDF drivers NOT compiled) | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48174958104 |
| **Two-Namespace `veth`, Live V3 PTY & NuGet WDK 5/5 Compile CI (`ci.yml`)** | `ci/baseline` (`eeb3963`: upgraded `pl_net_virt.sh` to two-namespace `veth`, fixed UMDF2 control interface & WDK headers across all 4 drivers, added Microsoft NuGet WDK `10.0.28000.3231` compile check) | 2 jobs: Linux GCC (`3/3` CTest + live V3 PTY `stty`/Python `termios` + `pl_net_virt.sh demo` & `netem 10 0` cross-namespace echo + all `.sh` `sh -n`/LF checks); Windows MSVC (`3/3` CTest + pre-installed WDK probe `0` hits + **5/5 WDK `.obj` compilation** via NuGet `Microsoft.Windows.WDK.x64 10.0.28000.3231` for `pl_contract_wire.c` `/kernel /W4 /WX`, `pl_vserial.c` UMDF 2.35, `pl_vhid.c` VHF, `pl_vnet.c` NetAdapterCx 2.6, `pl_vusb.c` UdeCx 1.1 + 4/4 dry-run lab scripts) | `ubuntu-24.04` (GCC `13.3.0`, `iproute2`), `windows-latest` (MSVC `19.52.37025` x64 + NuGet `Microsoft.Windows.WDK.x64 10.0.28000.3231`) | 2026-12-08 | **2 / 0 / 0 jobs** (`3/3` CTest x2; live V3 PTY PASS; two-namespace `pl_net_virt.sh demo` & `netem` PASS; **5/5 WDK `.obj` compile PASS**, 0 errors; 4/4 dry-run scripts PASS) | **V3** (Linux PTY & two-namespace `veth`/`netem`) + **V2 Mock-QMP** + **WDK `.obj` compile check** (`.sys`/`.dll` link & VM runtime still blocked) | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48181318842 |

---

## 2. Recorded Local Clean-Tree Verification Runs (`2026-12-07`, Commit `2a90ece`)

| Run | Commit | Command | Toolchain & Version | Machine / Env | Date | Duration | Counts (Pass / Fail / Skip) | Fidelity Established | Log Path (local, gitignored) |
|---|---|---|---|---|---|---|---|---|---|
| **MSVC x64 Release Driver-Core & Mock-QMP CTest** | `2a90ece` | `cmake -S . -B build/msvc-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/msvc-x64 -j 4 && ctest --test-dir build/msvc-x64 --output-on-failure -j 2` | MSVC `19.51.36263` x64, CMake `4.4.4`, Ninja `1.13.2` | Windows 10 Pro x64 (`i5-1135G7`) | 2026-12-07 | 4.06 s (CTest `0.21 s`) | **3 / 0 / 0** (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`) | **Unit (in-process driver cores)** + **V2 Mock-QMP** (local mock server only; WDF drivers NOT compiled) | `build/msvc-x64/final_verify.log` |
| **Clang 23 ASan + UBSan Driver-Core & Mock-QMP CTest** | `2a90ece` | `cmake -S . -B build/clang-asan-ubsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && cmake --build build/clang-asan-ubsan -j 4 && ctest --test-dir build/clang-asan-ubsan --output-on-failure -j 2` | Clang `23.1.6` x64 (ASan + UBSan; LSan unavailable on Windows Clang) | Windows 10 Pro x64 (`i5-1135G7`) | 2026-12-07 | 8.14 s (CTest `0.49 s`) | **3 / 0 / 0** (0 ASan/UBSan errors) | **Unit (driver cores)** + **V2 Mock-QMP** | `build/clang-asan-ubsan/final_verify.log` |
| **Linux GCC 15.2 Driver-Core & Mock-QMP Tests** | `2a90ece` | `sh ../PeripheralLink/scripts/verify_linux_full.sh` (`test_virt_serial_net`, `test_virt_usb_hid`, `test_virt_qemu_qmp`) | GCC `15.2.0` (`Ubuntu 15.2.0-16ubuntu1`) | WSL2 Ubuntu 26.04 (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`) | 2026-12-07 | Included in Linux batch | **3 / 0 / 0** | **Unit (driver cores)** + **V2 Mock-QMP** | `../PeripheralLink/build/verify-wsl-linux-final.log` |
| **Linux V3 PTY Serial & Two-Namespace `veth` Live Run** | `2a90ece` | `sh scripts/verify_linux_v3.sh` | GCC `15.2.0`, `stty`, Python 3 `termios`/`socket`, `iproute2` | WSL2 Ubuntu 26.04 (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`) | 2026-12-07 | 116.26 s | **PASS** (PTY `/dev/pts/2` via `stty` + Python + `pl-cli`; two-namespace `veth` `198.51.100.1 <-> 198.51.100.2` via Python + `pl-cli`, `pl-veth1` netlink `rx_bytes=897 rx_packets=11 tx_bytes=954 tx_packets=14`) | **V3** (OS-visible Linux PTY & cross-namespace `veth`) | `build/verify-wsl-v3-final.log` |
| **Linux V4 Subsystem & Guest-Recipe Preflights (Read-Only)** | `2a90ece` | `sh -n <script> && sh <script> preflight` across `linux/usb/pl_usb_virt.sh`, `linux/bluetooth/pl_bt_virt.sh`, `linux/wifi/pl_wifi_virt.sh`, `qemu/scripts/build_guest_image.sh` | POSIX `/bin/sh` (`dash`) | WSL2 Ubuntu 26.04 (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`) | 2026-12-07 | 3.12 s | **4 / 0 / 0** (`sh -n` PASS; all 4 `preflight` exited cleanly with code `3`) | **Syntax & read-only preflight only** (NOT V4 execution) | `build/verify-wsl-v4-preflight-final.log` |
| **Full-History Hygiene & Process-Language Scan** | `eeb3963` (pre-push) | `python ../PeripheralLink/scripts/hygiene_scan.py --check-process-language --denylist <external-denylist> --allowed-vid 1209 .` | Python 3 | Windows 10 Pro x64 | 2026-12-08 | < 1 s | **PASS (0 findings)** across tree, full git history, commit messages & identities | **Publication hygiene** | `HYGIENE SCAN PASSED across 1 repo(s) (0 findings)` |

---

## 3. Conformance Defect Reproduction & Revert Proofs (Scratch Worktrees)

| Commit | Change Verified | Guarding Test | Revert Failure Proof |
|---|---|---|---|
| `a31ecca` | Check caller `out_cap` BEFORE popping rings/queues in `pl_vserial.c` (`TX_DATA`), `pl_vusb.c` (`SUBMIT_URB` Bulk/Interrupt IN), and `pl_vhid.c` (`READ_INPUT`, `READ_OUTPUT`) so undersized buffers return `PL_CSTATUS_BUFFER_TOO_SMALL` with zero data loss; remove unimplemented `PL_CCAP_CANCEL` / `PL_CCAP_EVENTS` from `HELLO` responses; implement `PlVNetDrainPacketQueue` in NetAdapterCx `EvtPacketQueueAdvance`/`EvtPacketQueueCancel`; set `lockAttrs.ParentObject = device` on all 4 WDF spinlock creations | Undersized-buffer preservation & `HELLO` capability assertions in `tests/test_virt_serial_net.cpp` and `tests/test_virt_usb_hid.cpp` | Reverting the 4 driver `.c` files failed both suites (`virt_serial_net_cores`: 3 failures; `virt_usb_hid_cores`: 11 failures; `exit=8`) |

---

## 4. Blocked & Unverified Runs (Explicit)

| Target / Run | Status | Reason Blocked / Missing Prerequisite |
|---|---|---|
| **Windows WDK Driver Linking (`.sys`/`.dll`), `.vcxproj` & `InfVerif`** | **Blocked / Partial (Object Compile Verified)** | Pre-installed WDK is absent on `windows-latest` (`0` hits), so CI restores official Microsoft NuGet `Microsoft.Windows.WDK.x64 10.0.28000.3231` and compiles all 4 WDF driver `.c` files (`PL_BUILD_WDK_UMDF`/`PL_BUILD_WDK_KMDF`) + `pl_contract_wire.c` cleanly to `.obj` (`48181318842`). Linking final `.sys`/`.dll` binaries, authoring `.vcxproj` files, running `InfVerif`, and completing user-mode broker data-path forwarding remain open/blocked. |
| **Windows Test-Signing, Driver Verifier, WDF Verifier, USBView & Spooler Job (`V3`/`V4`)** | **Blocked** | Requires linked `.sys`/`.dll` driver packages and an isolated disposable Windows test-signing VM (never run on the developer host). |
| **Linux V4 USB Gadget (`dummy_hcd` + ConfigFS / USB-IP / UHID)** | **Blocked** | Required kernel modules (`dummy_hcd`, `libcomposite`, `usb_f_printer`) are absent in the default WSL2 kernel; requires a dedicated Linux 6.x VM. |
| **Linux V4 Virtual Bluetooth (`hci_vhci` `/dev/vhci` + BlueZ `btvirt`)** | **Blocked** | `/dev/vhci` and BlueZ tools are absent in WSL2; requires a dedicated Linux 6.x VM. |
| **Linux V4 Virtual Wi-Fi (`mac80211_hwsim` + `hostapd` + `wpa_supplicant`)** | **Blocked** | Root privileges, `hostapd`, `wpa_supplicant`, and `iw` are absent in WSL2; requires a dedicated Linux 6.x VM. |
| **Live QEMU 8.2+ Full-System Emulation & Hot-Plug (`V4`)** | **Blocked** | QEMU binaries and guest images are not installed on host/WSL2. Only mock-QMP client tests have run. |
| **macOS Builds & Verification** | **Blocked** | No macOS host available. |
