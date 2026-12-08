# Security Policy

## Supported Versions

| Version | Supported |
|---|---|
| `0.1.x` | Pre-1.0 preview (best-effort fixes) |

## Scope & Host Safety Invariants (`PeripheralLink-Virtualization`)

This repository contains virtual peripheral driver cores (Windows WDF sources not yet built under WDK), Linux subsystem orchestrators, QEMU QMP orchestration, and dry-run lab provisioning scripts:

- **Host isolation:** Driver installation, test-signing, and Linux kernel-module loading (`dummy_hcd`, `hci_vhci`, `mac80211_hwsim`) belong strictly inside isolated disposable VMs. Lab provisioning scripts default to `-DryRun` and in-guest scripts enforce explicit VM checks.
- **No real hardware identifiers or host network bridging:** Virtual USB devices are restricted to pid.codes private test IDs (`0x1209:0x0001`–`0x000F`); virtual NICs use locally administered MACs and isolated namespaces/user-mode networking.
- **Driver control-plane validation:** Driver cores validate `PLK1` frames using `PeripheralLink-Contract`, enforce restrictive `SDDL_DEVOBJ_SYS_ALL_ADM_ALL` control-plane ACLs in INF/WDF declarations, and copy request/response data through buffered I/O.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for security vulnerabilities. Use GitHub **Private Vulnerability Reporting** (Security tab -> *Report a vulnerability*) with a minimal reproduction frame, script input, or QMP sequence and affected commit.
