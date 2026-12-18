# Lab Provisioning

The disposable test rigs that actually build and verify this repository live under [`rigs/`](../rigs/) and run in GitHub Actions:

- **Windows hosted rig** ([`rigs/windows/`](../rigs/windows/), [`.github/workflows/windows-driver-rig.yml`](../.github/workflows/windows-driver-rig.yml)): restores NuGet WDK packages, builds all four drivers with `/analyze`, runs CodeQL, `InfVerif`, `Inf2Cat`, and ephemeral test-signing, then loads and exercises each driver on a disposable `windows-2025` VM.
- **Windows KVM guest rig** ([`rigs/windows-guest/`](../rigs/windows-guest/), [`.github/workflows/windows-guest-rig.yml`](../.github/workflows/windows-guest-rig.yml)): downloads the official Windows Server 2025 evaluation ISO, checks its Authenticode signature, boots an unattended KVM guest with persistent boot-time Driver Verifier (`0x001209bb`), and tests each KMDF driver.
- **Linux KVM guest rig** ([`rigs/linux/`](../rigs/linux/), [`.github/workflows/linux-guest-rig.yml`](../.github/workflows/linux-guest-rig.yml)):
  - `run_virtme_generic.sh`: boots the Ubuntu generic kernel under KVM via `virtme-ng`.
  - `run_cloud_guest.sh`: downloads and SHA-256-verifies the official Ubuntu 24.04 cloud image, launches and drives QEMU/KVM via `pl_qemu_cli` (`PlQemuOrchestrator` / `PlQemuGuestAgent`), runs QGA commands, exercises QMP hot-plug/unplug (serial, USB, isolated NIC), `savevm`/`loadvm`, `system_reset`, and `quit`, plus the in-guest Linux virtual-device tests.
  - `build_and_boot_debug_kernel.sh`: builds (or restores cached) and boots the latest PGP-verified Linux 6.12 LTS kernel with KASAN, UBSAN, and lockdep enabled.

Earlier unexecuted host-provisioning draft scripts (`install-prerequisites.ps1`, `provision-windows-wdk-vm.ps1`, `guest-wdk-build-and-verify.ps1`, `provision-linux-v4-vm.ps1`, `linux-v4-guest-verify.sh`, and `provision-legacy-vms.ps1`) were removed so this directory describes only what is actually executed.
