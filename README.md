# PeripheralLink-Virtualization

**Virtual serial ports, network adapters, USB and HID devices, Bluetooth and Wi-Fi radios for testing software that talks to hardware, without the hardware.** The operating system sees them as real devices, so your program runs unchanged.

Latest release: [`v0.6.1`](https://github.com/mkduncan/PeripheralLink-Virtualization/releases/tag/v0.6.1), a pre-1.0 preview for Windows x64 and Linux x64. It works on its own and is tested together with the [PeripheralLink SDK](https://github.com/mkduncan/PeripheralLink).

> **Use the Windows drivers only in a virtual machine that you can throw away.** The archives hold unsigned drivers. In CI they are test-signed with a throwaway certificate and loaded in disposable virtual machines. Never load them, or change network settings for them, on a computer that you use every day.

## What is in it

| Virtual device | System | How it is made | Tested with |
|---|---|---|---|
| Serial port that answers a small demo protocol | Linux | pseudoterminal (`linux/serial`) | `stty`, Python, `pl-cli` |
| Null-modem serial pair with modem lines | Linux 6.6 and 6.12 | kernel module (`linux/kmod/pl_vtty`, GPL-2.0-only) | kernel self-tests, `pl-cli` |
| Serial port, alone or as a pair | Windows | user-mode driver (`windows/serial_umdf`) | .NET `SerialPort`, `pl-cli` |
| Network adapter | Windows | kernel driver (`windows/net_netadaptercx`) | UDP between two Windows guests |
| USB devices: printer, serial, HID, WinUSB, composite | Windows | kernel driver (`windows/usb_udecx`) | Windows' own class drivers |
| HID device | Windows | kernel driver (`windows/hid_vhf`) | input, output and feature reports |
| USB printer, serial and HID | Linux | `dummy_hcd` and ConfigFS (`linux/usb`) | data in both directions |
| Wi-Fi network with WPA2 | Linux | `mac80211_hwsim` (`linux/wifi`) | association, wrong password, UDP |
| Bluetooth adapters | Linux | `hci_vhci` (`linux/bluetooth`) | adapter creation, packet trace |
| Separate network with delay and loss | Linux | namespaces and `veth` (`linux/network`) | TCP, `netem` |
| Virtual machines and their devices | Windows, Linux | QEMU control program (`qemu`) | plugging devices in and out (Linux); a simulated QEMU only (Windows) |

Known limits:
- **Windows serial driver:** when a program waits for a line event and cancels the wait at once with `SetCommMask(handle, 0)`, Windows can deliver the two calls in the wrong order and return error 87 (22 of 1,000 trials). Cancel with `CancelIoEx` instead.
- **Two Windows guests exchanging UDP in both directions at the same time** lost a few datagrams in two CI runs before `v0.6.1`, and none in ten passes since ([`docs/VERIFICATION.md`](docs/VERIFICATION.md)).
- **Bluetooth and Wi-Fi on Windows** are design notes only, because Windows has no virtual radio to build on.
- **USB devices** use the test identifiers of [pid.codes](https://pid.codes/1209/0001/) (`0x1209:0x0001` to `0x000F`), which must not be used in products.

[`docs/STATUS.md`](docs/STATUS.md) has the details: what each part supports, its fidelity level, and the CI run that showed it. V3 means a virtual device that the operating system treats as a real one; V4 means a virtual bus or controller below the system's own, unmodified drivers.

## License

[MIT](LICENSE), except the Linux kernel module `linux/kmod/pl_vtty/`, which is [GPL-2.0-only](linux/kmod/pl_vtty/LICENSE).

---

## Build & Local Verification (Hardware-Free, Standard User)

### 1. In-Process Driver-Core & Mock-QMP Tests (Windows `x64` & Linux `x86_64`, No Drivers or Admin Needed)
```powershell
cmake -S . -B build/msvc-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/msvc-x64 -j 4
ctest --test-dir build/msvc-x64 --output-on-failure
```
Runs 3 CTest suites (`virt_serial_net_cores`, `virt_usb_hid_cores`, `virt_qemu_qmp`). These test the platform-independent C11 state machines and the QMP client against a local mock QMP server; they do **not** install or load Windows WDF drivers.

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
