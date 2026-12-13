# Changelog

All notable changes to `PeripheralLink-Virtualization` are documented in this file.

## [Unreleased]

### Changed
- Aligned `README.md`, `CHANGELOG.md`, `docs/VERIFICATION.md`, `docs/specs/virtualization-architecture.md`, `.github/workflows/windows-driver-rig.yml`, `rigs/windows/hosted_driver_load.cpp`, and `windows/hid_vhf/pl_vhid.inf` strictly with recorded runs: removed unverified Framework Verifier and hosted Driver Verifier claims, removed `V3` from `pl_vhid`'s device description pending a HID client report round-trip, added the `docs/verification_logs/` copy of run `49046030416` `verifier /query` output, recorded all PR #10 head and `main` push runs (`ee25ad6`, `5ed9abd`), and noted the project's own reading of the Windows Server 2025 Section 3.l.ii evaluation clause.
- Added air-gapped Windows Server 2025 Evaluation KVM guest rig (`windows-guest-rig.yml`, `49046030416`): quotes Microsoft's Section 3.l.ii evaluation licence clause and pins official Microsoft Root CAs in `docs/VERIFICATION.md`, verifies `efi/boot/bootx64.efi` and `setup.exe` Authenticode + CRL chains via `osslsigncode` before booting under QEMU Q35 AHCI `-nic none` (zero VirtIO ISO, zero Microsoft/certificate artifacts uploaded), test-signs `pl_vhid.sys` and `pl_vhid.cat` in-guest with an ephemeral throwaway certificate, enables `TESTSIGNING`, installs `pl_vhid` on Build `26100` (Desktop Experience) under persistent `verifier /standard /driver pl_vhid.sys`, and passes `verifier /query` (`0x001209bb`, `MODULE: pl_vhid.sys (load: 1 / unload: 1)`, `7/7/7` Special Pool allocations, `Peak Pool Bytes: 2369`, `summary_nonzero=true` hard-gated), `--test-only` (`HELLO` + `SUBMIT_INPUT`), and `--remove` with zero bugchecks and zero minidumps.
- Hardened Linux KVM guest rig (`linux-guest-rig.yml`, `48895555592`): switched `virtme-ng` directly to `--force-9p`, enforced guest-side `dmesg` KVM proof across all 3 jobs, verified `linux-6.12.121.tar.sign` PGP signature against `kernel.org` maintainer keys, ran built project tests (`test_virt_*`) and live `pl_pty_bridge` inside generic and debug KVM guests, and removed the false `KUnit` label from the debug-kernel job name.
- Hardened Windows packaging & hosted load rig (`windows-driver-rig.yml`, `48895555545`): added `signtool verify /v /pa` checks on catalogs and driver binaries, documented why `.vcxproj` projects stay on `$(DefaultPlatformToolset)` with WDK `10.0.26100.6584` paths under VS 18 (`48893339545` `MSB4062`), replaced `umdf_probe` with `hosted_driver_load.cpp` + `run_hosted_driver_load.ps1`, fixed `pl_vhid.c` removing invalid unnamed-FDO `WdfDeviceInitAssignSDDLString` (`0xC0000079`), and loaded `pl_vhid.sys` with a throwaway certificate on hosted `windows-2025` (handshake and one input report accepted; Driver Verifier attached after load, counting nothing), enumerating `HID\HID_DEVICE_SYSTEM_VHF` and passing `HELLO` + `SUBMIT_INPUT`.
- Merged Linux KVM guest rig (`linux-guest-rig.yml`, `48764095068`) booting Ubuntu 6.8 generic (`virtme-ng`), Ubuntu 24.04 cloud image (QEMU/KVM+SSH), and Linux `6.12.121` (`KASAN`+`UBSAN`+`lockdep`) and loading/unloading `dummy_hcd` (debug kernel), `libcomposite`, `usb_f_printer`, `usb_f_ss_lb`, `uhid`, `hci_vhci`, `mac80211_hwsim`, and `usbip`.
- Merged Windows packaging, static-analysis, and hosted UMDF probe rig (`windows-driver-rig.yml`, `48764095785`) building MSBuild `.vcxproj` projects against NuGet WDK `10.0.26100.6584` (`KMDF 1.33`, `UMDF 2.33`, `UdeCx 1.1`, `NetAdapterCx 2.5`) with `0` `/analyze` warnings, `InfVerif /v /u`, `Inf2Cat`, `0` CodeQL (`mustfix`/`recommended`) findings, and starting `pl_vserial` on hosted `windows-2025` (`TESTSIGNING` active, `hello_err=13`).
- Corrected stale `10.0.28000.3231` / `1.35` / `2.35` / `InfVerif`-blocked / Linux-VM-blocked claims across `README.md`, `docs/specs/virtualization-architecture.md`, `docs/VERIFICATION.md`, `.github/workflows/release.yml`, `scripts/generate_sbom.py`, and `.inf` header comments.

## [0.1.1] - 2026-12-10

Pre-1.0 hardening, NetAdapterCx ring API fix, unsigned WDK driver linking, fatal UBSan, sustained fuzzing, and workflow-built pre-release packaging.

### Changed
- Bumped project version to `0.1.1`.
- Replaced undeclared `NetPacketQueueGetRingCollection` in `windows/net_netadaptercx/pl_vnet.c` with NetAdapterCx queue APIs `NetTxQueueGetRingCollection` / `NetRxQueueGetRingCollection` (`PlVNetDrainRings`); documented honestly that `pl_vnet.c`'s packet path drains/drops queued frames pending host datapath integration.
- Updated Windows CI (`windows-2025`) to compile all 5 WDK C sources with `/W4 /WX` and link all 4 unsigned drivers (`pl_vhid.sys`, `pl_vnet.sys`, `pl_vusb.sys` Native x64; `pl_vserial.dll` UMDF 2.35 x64; unsigned, never loaded) against NuGet WDK `10.0.28000.3231`.
- Added fatal UndefinedBehaviorSanitizer (`-fno-sanitize-recover=all` and `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`) and `fuzz_virt_cores` (60s push CI + 10m weekly `.github/workflows/fuzz.yml` on Clang 19).
- Added pinned `siblings.lock`, build-derived CycloneDX 1.5 SBOM generation (`scripts/generate_sbom.py`), and automated `.github/workflows/release.yml` with `SHA256SUMS.txt`, `NOTICE.txt`, and SLSA build-provenance attestations.

## [0.1.0] - 2026-12-07

Initial pre-1.0 engineering preview (MIT License, copyright Michael Duncan).

### Added
- **Runnable Today (Linux V3 & User-Mode Harnesses):** Linux V3 virtual serial PTY bridge (`linux/serial/pl_pty_bridge.cpp`), isolated network namespace + `veth` virtual Ethernet orchestrator (`linux/network/pl_net_virt.sh`), in-process C11 state-machine cores and unit tests for the four Windows virtual drivers, and a zero-dependency C++23 QEMU QMP orchestrator tested against a local Mock QMP server.
- **Not Yet Buildable / Blocked on WDK & Disposable VMs:** Windows WDF driver sources and INF manifests (`windows/serial_umdf`, `windows/net_netadaptercx`, `windows/usb_udecx`, `windows/hid_vhf`) have not yet been compiled with the Windows Driver Kit (WDK) or validated with `InfVerif`/Driver Verifier; Linux V4 kernel-module orchestrators (`dummy_hcd`, `hci_vhci`, `mac80211_hwsim`) and live QEMU guest execution require a dedicated VM and remain `blocked`.
- **Dry-Run Lab Provisioning Kit:** Scripts under `lab-provisioning/` (default `-DryRun`, non-mutating) documenting future QEMU, Windows WDK VM, Linux V4 VM, and legacy OS VM setup.
- **Recorded Verification Ledger:** `docs/VERIFICATION.md` recording every local test run on a clean committed tree alongside explicit blocked runs.
