#!/bin/sh
# In-guest Linux V4 Kernel-Module Verification Script.
# Intended strictly for execution inside a disposable Linux QEMU VM carrying mainline
# kernel modules (dummy_hcd, libcomposite, usbip-core, vhci-hcd, hci_vhci, mac80211_hwsim, ppdev).
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VIRT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
WS_ROOT="$(cd "$VIRT_ROOT/.." && pwd)"

echo "=== PeripheralLink Linux V4 In-Guest Kernel Verification ==="
echo "Kernel: $(uname -srm)"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: Must run as root inside the disposable Linux V4 VM." >&2
    exit 3
fi

# 1. Verify V3 PTY serial & isolated netns/veth baseline first
echo "--- [1/5] Linux V3 PTY Serial & Isolated netns/veth ---"
sh "$VIRT_ROOT/scripts/verify_linux_v3.sh"

# 2. Load and test V4 USB Gadget (dummy_hcd + ConfigFS Printer Class 0x07, pid.codes VID 0x1209)
echo "--- [2/5] Linux V4 USB (dummy_hcd + ConfigFS) ---"
sh "$VIRT_ROOT/linux/usb/pl_usb_virt.sh" preflight
sh "$VIRT_ROOT/linux/usb/pl_usb_virt.sh" gadget-up printer
lsusb -d 1209: || true
sh "$VIRT_ROOT/linux/usb/pl_usb_virt.sh" gadget-down

# 3. Load and test V4 Virtual Bluetooth HCI (hci_vhci / BlueZ btvirt)
echo "--- [3/5] Linux V4 Virtual Bluetooth HCI (hci_vhci) ---"
sh "$VIRT_ROOT/linux/bluetooth/pl_bt_virt.sh" preflight
sh "$VIRT_ROOT/linux/bluetooth/pl_bt_virt.sh" create 1 dual
sh "$VIRT_ROOT/linux/bluetooth/pl_bt_virt.sh" list
sh "$VIRT_ROOT/linux/bluetooth/pl_bt_virt.sh" remove all

# 4. Load and test V4 Virtual Wi-Fi (mac80211_hwsim in isolated namespaces)
echo "--- [4/5] Linux V4 Virtual Wi-Fi (mac80211_hwsim) ---"
sh "$VIRT_ROOT/linux/wifi/pl_wifi_virt.sh" preflight
PL_WIFI_TEST_PSK="$(head -c 16 /dev/urandom | od -An -tx1 | tr -d ' \n')" \
    sh "$VIRT_ROOT/linux/wifi/pl_wifi_virt.sh" create wpa2
sh "$VIRT_ROOT/linux/wifi/pl_wifi_virt.sh" status
sh "$VIRT_ROOT/linux/wifi/pl_wifi_virt.sh" remove

# 5. Full 4-repo GCC build & SDK test suite inside V4 guest
echo "--- [5/5] Full 4-Repo SDK Build & Verification ---"
if [ -f "$WS_ROOT/PeripheralLink/scripts/verify_linux_full.sh" ]; then
    sh "$WS_ROOT/PeripheralLink/scripts/verify_linux_full.sh"
fi

echo "LINUX_V4_IN_GUEST_VERIFICATION_COMPLETE"
