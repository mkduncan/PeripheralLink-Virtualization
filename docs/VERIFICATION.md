# Verification Ledger — `PeripheralLink-Virtualization` (`v0.1.1`)

Every build, driver-core unit test, mock-QMP test, Linux V3 run, and preflight check cited for `PeripheralLink-Virtualization` is recorded below from clean, committed trees using standard free GitHub-hosted runners and local host verification.

**Host Machine:** Windows 10 Pro x64 (`Intel Core i5-1135G7`, 4C/8T) + WSL2 Ubuntu 26.04 LTS (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`). All timings are host-specific and provisional.

---

## 1. Recorded GitHub Actions CI, Fuzz & Release Runs

| Run | Branch / Tag / Commit | Workflow / Jobs | Toolchain & Runners | Date | Counts (Pass / Fail / Skip) | Fidelity Established | CI Run URL |
|---|---|---|---|---|---|---|---|
| **Baseline CI (`ci.yml`)** | `ci/baseline` (`a85c8e8`; code identical to published `main` `031f689`) | 2 jobs: Linux GCC Driver Cores/QMP/Shell; Windows MSVC Cores/Mock-QMP/dry-run scripts | `ubuntu-24.04` (GCC `13.3.0`), `windows-latest` (MSVC `19.52.37029` x64) | 2026-12-08 | **2 / 0 / 0 jobs** (`3/3` CTest x2; 4/4 dry-run scripts) | **Unit (driver cores)** + **V2 Mock-QMP** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48174958104 |
| **v0.1.0 Full Matrix (`ci.yml`)** | `main` (`v0.1.0`, `5f21cfa`) | 2 jobs: Linux GCC (`3/3` CTest + live V3 PTY + `pl_net_virt.sh demo` & `netem` + shell checks); Windows MSVC (`3/3` CTest + 5/5 NuGet WDK `.obj` compile + 4/4 dry-run scripts) | `ubuntu-24.04` (GCC `13.3.0`), `windows-latest` (MSVC `19.52.37025` + NuGet WDK `10.0.28000.3231`) | 2026-12-08 | **2 / 0 / 0 jobs** (`3/3` CTest x2; **5/5 WDK `.obj` compile PASS**, no `.sys`/`.dll` link) | **V3** (Linux PTY & `veth`/`netem`) + **WDK `.obj` compile** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48181318842 |
| **v0.1.1 WDK Compile+Link & Clang 19 Fuzz (`ci.yml`)** | `work/v0.1.1` (`972b8af`) | 3 jobs: Win2025 (`3/3` CTest, 5/5 `/W4 /WX` WDK compile + 4/4 unsigned driver link `pl_vhid.sys`, `pl_vnet.sys`, `pl_vusb.sys`, `pl_vserial.dll`, 4/4 dry-run scripts), Linux GCC (`3/3` + V3 PTY/veth/shell), Linux Clang 19 ASan+fatal UBSan (`3/3` + 60s `fuzz_virt_cores` `9,673,709` runs) | `windows-2025` (MSVC `19.52`, NuGet WDK `10.0.28000.3231`), `ubuntu-24.04` (GCC `13.3`, Clang 19) | 2026-12-10 | **3 / 0 / 0 jobs** (5/5 `/W4 /WX` WDK compile, 4/4 unsigned link, `9,673,709` fuzz runs in `61 s`, 0 crashes/UBSan) | **V3** (Linux PTY/`veth`) + **V2 Mock-QMP** + **WDK compile+unsigned link (never loaded)** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48479225868 |
| **v0.1.1 Main CI (`ci.yml`)** | `main` (`a2f3e63`) | 3 jobs: Win2025 (`3/3` CTest, 5/5 `/W4 /WX` WDK compile + 4/4 unsigned driver link `pl_vhid.sys`, `pl_vnet.sys`, `pl_vusb.sys`, `pl_vserial.dll`, 4/4 dry-run scripts), Linux GCC (`3/3` + V3 PTY/veth/shell), Linux Clang 19 ASan + Fatal UBSan (`3/3` + 60s `fuzz_virt_cores` `9,590,854` runs) | `windows-2025` (MSVC `19.52`, NuGet WDK `10.0.28000.3231`), `ubuntu-24.04` (GCC `13.3`, Clang 19) | 2026-12-10 | **3 / 0 / 0 jobs** (5/5 `/W4 /WX` WDK compile, 4/4 unsigned link, `9,590,854` fuzz runs in `61 s`, 0 crashes/UBSan) | **V3** (Linux PTY/`veth`) + **V2 Mock-QMP** + **WDK compile+unsigned link (never loaded)** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48481047400 |
| **v0.1.1 10m Weekly Fuzz (`fuzz.yml`)** | `main` (`a2f3e63`, `workflow_dispatch`) | 1 job: Linux Clang 19 ASan + Fatal UBSan 10-minute `fuzz_virt_cores` campaign | `ubuntu-24.04` (Clang 19) | 2026-12-10 | **1 / 0 / 0 jobs** (`120,041,884` runs in `601 s`, `0` crashes/ASan/UBSan findings) | **Fuzzing (10m Fatal ASan + UBSan)** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48481049849 |
| **v0.1.1 Release-Gate Main CI (`ci.yml`)** | `main` (`185626a`) | 3 jobs: Win2025 MSVC+WDK `/WX` Compile+Link, Linux GCC V3 PTY/veth, Linux Clang 19 ASan+Fatal UBSan + 60s `fuzz_virt_cores` | `windows-2025`, `ubuntu-24.04` | 2026-12-10 | **3 / 0 / 0 jobs** | **V3** + **WDK compile+unsigned link** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48487902841 |
| **v0.1.1 Release Packaging (`release.yml`)** | `tag v0.1.1` (`185626a`) | 4 jobs: Resolve Pinned Siblings (`Contract` `v0.1.1` `8bb7423`) & CI Gate, `linux-x64` & `windows-x64` packages, build-derived CycloneDX SBOM, `SHA256SUMS.txt` + SLSA attestation, publish pre-release | `ubuntu-24.04`, `windows-2025` | 2026-12-10 | **4 / 0 / 0 jobs** (`prerelease=True`, 5 assets verified vs `SHA256SUMS.txt`, SLSA attested) | **Release (`v0.1.1`)** | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48488635022 |
| **Linux Guest Rig (`linux-guest-rig.yml`)** | `main` (`ed6e9fb`) | 3 jobs: `virtme-ng` Generic Kernel (KVM); Ubuntu 24.04 Cloud Guest over QEMU/KVM+SSH; Linux `6.12.121` Debug Kernel (`KASAN`+`UBSAN`+`lockdep`+`KUnit`) | `ubuntu-24.04` (`/dev/kvm`, `6.8.0-155-generic`, `6.8.0-147-generic`, `6.12.121`) | 2026-12-11 | **3 / 0 / 0 jobs** (`dummy_hcd` + `dummy_udc.0`, `libcomposite`, `usb_f_printer`, `usb_f_ss_lb`, `uhid`, `hci_vhci`, `mac80211_hwsim` loaded/unloaded cleanly; 0 KASAN/lockdep findings) | **KVM guest kernel rig** (in-tree V4 subsystems ready) | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48745217647 |
| **Windows Packaging, Analysis & UMDF Probe (`windows-driver-rig.yml`)** | `work/item3-windows-packaging-analysis` (`48c19c8`) | 2 jobs: MSBuild `Release\|x64`, `/analyze`, `stampinf`+`InfVerif /v /u`+`Inf2Cat`+ephemeral throwaway-cert `signtool` (discarded after check), CodeQL; hosted `windows-2025` UMDF 2 `pnputil` probe | `windows-2025` (`10.0.26100`), NuGet WDK `10.0.26100.6584` (KMDF `1.33`/UMDF `2.33`), CodeQL `2.27.6` | 2026-12-11 | **2 / 0 / 0 jobs** (4/4 MSBuild; `/analyze` `0` warnings; 4/4 `InfVerif /v /u` + `Inf2Cat`; CodeQL `mustfix.qls` `31` rules/`0` findings, `recommended.qls` `106` rules/`0` findings; hosted `pl_vserial` staged `oem12.inf` & started `problem_number=0` with `TESTSIGNING` present in runner `SystemStartOptions`) | **Static analysis, packaging & hosted UMDF startup** (`pl_vhid`/`pl_vnet`/`pl_vusb` never loaded) | https://github.com/mkduncan/PeripheralLink-Virtualization/actions/runs/48759216807 |

### CI Toolchain & Rig Package Sources

*(Zero tools installed locally on the developer host machine.)*

| Component | Version | Source |
|---|---|---|
| `Microsoft.Windows.WDK.x64` | `10.0.26100.6584` | Official NuGet.org package (`KMDF 1.33`, `UMDF 2.33`, `UdeCx 1.1`, `NetAdapterCx 2.5`) |
| `Microsoft.Windows.SDK.CPP.x64` & `BuildTools` | `10.0.26100.9457` | Official NuGet.org Microsoft packages |
| `CodeQL CLI` & Driver Query Packs | `2.27.6` / `microsoft/windows-drivers@1.10.0` & `microsoft/cpp-queries@0.0.5` | `windows-2025` hosted toolcache / official GitHub CodeQL release & registry |
| Linux `6.12.121` Debug Kernel, Cloud Image, `virtme-ng` & `qemu-system-x86` | `6.12.121` / Ubuntu `24.04` | Official `cdn.kernel.org`, `cloud-images.ubuntu.com`, `ubuntu-24.04` apt archive |
| Windows Server 2025 Evaluation ISO (`180-day` eval) & `virtio-win.iso` | `10.0.26100` (`linkid=2293312`) / `stable-virtio` | Official Microsoft Evaluation Center ISO (`evaluate/test/demonstrate`, non-production; downloaded per-job & deleted on exit, never cached/uploaded) & Fedora VirtIO ISO |

### Verified Release Asset Digests (`v0.1.1`)

| Asset | SHA-256 (`SHA256SUMS.txt` & GitHub Release Digest) |
|---|---|
| `NOTICE.txt` | `87e311740c44a21dde102ea41a329ae2f88eac991c6231140c27ad2c43a8bde1` |
| `peripherallink-virtualization-v0.1.1-linux-x64.tar.gz` | `9b01c375121610b62890a77ba972205fae5c1e1e3c2fe615dd23e5e306cf5b47` |
| `peripherallink-virtualization-v0.1.1-windows-x64.zip` | `cdf46689c652188717475d79bb89dca409ec2e4c8f7a4906842ac9e9dd07a1ba` |
| `sbom-virtualization.cdx.json` | `f52ef0939a399270c039c30fe0d0f8937f15321494eadc599eddf84a10c04c48` |
| `SHA256SUMS.txt` *(GitHub asset digest)* | `37e430ae50225616f9860c7b915b3b74f6d03b16ff490c65803ac5bb5842e790` |

---

## 2. Recorded Local Clean-Tree Verification Runs (`2026-12-07`, Commit `2a90ece`)

| Run | Commit | Command | Toolchain & Version | Machine / Env | Date | Duration | Counts (Pass / Fail / Skip) | Fidelity Established | Outcome |
|---|---|---|---|---|---|---|---|---|---|
| **MSVC x64 Release Driver-Core & Mock-QMP CTest** | `2a90ece` | `cmake -S . -B build/msvc-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/msvc-x64 -j 4 && ctest --test-dir build/msvc-x64 --output-on-failure -j 2` | MSVC `19.51.36263` x64, CMake `4.4.4`, Ninja `1.13.2` | Windows 10 Pro x64 (`i5-1135G7`) | 2026-12-07 | 4.06 s (CTest `0.21 s`) | **3 / 0 / 0** (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`) | **Unit (driver cores)** + **V2 Mock-QMP** | PASS |
| **Clang 23 ASan + UBSan Driver-Core & Mock-QMP CTest** | `2a90ece` | `cmake -S . -B build/clang-asan-ubsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && cmake --build build/clang-asan-ubsan -j 4 && ctest --test-dir build/clang-asan-ubsan --output-on-failure -j 2` | Clang `23.1.6` x64 (ASan + UBSan; LSan unavailable on Windows Clang) | Windows 10 Pro x64 (`i5-1135G7`) | 2026-12-07 | 8.14 s (CTest `0.49 s`) | **3 / 0 / 0** (0 ASan/UBSan errors) | **Unit (driver cores)** + **V2 Mock-QMP** | PASS |
| **Linux GCC 15.2 Driver-Core & Mock-QMP Tests** | `2a90ece` | `sh ../PeripheralLink/scripts/verify_linux_full.sh` (`test_virt_serial_net`, `test_virt_usb_hid`, `test_virt_qemu_qmp`) | GCC `15.2.0` (`Ubuntu 15.2.0-16ubuntu1`) | WSL2 Ubuntu 26.04 x86_64 | 2026-12-07 | Included in Linux batch | **3 / 0 / 0** | **Unit (driver cores)** + **V2 Mock-QMP** | PASS |
| **Linux V3 PTY Serial & Two-Namespace `veth` Live Run** | `2a90ece` | `sh scripts/verify_linux_v3.sh` | GCC `15.2.0`, `stty`, Python 3 `termios`/`socket`, `iproute2` | WSL2 Ubuntu 26.04 x86_64 | 2026-12-07 | 116.26 s | **PASS** (PTY `/dev/pts/2` + `198.51.100.1 <-> 198.51.100.2`, `pl-veth1` `rx_bytes=897 tx_bytes=954`) | **V3** (Linux PTY & cross-namespace `veth`) | PASS |
| **Linux V4 Subsystem & Guest-Recipe Preflights (Read-Only)** | `2a90ece` | `sh -n <script> && sh <script> preflight` across `linux/usb/pl_usb_virt.sh`, `linux/bluetooth/pl_bt_virt.sh`, `linux/wifi/pl_wifi_virt.sh`, `qemu/scripts/build_guest_image.sh` | POSIX `/bin/sh` (`dash`) | WSL2 Ubuntu 26.04 x86_64 | 2026-12-07 | 3.12 s | **4 / 0 / 0** (`sh -n` PASS; all 4 `preflight` exited cleanly with code `3`) | **Syntax & read-only preflight only** (NOT V4 execution) | PASS |
| **Full-History Hygiene & Process-Language Scan** | `eeb3963` (pre-push) | `python ../PeripheralLink/scripts/hygiene_scan.py --check-process-language --denylist <external-denylist> --allowed-vid 1209 .` | Python 3 | Windows 10 Pro x64 | 2026-12-08 | < 1 s | **PASS (0 findings)** across tree, full git history, commit messages & identities | **Publication hygiene** | PASS |

---

## 3. Conformance Defect Reproduction & Revert Proofs (Scratch Worktrees)

| Commit | Change Verified | Guarding Test | Revert Failure Proof |
|---|---|---|---|
| `a31ecca` | Check caller `out_cap` BEFORE popping rings/queues in `pl_vserial.c` (`TX_DATA`), `pl_vusb.c` (`SUBMIT_URB` Bulk/Interrupt IN), and `pl_vhid.c` (`READ_INPUT`, `READ_OUTPUT`) so undersized buffers return `PL_CSTATUS_BUFFER_TOO_SMALL` with zero data loss; remove unimplemented `PL_CCAP_CANCEL` / `PL_CCAP_EVENTS` from `HELLO` responses; implement `PlVNetDrainPacketQueue` (later updated to `PlVNetDrainRings` using `NetTxQueueGetRingCollection`/`NetRxQueueGetRingCollection`) in NetAdapterCx queues; set `lockAttrs.ParentObject = device` on all 4 WDF spinlock creations | Undersized-buffer preservation & `HELLO` capability assertions in `tests/test_virt_serial_net.cpp` and `tests/test_virt_usb_hid.cpp` | Reverting the 4 driver `.c` files failed both suites (`virt_serial_net_cores`: 3 failures; `virt_usb_hid_cores`: 11 failures; `exit=8`) |

---

## 4. Blocked & Unverified Runs (Explicit)

| Target / Run | Status | Reason Blocked / Missing Prerequisite |
|---|---|---|
| **Windows WDK Driver Guest Runtime, Driver Verifier & `pl_vnet.c` Datapath (`V3`/`V4`)** | **Partial / KMDF Blocked on Guest Rig** | MSBuild `.vcxproj` builds, MSVC `/analyze` (`0` warnings), `InfVerif /v /u`, `Inf2Cat`, CodeQL (`mustfix` + `recommended`, `0` findings), ephemeral throwaway-cert CI verification, and hosted `pl_vserial` UMDF 2 startup (`48759216807`) pass. Completing driver IOCTL/queue/datapath features, Driver Verifier guest runs for `pl_vhid.sys`, `pl_vnet.sys`, and `pl_vusb.sys` (all three KMDF drivers remain **never loaded**), and hosted `pl_vserial` `HELLO` verification remain open. |
| **Windows Test-Signing, Driver Verifier, WDF Verifier, USBView & Spooler Job (`V3`/`V4`)** | **Blocked** | Requires an isolated disposable Windows test-signing VM (never run on the developer host). |
| **Linux V4 USB Gadget (`dummy_hcd` + ConfigFS / USB-IP / UHID)** | **Blocked** | Required kernel modules (`dummy_hcd`, `libcomposite`, `usb_f_printer`) are absent in the default WSL2 kernel; requires a dedicated Linux 6.x VM. |
| **Linux V4 Virtual Bluetooth (`hci_vhci` `/dev/vhci` + BlueZ `btvirt`)** | **Blocked** | `/dev/vhci` and BlueZ tools are absent in WSL2; requires a dedicated Linux 6.x VM. |
| **Linux V4 Virtual Wi-Fi (`mac80211_hwsim` + `hostapd` + `wpa_supplicant`)** | **Blocked** | Root privileges, `hostapd`, `wpa_supplicant`, and `iw` are absent in WSL2; requires a dedicated Linux 6.x VM. |
| **Live QEMU 8.2+ Full-System Emulation & Hot-Plug (`V4`)** | **Blocked** | QEMU binaries and guest images are not installed on host/WSL2. Only mock-QMP client tests have run. |
| **macOS Builds & Verification** | **Blocked** | No macOS host available. |
