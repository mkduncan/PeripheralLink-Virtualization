# Changelog

All notable changes to `PeripheralLink-Virtualization` are documented in this file.

## [0.1.0] - 2026-12-07

Initial pre-1.0 engineering preview (MIT License, copyright Michael Duncan).

### Added
- **Runnable Today (Linux V3 & User-Mode Harnesses):** Linux V3 virtual serial PTY bridge (`linux/serial/pl_pty_bridge.cpp`), isolated network namespace + `veth` virtual Ethernet orchestrator (`linux/network/pl_net_virt.sh`), in-process C11 state-machine cores and unit tests for the four Windows virtual drivers, and a zero-dependency C++23 QEMU QMP orchestrator tested against a local Mock QMP server.
- **Not Yet Buildable / Blocked on WDK & Disposable VMs:** Windows WDF driver sources and INF manifests (`windows/serial_umdf`, `windows/net_netadaptercx`, `windows/usb_udecx`, `windows/hid_vhf`) have not yet been compiled with the Windows Driver Kit (WDK) or validated with `InfVerif`/Driver Verifier; Linux V4 kernel-module orchestrators (`dummy_hcd`, `hci_vhci`, `mac80211_hwsim`) and live QEMU guest execution require a dedicated VM and remain `blocked`.
- **Dry-Run Lab Provisioning Kit:** Scripts under `lab-provisioning/` (default `-DryRun`, non-mutating) documenting future QEMU, Windows WDK VM, Linux V4 VM, and legacy OS VM setup.
- **Recorded Verification Ledger:** `docs/VERIFICATION.md` recording every local test run on a clean committed tree alongside explicit blocked runs.
