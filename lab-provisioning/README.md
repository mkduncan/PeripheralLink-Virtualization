# PeripheralLink Lab Provisioning Kit (QEMU, Windows WDK VM, Linux V4 VM & Legacy OS Farm)

> **Status: PREPARED & DRY-RUN ONLY — NOT YET EXECUTED ON HOST.**
> Every provisioning script in this directory defaults to **`-DryRun` (`$true`)**: running it performs **read-only host preflight checks** and prints the exact commands/manifests without installing QEMU, downloading images, creating VMs, or modifying any host setting, service, route, or driver.

---

## 1. Safety & Isolation Invariants

1. **Host Never Mutated:** Test-signing (`bcdedit /set testsigning on`), WDK kernel drivers, Driver Verifier, and virtual USB/BT/Wi-Fi kernel modules are **NEVER** installed or enabled on the daily-driver host. They run strictly inside **disposable, snapshot-capable VMs**.
2. **Strict Network Isolation:** Every QEMU VM template enforces `-netdev user,id=net0,restrict=on` (no LAN/host bridge, no inbound host exposure) and binds QMP sockets exclusively to `127.0.0.1`.
3. **Test-Designated Hardware Identifiers Only:** All virtual USB devices use pid.codes private test IDs (`VID 0x1209`, `PID 0x0001`–`0x000F`; for private testing only, not unique, never for physical hardware redistribution), all virtual NICs use locally administered unicast MACs (`02:50:4C:xx:xx:xx`), and all isolated IP topologies use RFC 5737 documentation subnets (`192.0.2.0/24`, `198.51.100.0/24`).
4. **Snapshot Hygiene:** Every VM script defines a clean base snapshot (`base-clean`) before loading any driver or running any destructive test, enabling deterministic single-command rollback via `qemu-img` / QMP `loadvm`.

---

## 2. Provisioning Scripts & Runbook Inventory

| Script / Artifact | Purpose | Default Mode | Disk / RAM Budget (When Executed) |
|---|---|---|---|
| [`install-prerequisites.ps1`](install-prerequisites.ps1) | Preflights host virtualization (VT-x/AMD-V, WHPX, disk space, `winget`, QEMU, WSL2) and prints/executes QEMU installation (`SoftwareFreedomConservancy.QEMU`). | `-DryRun` (Read-Only) | ~650 MB (QEMU binaries) |
| [`provision-windows-wdk-vm.ps1`](provision-windows-wdk-vm.ps1) | Creates a disposable Windows 10/11 WDK + Test-Signing QEMU VM (`qcow2` + `base-clean` snapshot + isolated NIC + QMP on `127.0.0.1:4445`). | `-DryRun` (Read-Only) | 60 GB thin `qcow2`, 4–8 GB RAM |
| [`guest-wdk-build-and-verify.ps1`](guest-wdk-build-and-verify.ps1) | Runs **strictly inside a disposable Windows WDK VM** to execute `InfVerif` across the 4 `.inf` manifests and print the manual test-signing, WDK build, and Driver Verifier command checklist (does not yet compile `.sys`/`.dll` binaries automatically; WDK project files are pending). | Refuses to run on bare-metal host | In-guest only |
| [`provision-linux-v4-vm.ps1`](provision-linux-v4-vm.ps1) | Creates a disposable Linux V4 kernel-module QEMU VM (`dummy_hcd`, `usbip`, `hci_vhci`, `mac80211_hwsim`, `ppdev`, `qemu-xhci`, QMP on `127.0.0.1:4444`). | `-DryRun` (Read-Only) | 12 GB thin `qcow2`, 2–4 GB RAM |
| [`linux-v4-guest-verify.sh`](linux-v4-guest-verify.sh) | Unexecuted in-guest script intended to run **inside a disposable Linux V4 VM** to exercise `verify_linux_v3.sh` and the Linux V4 orchestrators (`pl_usb_virt.sh`, `pl_bt_virt.sh`, `pl_wifi_virt.sh`). | In-guest script (blocked on Linux VM) | In-guest only |
| [`provision-legacy-vms.ps1`](provision-legacy-vms.ps1) | Defines isolated QEMU launch manifests for legacy compatibility targets (Windows 7 SP1 x64/x86, Windows Vista/XP x86, legacy Linux `x86_64`/`i686`/`armv7l`/`aarch64`/Alpine `musl`). | `-DryRun` (Read-Only) | 8–30 GB thin `qcow2` per VM |

---

## 3. Safe Dry-Run Verification Commands (Zero Host Changes)

```powershell
# 1. Inspect host readiness & planned QEMU installation commands (read-only)
pwsh -File lab-provisioning\install-prerequisites.ps1
# (or Windows PowerShell 5.1:)
powershell -ExecutionPolicy Bypass -File lab-provisioning\install-prerequisites.ps1

# 2. Preview Windows WDK + Test-Signing VM creation & QMP command line (read-only)
powershell -ExecutionPolicy Bypass -File lab-provisioning\provision-windows-wdk-vm.ps1

# 3. Preview Linux V4 kernel-module VM creation & QEMU command line (read-only)
powershell -ExecutionPolicy Bypass -File lab-provisioning\provision-linux-v4-vm.ps1

# 4. Preview Legacy OS / Architecture VM farm launch commands (read-only)
powershell -ExecutionPolicy Bypass -File lab-provisioning\provision-legacy-vms.ps1
```

When you are ready to execute provisioning later, pass `-DryRun:$false -ConfirmExecution` explicitly to each script along with your licensed OS ISO paths (for Windows/legacy guests).
