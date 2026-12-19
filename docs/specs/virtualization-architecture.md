# PeripheralLink-Virtualization (Project B) — Virtualization Architecture Specification

**Repository:** `PeripheralLink-Virtualization`  
**Contract Dependency:** `PeripheralLink-Contract` `v0.1.1` (`PLK1` binary framing, wire major `1`, freestanding C11)  
**Scope:** Virtual peripheral drivers, Linux subsystem orchestrators, and QEMU full-system QMP orchestration.

---

## 1. Architectural Principles & Kernel Minimization

Kernel code is expensive to get right and catastrophic when wrong. `PeripheralLink-Virtualization` enforces four non-negotiable architectural invariants:

1. **Minimal Kernel Surface:** Kernel drivers and kernel modules handle *only* device/bus registration, Plug-and-Play (PnP) and power transitions, request queuing/cancellation/completion, OS class-extension callbacks, and the user/kernel security boundary. All peripheral behavior, PLDL command engines, protocol servers, fault schedules, timing models, and sandboxed scripts reside strictly in user mode (`PeripheralLink` simulation engine or the Project B user-mode virtual-device broker).
2. **Existing OS Subsystems First:** Never write a custom kernel driver when a documented, supported OS subsystem suffices. Every custom module introduced in this specification explicitly documents **why no in-box OS mechanism suffices** (Section 3.1).
3. **Independent Third-Party Usability (Trustworthy Test Target):** Every OS-visible virtual device (V3/V4) MUST be usable by unmodified third-party applications, OS class drivers (`usbprint.sys`, `usbser.sys`, `hidclass.sys`, `usblp`, `cdc_acm`, `bluetoothd`, `wpa_supplicant`), and standard OS utilities (`Print Spooler`, `stty`, `ip`, `curl`, `python3`) that have zero knowledge of `PeripheralLink`.
4. **Canonical Shared Contract (`PeripheralLink-Contract` v0.1.1, Wire Major `1`):** All user-mode/kernel-mode and broker/driver control and data traffic uses the single canonical `PeripheralLink-Contract` CMake package (`pl_contract_*.h`), consumed by semantic version. No hand-synchronized struct copies exist in either repository.

### 1.1 End-to-End Architecture

```mermaid
flowchart TB
    subgraph Callers["Independent & SDK Clients"]
        PL["PeripheralLink SDK (Project A)"]
        ThirdParty["Unmodified Third-Party Apps / OS Utilities / Spooler"]
    end

    subgraph OSStack["Native OS Driver & Protocol Stacks"]
        WinStack["Windows: Comm / usbprint.sys / usbser.sys / hidclass.sys / TCPIP"]
        LinStack["Linux: TTY / usblp / cdc_acm / usbhid / BlueZ / cfg80211 / TCP-IP"]
        GuestStack["QEMU Guest OS: 8250 / parport_pc / xhci-hcd / e1000e"]
    end

    subgraph ProjectB["PeripheralLink-Virtualization (Project B)"]
        subgraph WinDrv["Windows Drivers (MIT)"]
            VSer["pl_vserial_umdf (UMDF2, V3)"]
            VUsb["pl_vusb_udecx (KMDF UdeCx, V4)"]
            VHid["pl_vhid_vhf (KMDF VHF, V3)"]
            VNet["pl_vnet_netadaptercx (KMDF NetAdapterCx, V3)"]
            WExp["Experimental BT / Wi-Fi Research"]
        end

        subgraph LinInt["Linux Integrations & Adapters"]
            LPty["PTY /dev/ptmx (V3)"]
            LUsb["dummy_hcd + ConfigFS / FunctionFS / Raw Gadget / USB-IP / UHID (V4/V3)"]
            LBt["hci_vhci /dev/vhci + BlueZ (V3)"]
            LNet["netns + veth + Bridge + TUN/TAP + tc netem (V3)"]
            LWifi["mac80211_hwsim + hostapd / wpa_supplicant (V4)"]
            LKmod["pl_vtty Out-of-Tree kmod (GPL-2.0-only, V3)"]
        end

        subgraph QemuOrch["QEMU QMP Orchestrator"]
            QMP["QMP Controller (isa-serial / isa-parallel / qemu-xhci+usb-redir / e1000e, V4)"]
        end

        Broker["Project B Virtual-Device Broker & OS Backend Adapter Interface"]
    end

    Contract["PeripheralLink-Contract v0.1.1 (Freestanding C11 PLK1 Wire Major 1)"]
    SimEngine["Project A Simulation Engine & Reference Device (PL-REF-LP1)"]

    PL & ThirdParty --> WinStack & LinStack & GuestStack
    WinStack --> VSer & VUsb & VHid & VNet & WExp
    LinStack --> LPty & LUsb & LBt & LNet & LWifi & LKmod
    GuestStack --> QMP
    VSer & VUsb & VHid & VNet & LPty & LUsb & LBt & LNet & LWifi & QMP --> Broker
    Broker <--> Contract
    Contract <--> SimEngine
```

---

## 2. Shared Contract Consumption & Extensible Backend Adapter Model

### 2.1 `PeripheralLink-Contract` v0.1.1 Integration

Both `PeripheralLink` and `PeripheralLink-Virtualization` consume `PeripheralLink-Contract` via CMake (`find_package(PeripheralLinkContract 0.1 CONFIG REQUIRED)` or pinned superbuild target `PeripheralLink::Contract`). Kernel targets compile the freestanding C11 sources directly with kernel warning/IRQL flags (`<stdint.h>`, `<stddef.h>`, `<stdbool.h>` only; zero libc calls; zero heap allocation).

Every control-plane and data-plane exchange obeys `PeripheralLink-Contract/spec/contract-spec.md`:
- **Fixed 64-byte `PLK1` header:** magic `0x504C4B31`, major/minor version, `header_size == 64`, validated `flags`, namespaced `(family_id, op_code)`, monotonic `request_id`, `session_id`, `device_id`, `device_generation`, `event_seq`, bounded `deadline_ms <= 300000`, `status`, `payload_length <= 1048576` (1 MiB), and mandatory IEEE 802.3 `header_crc32`.
- **Zero Wire Pointers & Zero Struct-Casting:** Explicit shift/mask little-endian serializers (`pl_le16/32/64`) prevent host endianness or compiler padding assumptions.
- **TOCTOU Immunity:**
  - On Windows: All IOCTLs use `METHOD_BUFFERED` (`CTL_CODE(PL_WIN_DEVICE_TYPE /* 0x00008022u */, 0x800..0x80F, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)`), guaranteeing the I/O Manager copies the full input buffer into a kernel-owned system buffer before the driver validates header fields, CRC-32, lengths, and offsets.
  - On Linux: Character device `ioctl`/`read`/`write` copies the frame via `copy_from_user()` into kernel scratch memory before validation; Generic Netlink family `"peripherallink"` parses bounded `nlattr` payloads using explicit `nla_policy`.
  - Direct I/O or shared ring buffers are explicitly deferred until benchmark evidence proves buffered I/O is a bottleneck and formal lock-free ring ownership rules are documented.
- **Version & Capability Negotiation:** Sessions open with `PL_OP_HELLO` negotiating major/minor version, capability bitmasks, and `effective_max_payload`. Incompatible major versions fail cleanly with `PL_CSTATUS_VERSION_MISMATCH` (`-8`).
- **Crash, Cancellation & Generation Semantics:**
  - `PL_OP_CANCEL` deterministically cancels a matching `request_id` (`PL_CSTATUS_CANCELLED`, `-10`).
  - `device_generation` increments on reset, detach, or surprise removal; stale requests fail immediately with `PL_CSTATUS_DEVICE_REMOVED` (`-11`).
  - Closing the control handle or crashing the user-mode broker immediately cancels all pending driver requests for `session_id` and detaches ephemeral virtual devices cleanly (preventing orphaned OS devices or hung user I/O).

### 2.2 Per-OS Backend-Adapter Extensibility

Project B defines an open `PlVirtBackendAdapter` interface per operating system keyed by `family_id` (`0x0001..0x0006`, plus `0x8000..0xFFFE` for out-of-tree extensions). The broker dispatches `PLK1` frames by `(family_id, capability_mask)` without switching on a closed enum of interface families, allowing new virtual device families to register cleanly without breaking `PLK1` wire major `1` (`v0.1.0`).

---

## 3. Windows Virtualization Architecture

### 3.1 Justification: Why No In-Box Windows Driver Suffices

| Custom Module | Driver Model | Target Fidelity | Why No In-Box Windows Driver / Mechanism Suffices |
|---|---|---|---|
| `pl_vserial_umdf` | UMDF 2.x | **V3** | Windows ships `serial.sys` (physical 16550A hardware) and `usbser.sys` (physical USB CDC-ACM). Windows provides **no in-box virtual paired COM port driver** capable of exposing `GUID_DEVINTERFACE_COMPORT` with programmable modem-status lines (`CTS`/`DSR`/`DCD`/`RI`), floating-CTS deadlock injection, line-error injection (framing/parity/overrun), or `PLK1` simulation bridging. |
| `pl_vusb_udecx` | KMDF + UdeCx | **V4** | UMDF cannot implement a USB host controller or attach devices into `ucx01000.sys` / `usbhub3.sys`. Windows provides **no in-box user-programmable virtual USB host controller**. UdeCx (`udecx.h`) is Microsoft's documented class extension specifically designed for software USB controller/device emulation so stock class drivers (`usbprint.sys`, `usbser.sys`, `hidusb.sys`, `winusb.sys`, `usbccgp.sys`) bind natively. |
| `pl_vhid_vhf` | KMDF + VHF | **V3** | Microsoft ships `vhf.sys` as a kernel class-extension library, not a standalone configurable virtual HID device. WDK requires a minimal KMDF source driver to call `VhfCreate` / `VhfStart` / `VhfReadReportSubmit` and bridge `PLK1` HID descriptors and reports. |
| `pl_vnet_netadaptercx` | KMDF + NetAdapterCx 2.x | **V3** | Windows' in-box KM-TEST Loopback Adapter cannot toggle link state programmatically, cannot tap/inject isolated L2 Ethernet frames to a user-mode virtual topology without host routing leaks, and provides no native packet-loss/delay/jitter/reordering impairment hooks. |
| Parallel (Windows Host) | *None (QEMU V4)* | **V2 host / V4 QEMU** | Windows 10/11 has no supported modern WDF virtual LPT class extension. Rather than shipping a fragile legacy port-driver hack or raw port I/O, Windows host parallel uses V2 simulation while OS-visible parallel controller emulation uses V4 QEMU `isa-parallel`/`pci-parallel`. |
| Bluetooth / Wi-Fi (Windows Native) | *Design notes only* | **Design notes only** | Windows provides no public in-box virtual radio like `hci_vhci` or `mac80211_hwsim`, and a virtual WiFiCx or Bluetooth transport driver is out of proportion to this project; Windows Bluetooth and Wi-Fi stay design notes with Linux `hci_vhci` (V3) / `mac80211_hwsim` (V4) KVM and SDK V1/V2 simulation as the supported paths. |

### 3.2 Module Specifications

#### 3.2.1 UMDF 2 Virtual Serial Driver (`windows/serial_umdf`)
- **Architecture:** Based on Microsoft's official WDK `VirtualSerial2` UMDF 2 sample pattern. Runs strictly in user-mode `WUDFHost.exe` (crash-isolated from the kernel; zero ring-0 attack surface).
- **Device Interface & Naming:** Registers `GUID_DEVINTERFACE_COMPORT` and creates symbolic link `COMx` via `SERIALCOMM` registry integration (plus explicit paired-port or broker-bridged mode).
- **Supported Serial IOCTLs:**
  - Line coding: `IOCTL_SERIAL_SET_BAUD_RATE`, `GET_BAUD_RATE`, `SET_LINE_CONTROL`, `GET_LINE_CONTROL`, `SET_CHARS`, `GET_CHARS`.
  - Flow control & modem signals: `IOCTL_SERIAL_SET_HANDFLOW`, `GET_HANDFLOW`, `SET_DTR`, `CLR_DTR`, `SET_RTS`, `CLR_RTS`, `GET_DTRRTS`, `GET_MODEMSTATUS`, `SET_BREAK_ON`, `SET_BREAK_OFF`.
  - Events & errors: `IOCTL_SERIAL_SET_WAIT_MASK`, `GET_WAIT_MASK`, `WAIT_ON_MASK` (signals `EV_RXCHAR`, `EV_CTS`, `EV_DSR`, `EV_RLSD`, `EV_RING`, `EV_BREAK`, `EV_ERR`), `IOCTL_SERIAL_GET_COMMSTATUS` (surfaces injected `CE_FRAME`, `CE_RXPARITY`, `CE_OVERRUN`, `CE_BREAK`).
  - Timeouts, buffers & purge: `IOCTL_SERIAL_SET_TIMEOUTS`, `GET_TIMEOUTS`, `SET_QUEUE_SIZE`, `PURGE`, `RESET_DEVICE`, `IMMEDIATE_CHAR`, `XOFF_COUNTER`.
- **Fault Fidelity:** Reproduces floating-CTS deadlock (blocking writes until `WriteTotalTimeoutConstant` or `CancelIoEx` when `RTS_CTS` is enabled and broker clears virtual `CTS`), mismatched line-settings corruption, send-only silence, and surprise removal (`STATUS_DEVICE_REMOVED`).
- **UART Parity Limitation:** Software timing precision is bounded by Windows user-mode scheduler ticks (~0.5–15.6 ms); exact microsecond UART inter-bit electrical waveforms are not reproduced.

#### 3.2.2 KMDF UdeCx Virtual USB Host Controller & Devices (`windows/usb_udecx`)
- **Architecture:** Software root-enumerated KMDF driver binding `UdeCx` (`UdecxInitializeWdfDeviceInit`, `UdecxWdfDeviceAddUsbDeviceEmulation`). Exposes a virtual USB 2.0/3.0 xHCI-compatible root hub to `ucx01000.sys` and `usbhub3.sys`.
- **Control Plane & Broker URB Queue (`V4` Complete):** Sideband control interface (`GUID_DEVINTERFACE_PL_VUSB_CTL`) accepting `PLK1` `PL_FAMILY_USB` frames (`PL_OP_HELLO`, `PL_OP_PING`, `PL_USB_OP_ATTACH_DEVICE`, `PL_USB_OP_DETACH_DEVICE`, `PL_USB_OP_COMPLETE_URB`, `PL_OP_CANCEL`, `PL_OP_DEVICE_REMOVE`, `PL_OP_FAULT_INJECT`) plus `IOCTL_PL_POLL_EVENT` and `IOCTL_PL_CANCEL_ALL`. `pl_vusb.sys` stores `PlVUsbControllerState` (`'Vusb'`) and `PL_VUSB_BROKER_STATE` (`'bLPu'`) in zeroed `NonPagedPoolNx` (`294,912` B peak across both in `v0.2.0` `0389b87` after doubling `PL_VUSB_MAX_URB_DATA` to `4096` B), forwards endpoint URBs through a manual `PendingUrbQueue` to the user-mode broker with cancellation (strictly completing URBs outside spinlocks), forwards controller user IOCTLs via `UdecxWdfDeviceTryHandleUserIoctl`, and serves the Microsoft OS 2.0 40 B BOS + 162 B Descriptor Set dynamically over EP0 for High-Speed `VENDOR_BULK` (`0x1209:0x0004`, `bcdUSB=0x0210`, 512 B bulk endpoints). Verified on `main` `0389b87` hosted run `50311844823` and KVM run `50311844841` (under Driver Verifier `0x001209bb`, `load: 2 / unload: 2`, `4` Special Pool, `294,912` B peak, `0` bugchecks), binding all 5 in-box class drivers (`usbprint`, `usbser`, `HidUsb`, `WINUSB`, `usbccgp`) and passing WinUSB empty-read timeout/cancellation and `1..4096` B bulk round-trip (using pinned SDK `3485783` in `0389b87`).
- **First Target — Virtual USB Printer Class (pid.codes private test `VID 0x1209`, `PID 0x0001` — for private testing only; not unique; never redistribute on physical hardware):**
  - Full-speed device (`bMaxPacketSize0 = 8`), Interface Class `0x07` / SubClass `0x01` / Protocol `0x02` (Bidirectional), Bulk OUT `0x01` (64 B), Bulk IN `0x81` (64 B).
  - Handles standard descriptors + printer-class EP0 control transfers (`GET_DEVICE_ID` `0xA1/0x00`, `GET_PORT_STATUS` `0xA1/0x01`, `SOFT_RESET` `0x21/0x02` with toggleable `USBD_STATUS_STALL_PID`).
  - **Verification Goal:** Unmodified Windows in-box `usbprint.sys` automatically binds to the virtual device, exposes `GUID_DEVINTERFACE_USBPRINT`, and allows both `PeripheralLink` and Windows Print Spooler (`spoolsv.exe`) to communicate with the Reference Label Printer (`PL-REF-LP1`) identically to physical USB hardware.
- **Additional Core USB Classes Supported on Same UdeCx Controller:**
  - CDC-ACM (`0x1209:0x0002`, binds `usbser.sys`).
  - HID (`0x1209:0x0003`, binds `hidusb.sys` -> `hidclass.sys`).
  - Vendor-Defined Bulk (`0x1209:0x0004`, binds `winusb.sys` via MS OS 2.0 BOS descriptor).
  - Composite Printer + CDC-ACM (`0x1209:0x0005`, IADs, binds `usbccgp.sys`).
- **On-Demand Fault Injection:** Malformed/truncated descriptors, EP0/Bulk endpoint STALL (`USBD_STATUS_STALL_PID`) + `CLEAR_FEATURE(ENDPOINT_HALT)`, short packets, delayed URB completion, bus reset (`UdecxUsbDeviceSignalFunctionWake` / reset notification), and surprise detach.

#### 3.2.3 KMDF Virtual HID Framework Driver (`windows/hid_vhf`)
- **Explicit Architectural Distinction:**
  - `pl_vhid_vhf` instantiates an OS-visible virtual HID device directly under `hidclass.sys` using `VhfCreate` / `VhfStart` / `VhfReadReportSubmit` (**Fidelity V3**).
  - **VHF is NOT USB host-controller emulation (Fidelity V4).** It does not exercise `ucx01000.sys`, `usbhub3.sys`, `hidusb.sys`, USB descriptors, USB endpoints, or URB stalls.
  - Use `pl_vhid_vhf` (V3) for lightweight HID report-descriptor and HID application testing; use `pl_vusb_udecx` with PID `0x0003` (V4) whenever USB-bus-level HID verification is required.
- **Operations & Functional Proof (`V3` Complete):** Supports three switchable HID personalities (`0x1209:0x0006` 8B `vendor8b`, `0x1209:0x0007` 32B `vendor32b`, `0x1209:0x0008` `gamepad`), accepts bounded HID report descriptors and Input reports over `PLK1` (`VhfReadReportSubmit`), handles `EvtVhfAsyncOperationGetInputReport` / `GetFeature` / `SetFeature` / `WriteReport`, provides `IOCTL_PL_POLL_EVENT` (manual queue) + `IOCTL_PL_CANCEL_ALL` + `EvtFileCleanup` session cleanup, ETW tracing (`GUID_PL_VHID_ETW_PROVIDER`), PnP/power callbacks, and `DEVICE_REMOVE` surprise-removal/restart teardown (`49391442238` hosted `windows-2025` & `49391442211` KVM Server 2025 Eval `0x001209bb`). Note: user-mode Output report writes use `WriteFile` because `vhf.sys` rejects `IOCTL_HID_SET_OUTPUT_REPORT` (`HidD_SetOutputReport`) with `STATUS_NOT_SUPPORTED`.

#### 3.2.4 KMDF NetAdapterCx Virtual Network Adapter (`windows/net_netadaptercx`)
- **Architecture:** KMDF + NetAdapterCx 2.x (`NetAdapterInitAllocate`, `NetAdapterCreate`, `NetAdapterStart`) implementing `EVT_PACKET_QUEUE_ADVANCE` for TX and RX rings.
- **Synthetic MAC & Isolation:** Assigns Locally Administered Unicast MACs strictly in `02:50:4C:xx:xx:xx` (RFC 9542 / IEEE 802 LAA). Operates strictly inside an isolated virtual network domain (RFC 5737 `192.0.2.0/24` / RFC 3849 `2001:db8::/32`); **never** bridges onto physical NICs and **never** installs default routes.
- **Capabilities & Functional Proof (`V3` Complete):** Programmatic link up/down/speed changes (`NetAdapterSetLinkState`), receive-filter capabilities (`NetAdapterSetReceiveFilterCapabilities` + `EvtAdapterSetReceiveFilter`), MTU configuration, L2 frame forwarding to/from the broker over `PLK1` (`PL_NET_OP_FRAME_TX/RX`) backed by a `299,008`-byte zeroed `NonPagedPoolNx` `PlVNetDatapath` (tag `'nLPu'`), `IOCTL_PL_POLL_EVENT` + `IOCTL_PL_CANCEL_ALL` + `EvtFileCleanup`, PnP/power callbacks, ETW tracing (`GUID_PL_VNET_ETW_PROVIDER`, `7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E14`), surprise removal + restart, and user-mode broker impairment injection (loss, duplication, delay, jitter, reordering, rate limiting). Verified with guest-socket UDP `192.0.2.2 <-> 192.0.2.1` TX/RX round-trip and route/bridge/forwarding isolation on hosted `windows-2025` (`50311844823`) and KVM Server 2025 Eval under Driver Verifier `0x001209bb` (`main` `0389b87` `50311844841`, `load: 2 / unload: 2`, `2` Special Pool, `299,008` B peak).

### 3.3 Windows Kernel Safety, IRQL, Cancellation, ACLs, Tracing & Signing

1. **IRQL & Pool Rules:**
   - Control-plane IOCTL handlers (`EvtIoDeviceControl`), `DriverEntry`, `EvtDeviceAdd`, and `EvtFileCreate` execute at `PASSIVE_LEVEL` (`PAGED_CODE()`).
   - UdeCx URB dispatch callbacks, VHF async callbacks, and NetAdapterCx TX/RX ring callbacks may execute at `DISPATCH_LEVEL`; large state (>64 KB, such as `PlVUsbControllerState`, `PL_VUSB_BROKER_STATE`, and `PlVNetDatapath`) and data touched at `DISPATCH_LEVEL` are allocated from `NonPagedPoolNx` (NEVER executable `NonPagedPool`) with explicit pool tags (`'Vusb'`, `'bLPu'`, `'hLPu'`, `'nLPu'`), while compact states (`<= 64 KB`, such as `pl_vnet`'s `104`-byte `PlVNetCoreState`) live inline in the non-paged WDF device context.
   - Spinlocks (`WdfSpinLockAcquire`/`Release`) protect queue/state transitions only; `WdfRequestComplete*` and `UdecxUrbComplete*` are NEVER invoked while holding a spinlock.
   - All integer size calculations use `<ntintsafe.h>` (`RtlULongAdd`, `RtlSizeTAdd`) in addition to `PeripheralLink-Contract` checked bounds.
2. **Cancellation, Double-Completion Prevention & Surprise Removal:**
   - Pending broker-pull requests and in-flight URBs/reads reside in manual WDF queues (`WdfIoQueueDispatchManual`) so WDF handles cancellation atomically without race-prone manual `WdfRequestMarkCancelableEx` transitions wherever possible.
   - Where custom cancellation is required, a single lock-protected state bit (`OWNED_BY_DRIVER` vs `CANCELLED` vs `COMPLETED`) guarantees every `WDFREQUEST` is completed **exactly once**.
   - `EvtFileCleanup` immediately purges all queues associated with the closing broker `session_id` (`WdfIoQueuePurgeSynchronously`), increments `device_generation`, and unplugs ephemeral virtual devices so no third-party app ever hangs waiting on a dead broker.
3. **Security & ACLs:**
   - Every control device (`\\.\PeripheralLinkSerialCtl`, `\\.\PeripheralLinkUsbCtl`, `\\.\PeripheralLinkHidCtl`, `\\.\PeripheralLinkNetCtl`) enforces an explicit SDDL via `WdfDeviceInitAssignSDDLString`:
     `D:P(A;;GA;;;SY)(A;;GA;;;BA)` (LocalSystem + Built-in Administrators only; extensible with a dedicated virtual-device service SID — **never** `WD`/Everyone or `AU`/Authenticated Users).
   - Arbitrary physical memory access, raw port I/O, and unsigned driver self-loading are strictly forbidden.
4. **ETW & WPP Tracing:**
   - `pl_vhid` (`GUID_PL_VHID_ETW_PROVIDER`, `7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E15`), `pl_vnet` (`GUID_PL_VNET_ETW_PROVIDER`, `7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E14`), `pl_vusb` (`GUID_PL_VUSB_ETW_PROVIDER`, `7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E13`) via `EtwRegister`/`EtwWrite`, and `pl_vserial` (`GUID_PL_VSERIAL_ETW_PROVIDER`, `7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E12`) via `EventRegister`/`EventWrite` emit ETW diagnostics across driver lifecycle, PnP/power, session cleanup, IOCTLs, and async callbacks.
5. **Verification & Static Analysis (VM Only):**
   - SAL 2.0 annotations + MSVC `/analyze` + CodeQL driver suites (`mustfix.qls`, `recommended.qls` — replacing deprecated Static Driver Verifier).
   - Runtime Driver Verifier (Standard Settings, Special Pool, Pool Tracking, Force IRQL Checking, I/O Verification, Deadlock Detection) + WDF Verifier enabled **strictly inside disposable snapshot-capable Windows VMs**.
6. **Signing & Test-Signing Prerequisites:**
   - Development/test loading requires an isolated disposable VM with Secure Boot disabled and test-signing enabled (`bcdedit /set testsigning on`), test-signed with an ephemeral VM-local throwaway certificate (`New-SelfSignedCertificate` / `inf2cat` / `signtool`). **Never disable Driver Signature Enforcement or Secure Boot on the developer host.**
   - **Release Packaging:** Release archives carry unsigned driver binaries only; no third-party attestation or hardware trust is claimed.
7. **CI Build, Packaging, Analysis & Rig Status (`main` `0389b87` `50311844823`/`50311844841`):** MSBuild `.vcxproj` projects compile and link all 4 WDF drivers (`Release|x64`, `/W4 /WX`, NuGet WDK `10.0.26100.6584`, `KMDF 1.33`, `UMDF 2.33`, `UdeCx 1.1`, `NetAdapterCx 2.5`) with `0` MSVC `/analyze` warnings, `InfVerif /v /u` + `Inf2Cat` + `signtool verify /v /pa` passing on all 4 packages, and `0` CodeQL findings (`mustfix.qls` 31 rules, `recommended.qls` 106 rules). All four Windows drivers are complete: `pl_vhid` (`V3`, `hidclass.sys`), `pl_vserial` (`V3`, UMDF 2.33 COM port, framework verifier `VerifierOn=1` readback, `.NET SerialPort` oracle & `pl-cli` `discover`/`send`), `pl_vnet` (`V3`, NetAdapterCx 2.5 virtual NIC, UDP `192.0.2.2 <-> 192.0.2.1` TX/RX round-trip & isolation, KVM Driver Verifier `0x001209bb` `2/2/2` Special Pool `299,008` B), and `pl_vusb` (`V4`, UdeCx 1.1 virtual USB controller, manual broker URB queue, MS OS 2.0 descriptors, 5 in-box class drivers bound, WinUSB bulk round-trip & timeout/cancellation, KVM Driver Verifier `0x001209bb` `4` Special Pool `294,912` B peak), each test-signed with a throwaway certificate and loaded in a disposable virtual machine (KMDF drivers under Driver Verifier `0x001209bb` in `50311844841`) with zero bugchecks or minidumps (`docs/VERIFICATION.md`).

---

## 4. Linux Virtualization Architecture

Linux is the reference platform for native virtualization because mainline Linux provides rich, audited virtual hardware subsystems. Project B integrates these existing subsystems first via user-mode adapters and orchestration scripts.

### 4.1 Subsystem Integrations

| Interface Family | Linux Mechanism | Fidelity | Privileges | Capabilities & Documented Limitations |
|---|---|---|---|---|
| **Serial** | `openpty` / `/dev/ptmx` -> `/dev/pts/N` + `termios` + `TIOCPKT` | **V3** | Standard user | **Available on current WSL2 host.** Reproduces OS TTY device node, `termios` settings storage, non-blocking I/O, `poll`/`epoll`, `HUP` on close, independent `stty`/Python/POSIX clients. **Does NOT reproduce** electrical signaling, true hardware baud-rate timing (unless broker throttles bytes), hardware CTS/DSR/DCD/RI modem lines, or real UART framing/parity error interrupts. |
| **USB (Bus)** | `dummy_hcd` + USB Gadget ConfigFS (`/sys/kernel/config/usb_gadget`) + `f_printer` / `f_acm` / `f_hid` + FunctionFS (`f_fs`) + SourceSink/Loopback (`f_ss_lb`) | **V4** | Root / Linux VM | **Verified live in Linux `6.12.121` (`KASAN`+`UBSAN`+`lockdep`) KVM guest (`49121036986` on `main` `dfcd4fc`):** `pl_usb_virt.sh` exchanges bidirectional **V4** data over `dummy_hcd` ConfigFS `printer` (`usblp`), `acm` (`cdc_acm`), and `hid` (`usbhid`), while `composite` only binds and `sslb` only enumerates (`0` `dmesg` warnings). |
| **USB (Remote/Bus)** | `usbip_vhci_hcd` + User-mode `PLK1`-to-USB/IP Server | **V4** | Root / Linux VM | Attaches virtual USB devices from user space over loopback USB/IP protocol (`OP_REQ_DEVLIST`, `OP_REQ_IMPORT`, `USBIP_CMD_SUBMIT`) without writing any custom kernel module (`usbip-core` + `vhci-hcd` verified loadable in `49121036986`). |
| **USB HID (V3)** | `UHID` (`/dev/uhid`) | **V3** | `input`/root | **Verified live in all 3 KVM guests (`49121036986` on `main` `dfcd4fc`):** user-space virtual HID device directly under `hid-generic`/`hidraw` (`UHID_CREATE2` + `UHID_INPUT2` -> `/dev/hidrawN`). Explicitly **V3** (not V4 USB controller emulation), mirroring the Windows VHF distinction. |
| **Parallel** | `parport_pc` + `ppdev` (`/dev/parport*`) inside QEMU guest | **V4** | `lp` group / VM | Exercises `PPCLAIM`, `PPNEGOT` (Nibble, Byte, ECP, EPP), `PPGETSTATUS`, `PPWCONTROL`, `PPSETMODE`, and `PPRELEASE` against QEMU `isa-parallel`/`pci-parallel` backed by Project A's parallel device model. |
| **Bluetooth** | `hci_vhci` (`/dev/vhci`) + BlueZ `btvirt` + `btmon` (`btsnoop` v1) | **V3 (current) / V4 (target)** | Root / Linux VM | **V3 in all 3 KVM guests (`49121036986` on `main` `dfcd4fc`):** `pl_bt_virt.sh` creates dual-mode virtual `hciN` controllers via `/dev/vhci`, queries via `btmgmt`, and captures `btsnoop` traces with `0` `dmesg` warnings; nothing connects or exchanges traffic yet (V4 waits for `AF_BLUETOOTH` RFCOMM/L2CAP traffic across the controllers). |
| **Ethernet / IP** | Isolated `netns` (`CLONE_NEWNET`) + `veth` pairs + Linux bridges + `/dev/net/tun` (TUN/TAP) + `tc netem` | **V3** | Root or rootless `unshare -Urn` | **Verified live (`scripts/verify_linux_v3.sh`, CI `49121036997` & cloud guest `49121036986`):** (`CONFIG_NET_NS=y`, `CONFIG_VETH=y`, `/dev/net/tun`, `ip`, `tc` verified present). Assigns RFC 5737 (`192.0.2.0/24`) and RFC 3849 (`2001:db8::/32`) strictly inside isolated namespaces; never modifies host routes or bridges physical NICs. `tc netem` injects deterministic loss, duplication, delay, jitter, reordering, and rate caps. |
| **Wi-Fi** | `mac80211_hwsim` + `nl80211`/`cfg80211` + `hostapd` + `wpa_supplicant` | **V4** | Root / Linux VM | **Verified live in all 3 KVM guests (`49121036986` on `main` `dfcd4fc`):** `pl_wifi_virt.sh` creates paired virtual 802.11 radios in isolated AP/STA namespaces (`pl-wifi-ap`/`pl-wifi-sta`), completes WPA2 association, scan, `192.0.2.1 <-> 192.0.2.2` UDP exchange, mismatched-PSK auth rejection, and clean module unload with `0` `dmesg` warnings. |

### 4.2 Linux Control Plane, Tracepoints & GPLv2 Kernel Module Policy

- **Control Plane:** User-mode orchestrators configure kernel subsystems through standard interfaces (`ConfigFS`, `sysfs`, `rtnetlink`, `nl80211`, `/dev/vhci`, `/dev/net/tun`, `/dev/ptmx`). Because a POSIX PTY cannot carry modem-control lines, one small out-of-tree null-modem TTY pair kernel module (`linux/kmod/pl_vtty/`, isolated under a separate `GPL-2.0-only` license) is shipped; it exposes `/dev/plvttyN` pairs with cross-wired modem lines (`DTR -> DSR + DCD`, `RTS -> CTS`), break signaling, `TIOCMIWAIT`, `TIOCGICOUNT`, and Contract `PLK1` error-injection IOCTLs (`PL_VTTY_IOC_TRANSACT`), verified **V3** in `linux-guest-rig.yml` (`main` `0389b87` `50311844882` on Ubuntu `6.8` generic and pinned `6.12.122` `KASAN`+`UBSAN`+`lockdep`, `checkpatch.pl --strict` `0/0/0`, `sparse` `0` warnings, KUnit `3/3`, `SDK_PL_VTTY_V3_OK`, `0` `dmesg` warnings).
- **Truthful License Separation:**
  - User-mode Linux adapters, broker, and CLI tools are licensed under the **MIT License**.
  - Any out-of-tree Linux kernel module (`linux/kmod/*.c`) is strictly licensed **GPL-2.0-only** (`MODULE_LICENSE("GPL")`), explicitly declaring supported LTS kernel version ranges (e.g. `6.6.x`–`6.18.x`) with zero assumption of in-kernel ABI stability across kernel releases. A permissive user-mode license is NEVER used to misrepresent GPL-only kernel symbols.
- **Linux Kernel Verification (VM Only):** KUnit tests for in-kernel `PLK1` validation, plus runtime `KASAN`, `KCSAN`, and `lockdep` inside disposable Linux VMs.

---

## 5. Full-System Emulation — QEMU QMP Orchestration

QEMU provides hardware-controller-level (**V4**) emulation across both Windows and Linux guests using stock, unmodified guest OS drivers:

1. **Process & Lifecycle Control (`qemu/qmp_orchestrator`):**
   - Spawns `qemu-system-x86_64` as an isolated child process with `-nodefaults -nographic -snapshot` (ephemeral CoW overlay protecting base images) and a private QMP JSON socket (`-qmp unix:<run_dir>/qmp.sock,server=on,wait=off` or loopback TCP on Windows).
   - Executes strict QMP handshake (`qmp_capabilities`), correlates every command with bounded timeouts, supports snapshot save/restore (`savevm`/`loadvm`), `system_reset`, guest serial/console log harvesting, crash artifact collection, and guaranteed child-process termination on exit or cancellation.
2. **Emulated Controller Wiring to Project A Models:**
   - **Serial UART (V4):** `-chardev socket,id=plser0,... -device isa-serial,chardev=plser0` (or `pci-serial`) -> exercises real 16550A FIFO/LCR/MCR/MSR/LSR registers under guest `8250.ko` or `serial.sys`.
   - **Parallel Port (V4):** `-chardev socket,id=plpar0,... -device isa-parallel,chardev=plpar0` (or `pci-parallel`) -> exercises real IEEE 1284 status/control ports under guest `parport_pc`/`ppdev` or `parport.sys`.
   - **USB Host Controller (V4):** `-device qemu-xhci,id=xhci0` with hot-plug `device_add` / `device_del` of `usb-redir` (connected to Project A's `usbredir` server exposing `PL-REF-LP1` and composite models) plus `usb-serial`, `usb-hid`, and `usb-storage` test fixtures.
   - **Ethernet NIC (V4):** `-device e1000e` or `virtio-net-pci` attached strictly to isolated QEMU socket/user virtual networks (never bridged to host physical LAN).
3. **Guest Image Policy:** Repository provides reproducible image build/fetch recipes (`qemu/scripts/build_guest_image.sh` for minimal Linux initramfs/cloud images) and **never** redistributes OS binaries or proprietary disk images.
4. **Determinism Caveat:** QEMU guest scheduling and cross-VM timing are explicitly logged as observed non-deterministic timing, never claimed deterministic.
5. **QEMU Status:** QEMU/KVM runs in CI guest rigs (`linux-guest-rig.yml`, `windows-guest-rig.yml`). The QMP client, protocol parser, command sequencer, and lifecycle teardown are currently verified against a deterministic mock QMP server (`V2` mock), while live QEMU guest orchestration via `pl_qemu_orchestrator` remains open (`docs/VERIFICATION.md`).

---

## 6. macOS Scope

- **Zero Driver Work in This Release:** `PeripheralLink-Virtualization` builds **no** macOS Kernel Extensions (KEXTs) and **no** DriverKit System Extensions.
- macOS support is limited strictly to Project A's user-mode client SDK, portable V1/V2 simulation, and V3 POSIX PTY serial pairs. Because no macOS host is available in the current environment, macOS portability is maintained via standard POSIX abstractions and honestly tracked as unverified/blocked on this host.

---

## 7. Security Boundary & Threat Mitigations

| Threat | Mitigation Enforced in Project B |
|---|---|
| Malformed / integer-overflow `PLK1` frames from user mode | Canonical `PeripheralLink-Contract` decoder checks `buf_len >= 64`, magic, version, `header_size == 64`, reserved flags, `payload_length <= 1 MiB`, overflow-safe `payload_length <= buf_len - header_size`, and IEEE 802.3 CRC-32 before touching any field. |
| Shared-memory TOCTOU double-fetch | Buffered kernel copy (`METHOD_BUFFERED` on Windows; `copy_from_user`/Netlink on Linux) before validation; zero user pointers or OS handles on wire. |
| Cancellation / double-completion / UAF races in drivers | Manual WDF queues + single atomic ownership transition + `WdfIoQueuePurgeSynchronously` + monotonic `device_generation` counter checks. |
| Unauthorized local user accessing virtual driver control plane | Strict SDDL (`SY`/`BA` + service SID) on Windows; `0660 root:peripherallink` on Linux; zero world-writable device nodes. |
| Host network, driver, or wireless disruption | Virtual NICs/namespaces isolated to RFC 5737/3849; never alter host routes, bridge physical NICs, detach real hardware drivers, disable Secure Boot/DSE on host, or modify host Wi-Fi profiles. |
| Physical vs. virtual authorization confusion | Virtual device instances carry explicit test-designated identifiers (pid.codes `VID 0x1209` / `PID 0x0001`–`0x000F`, `PEN 32473`, `02:50:4C:*`) and separate authorization domain flags from physical hardware. |
