#!/usr/bin/env bash
# PeripheralLink-Virtualization — In-Guest Verification of Linux V3/V4 Device Scripts.
# Executed as root inside KVM guests (virtme-ng generic, Ubuntu cloud guest, 6.12 debug kernel).
set -euo pipefail

VIRT_BUNDLE="${1:?Usage: verify_linux_v4_devices.sh <virt_bundle_root> <out_json_path> [--require-dummy-hcd]}"
OUT_JSON="${2:?Usage: verify_linux_v4_devices.sh <virt_bundle_root> <out_json_path> [--require-dummy-hcd]}"
REQUIRE_DUMMY_HCD=0
if [ "${3:-}" = "--require-dummy-hcd" ]; then
    REQUIRE_DUMMY_HCD=1
fi

USB_SCRIPT="$VIRT_BUNDLE/linux/usb/pl_usb_virt.sh"
BT_SCRIPT="$VIRT_BUNDLE/linux/bluetooth/pl_bt_virt.sh"
WIFI_SCRIPT="$VIRT_BUNDLE/linux/wifi/pl_wifi_virt.sh"

for s in "$USB_SCRIPT" "$BT_SCRIPT" "$WIFI_SCRIPT"; do
    test -f "$s" || { echo "ERROR: Missing script: $s" >&2; exit 1; }
done

mkdir -p "$(dirname "$OUT_JSON")"

cleanup_all() {
    sh "$WIFI_SCRIPT" remove >/dev/null 2>&1 || true
    sh "$BT_SCRIPT" remove all >/dev/null 2>&1 || true
    sh "$USB_SCRIPT" gadget-down all >/dev/null 2>&1 || true
    rm -f /tmp/pl-bt-v4.btsnoop
}
trap cleanup_all EXIT

# ---------------------------------------------------------------------------
# Check A — UHID (/dev/uhid, V3) live UHID_CREATE2 + UHID_INPUT2 -> /dev/hidrawN
# ---------------------------------------------------------------------------
echo "=== [V3] Check A: UHID (/dev/uhid) live hidraw round-trip ==="
modprobe uhid 2>/dev/null || true
modprobe hid_generic 2>/dev/null || true
sh "$USB_SCRIPT" uhid-check

UHID_RESULT="$(python3 - <<'PY'
import glob, os, select, struct, time

# 31-byte synthetic Vendor-Defined (0xFF00) descriptor matching pl_usb_virt.sh write_hid_report_desc
REPORT_DESC = (
    b"\x06\x00\xff\x09\x01\xa1\x01\x85\x01\x15\x00\x26\xff\x00\x75\x08"
    b"\x95\x08\x09\x02\x81\x02\x09\x03\x91\x02\x09\x04\xb1\x02\xc0"
)
UHID_DESTROY = 1
UHID_CREATE2 = 11
UHID_INPUT2 = 12
UHID_EVENT_SIZE = 4376

def find_pl_hidraw():
    for ue in sorted(glob.glob("/sys/class/hidraw/hidraw*/device/uevent")):
        try:
            txt = open(ue, "r", encoding="utf-8", errors="ignore").read()
        except OSError:
            continue
        if "00001209:00000003" in txt.upper():
            name = ue.split("/")[4]
            return name
    return None

def ensure_hidraw_node(name):
    dev_path = f"/dev/{name}"
    if os.path.exists(dev_path):
        return dev_path
    dev_mm = open(f"/sys/class/hidraw/{name}/dev", "r", encoding="utf-8").read().strip()
    major, minor = (int(x) for x in dev_mm.split(":"))
    import stat
    try:
        os.mknod(dev_path, stat.S_IFCHR | 0o600, os.makedev(major, minor))
    except FileExistsError:
        pass
    return dev_path

ufd = os.open("/dev/uhid", os.O_RDWR | os.O_NONBLOCK)
try:
    create_ev = struct.pack(
        "<L128s64s64sHHLLLL4096s",
        UHID_CREATE2,
        b"PL-UHID-TEST",
        b"uhid-pl-0",
        b"PL-UHID-0001",
        len(REPORT_DESC),
        0x03,        # BUS_USB
        0x1209,      # pid.codes test VID
        0x0003,      # test HID PID
        0x0100,
        0,
        REPORT_DESC,
    )
    assert len(create_ev) == UHID_EVENT_SIZE, f"Unexpected struct size {len(create_ev)}"
    os.write(ufd, create_ev)

    hidraw_name = None
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        hidraw_name = find_pl_hidraw()
        if hidraw_name:
            break
        time.sleep(0.1)
    assert hidraw_name, "UHID device did not register /sys/class/hidraw/hidraw*"
    hidraw_dev = ensure_hidraw_node(hidraw_name)

    hfd = os.open(hidraw_dev, os.O_RDWR | os.O_NONBLOCK)
    try:
        # Drain any initial UHID_START/UHID_OPEN control events, then submit an input report
        time.sleep(0.1)
        payload = b"\x01PLUHID78"
        inp_ev = struct.pack("<LH4096s", UHID_INPUT2, len(payload), payload)
        inp_ev += b"\x00" * (UHID_EVENT_SIZE - len(inp_ev))
        os.write(ufd, inp_ev)

        r, _, _ = select.select([hfd], [], [], 2.0)
        assert r, f"Timed out waiting for input report on {hidraw_dev}"
        got = os.read(hfd, 64)
        assert got == payload, f"UHID hidraw mismatch: expected {payload!r}, got {got!r}"
        print(f"pass:{hidraw_dev}")
    finally:
        os.close(hfd)

    destroy_ev = struct.pack("<L", UHID_DESTROY) + b"\x00" * (UHID_EVENT_SIZE - 4)
    os.write(ufd, destroy_ev)
finally:
    os.close(ufd)
PY
)"
echo "Check A OK: $UHID_RESULT"

# ---------------------------------------------------------------------------
# Check B — dummy_hcd + ConfigFS USB & HID Gadgets (pl_usb_virt.sh, V4)
# ---------------------------------------------------------------------------
echo "=== [V4] Check B: dummy_hcd + ConfigFS gadgets ==="
DUMMY_STATUS="skipped_absent_in_ubuntu_generic"
PRINTER_OK=false
ACM_OK=false
HID_OK=false
COMPOSITE_OK=false
SSLB_OK=false

if modinfo dummy_hcd >/dev/null 2>&1; then
    for m in usblp cdc_acm usbhid hid_generic; do
        modprobe "$m" 2>/dev/null || true
    done
    sh "$USB_SCRIPT" preflight

    wait_usb_vid_pid() {
        local want_vid="$1" want_pid="$2"
        python3 - "$want_vid" "$want_pid" <<'PY'
import glob, os, sys, time
vid, pid = sys.argv[1].lower(), sys.argv[2].lower()
deadline = time.monotonic() + 8.0
while time.monotonic() < deadline:
    for d in sorted(glob.glob("/sys/bus/usb/devices/*")):
        vp = os.path.join(d, "idVendor")
        pp = os.path.join(d, "idProduct")
        if os.path.isfile(vp) and os.path.isfile(pp):
            v = open(vp, "r", encoding="utf-8").read().strip().lower()
            p = open(pp, "r", encoding="utf-8").read().strip().lower()
            if v == vid and p == pid:
                print(d)
                sys.exit(0)
    time.sleep(0.1)
sys.exit(1)
PY
    }

    # 1. printer (0x1209:0x0001 -> usblp + /dev/g_printer0)
    echo "--- USB gadget: printer (0x1209:0x0001) ---"
    sh "$USB_SCRIPT" gadget-up printer
    udev_path="$(wait_usb_vid_pid 1209 0001)"
    for _ in $(seq 1 50); do
        if [ -e "$udev_path:1.0/driver" ]; then break; fi
        sleep 0.1
    done
    drv_name="$(basename "$(readlink -f "$udev_path:1.0/driver")")"
    test "$drv_name" = "usblp" || { echo "ERROR: printer bound to $drv_name instead of usblp" >&2; exit 1; }
    if [ ! -e /dev/usb/lp0 ] && [ ! -e /dev/lp0 ] && [ -r /sys/class/usbmisc/lp0/dev ]; then
        mm="$(cat /sys/class/usbmisc/lp0/dev)"
        mkdir -p /dev/usb
        mknod /dev/usb/lp0 c "${mm%%:*}" "${mm##*:}"
    fi
    if [ ! -e /dev/g_printer0 ] && [ -r /sys/class/usb_printer_gadget/g_printer0/dev ]; then
        mm="$(cat /sys/class/usb_printer_gadget/g_printer0/dev)"
        mknod /dev/g_printer0 c "${mm%%:*}" "${mm##*:}"
    fi
    LP_DEV="/dev/usb/lp0"
    [ -c "$LP_DEV" ] || LP_DEV="/dev/lp0"
    test -c "$LP_DEV"
    test -c /dev/g_printer0
    python3 - "$LP_DEV" /dev/g_printer0 <<'PY'
import os, select, sys
hfd = os.open(sys.argv[1], os.O_RDWR | os.O_NONBLOCK)
gfd = os.open(sys.argv[2], os.O_RDWR | os.O_NONBLOCK)
try:
    req = b"@ID?\r\n"
    assert os.write(hfd, req) == len(req)
    r, _, _ = select.select([gfd], [], [], 3.0)
    assert r, "Timeout reading printer request at /dev/g_printer0"
    got_req = os.read(gfd, 64)
    assert got_req == req, f"Printer H->G mismatch: {got_req!r}"

    resp = b"PL-REF-LP1 V4 OK\r\n"
    assert os.write(gfd, resp) == len(resp)
    r, _, _ = select.select([hfd], [], [], 3.0)
    assert r, "Timeout reading printer response at host usblp"
    got_resp = os.read(hfd, 64)
    assert got_resp == resp, f"Printer G->H mismatch: {got_resp!r}"
finally:
    os.close(hfd)
    os.close(gfd)
PY
    sh "$USB_SCRIPT" gadget-down printer
    PRINTER_OK=true

    # 2. acm (0x1209:0x0002 -> cdc_acm + /dev/ttyGS0)
    echo "--- USB gadget: acm (0x1209:0x0002) ---"
    sh "$USB_SCRIPT" gadget-up acm
    udev_path="$(wait_usb_vid_pid 1209 0002)"
    for _ in $(seq 1 50); do
        if [ -e "$udev_path:1.0/driver" ] && [ -e /dev/ttyACM0 ] && [ -e /dev/ttyGS0 ]; then break; fi
        sleep 0.1
    done
    test -c /dev/ttyACM0
    test -c /dev/ttyGS0
    python3 - /dev/ttyACM0 /dev/ttyGS0 <<'PY'
import os, select, sys, termios
def set_raw(fd):
    attrs = termios.tcgetattr(fd)
    attrs[0] &= ~(termios.BRKINT | termios.ICRNL | termios.INPCK | termios.ISTRIP | termios.IXON)
    attrs[1] &= ~termios.OPOST
    attrs[2] |= termios.CS8
    attrs[3] &= ~(termios.ECHO | termios.ICANON | termios.IEXTEN | termios.ISIG)
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)

hfd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
gfd = os.open(sys.argv[2], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
try:
    set_raw(hfd)
    set_raw(gfd)
    m1 = b"PL-ACM-H2G\n"
    os.write(hfd, m1)
    r, _, _ = select.select([gfd], [], [], 3.0)
    assert r, "Timeout reading ACM H->G"
    g1 = os.read(gfd, 64)
    assert g1 == m1, f"ACM H->G mismatch: {g1!r}"

    m2 = b"PL-ACM-G2H\n"
    os.write(gfd, m2)
    r, _, _ = select.select([hfd], [], [], 3.0)
    assert r, "Timeout reading ACM G->H"
    g2 = os.read(hfd, 64)
    assert g2 == m2, f"ACM G->H mismatch: {g2!r}"
finally:
    os.close(hfd)
    os.close(gfd)
PY
    sh "$USB_SCRIPT" gadget-down acm
    ACM_OK=true

    # 3. hid (0x1209:0x0003 -> usbhid + /dev/hidg0)
    echo "--- USB gadget: hid (0x1209:0x0003) ---"
    sh "$USB_SCRIPT" gadget-up hid
    udev_path="$(wait_usb_vid_pid 1209 0003)"
    for _ in $(seq 1 50); do
        if [ -e "$udev_path:1.0/driver" ] && [ -e /dev/hidg0 ]; then break; fi
        sleep 0.1
    done
    test -c /dev/hidg0
    python3 - /dev/hidg0 <<'PY'
import glob, os, select, stat, sys, time
hidg = sys.argv[1]
hidraw_dev = None
deadline = time.monotonic() + 5.0
while time.monotonic() < deadline and not hidraw_dev:
    for ue in sorted(glob.glob("/sys/class/hidraw/hidraw*/device/uevent")):
        txt = open(ue, "r", encoding="utf-8", errors="ignore").read()
        if "00001209:00000003" in txt.upper():
            name = ue.split("/")[4]
            dev_path = f"/dev/{name}"
            if not os.path.exists(dev_path):
                mm = open(f"/sys/class/hidraw/{name}/dev", "r", encoding="utf-8").read().strip()
                os.mknod(dev_path, stat.S_IFCHR | 0o600, os.makedev(*(int(x) for x in mm.split(":"))))
            hidraw_dev = dev_path
            break
    time.sleep(0.1)
assert hidraw_dev, "USB HID gadget did not expose /dev/hidraw*"
hfd = os.open(hidraw_dev, os.O_RDWR | os.O_NONBLOCK)
gfd = os.open(hidg, os.O_RDWR | os.O_NONBLOCK)
try:
    rep_in = b"\x01PLUSBHID"
    assert os.write(gfd, rep_in) == len(rep_in)
    r, _, _ = select.select([hfd], [], [], 3.0)
    assert r, "Timeout reading USB HID IN report"
    got_in = os.read(hfd, 64)
    assert got_in == rep_in, f"USB HID IN mismatch: {got_in!r}"

    rep_out = b"\x01PLHIDOUT"
    assert os.write(hfd, rep_out) == len(rep_out)
    r, _, _ = select.select([gfd], [], [], 3.0)
    assert r, "Timeout reading USB HID OUT report at /dev/hidg0"
    got_out = os.read(gfd, 64)
    assert got_out == rep_out, f"USB HID OUT mismatch: {got_out!r}"
finally:
    os.close(hfd)
    os.close(gfd)
PY
    sh "$USB_SCRIPT" gadget-down hid
    HID_OK=true

    # 4. composite (0x1209:0x0005 -> usblp + cdc_acm)
    echo "--- USB gadget: composite (0x1209:0x0005) ---"
    sh "$USB_SCRIPT" gadget-up composite
    udev_path="$(wait_usb_vid_pid 1209 0005)"
    for _ in $(seq 1 50); do
        if [ -e "$udev_path:1.0/driver" ] && [ -e "$udev_path:1.1/driver" ]; then break; fi
        sleep 0.1
    done
    drv0="$(basename "$(readlink -f "$udev_path:1.0/driver")")"
    drv1="$(basename "$(readlink -f "$udev_path:1.1/driver")")"
    test "$drv0" = "usblp"
    test "$drv1" = "cdc_acm"
    sh "$USB_SCRIPT" gadget-down composite
    COMPOSITE_OK=true

    # 5. sslb (0x1209:0x0006 -> SourceSink + Loopback usbfs node)
    echo "--- USB gadget: sslb (0x1209:0x0006) ---"
    sh "$USB_SCRIPT" gadget-up sslb
    udev_path="$(wait_usb_vid_pid 1209 0006)"
    bnum="$(printf '%03d' "$(cat "$udev_path/busnum")")"
    dnum="$(printf '%03d' "$(cat "$udev_path/devnum")")"
    test -c "/dev/bus/usb/${bnum}/${dnum}"
    sh "$USB_SCRIPT" gadget-down sslb
    SSLB_OK=true

    DUMMY_STATUS="passed_all_5_gadgets"
elif [ "$REQUIRE_DUMMY_HCD" -eq 1 ]; then
    echo "ERROR: dummy_hcd required (--require-dummy-hcd) but absent on kernel $(uname -r)" >&2
    exit 1
else
    echo "NOTE: dummy_hcd absent on Ubuntu -generic kernel $(uname -r); V4 ConfigFS gadget suite runs in 6.12 debug kernel"
fi

# ---------------------------------------------------------------------------
# Check C — Virtual Bluetooth (hci_vhci + btvirt + btsnoop, V4)
# ---------------------------------------------------------------------------
echo "=== [V4] Check C: Virtual Bluetooth (pl_bt_virt.sh) ==="
sh "$BT_SCRIPT" preflight
bt_out="$(sh "$BT_SCRIPT" create 2 dual)"
printf '%s\n' "$bt_out"
hcis=($(printf '%s\n' "$bt_out" | awk -F= '/^PL_BT_HCI=/{print $2}'))
test "${#hcis[@]}" -ge 2 || { echo "ERROR: Expected 2 virtual hci devices, got ${#hcis[@]}" >&2; exit 1; }
for h in "${hcis[@]}"; do
    test -d "/sys/class/bluetooth/$h"
done
sh "$BT_SCRIPT" list

rm -f /tmp/pl-bt-v4.btsnoop
sh "$BT_SCRIPT" btsnoop "${hcis[0]}" /tmp/pl-bt-v4.btsnoop &
BTMON_PID=$!
sleep 0.4
btmgmt --index "${hcis[0]#hci}" info >/dev/null
sleep 0.4
kill -INT "$BTMON_PID" 2>/dev/null || true
wait "$BTMON_PID" 2>/dev/null || true

python3 - /tmp/pl-bt-v4.btsnoop <<'PY'
import os, sys
p = sys.argv[1]
sz = os.path.getsize(p)
hdr = open(p, "rb").read(16)
assert hdr.startswith(b"btsnoop\x00\x00\x00\x00\x01"), f"Bad btsnoop header: {hdr!r}"
assert sz >= 24, f"Expected >=24 bytes in btsnoop trace, got {sz}"
print(f"btsnoop verified: {sz} bytes")
PY
sh "$BT_SCRIPT" remove all
for h in "${hcis[@]}"; do
    test ! -d "/sys/class/bluetooth/$h" || { echo "ERROR: $h still exists after remove all" >&2; exit 1; }
done

# ---------------------------------------------------------------------------
# Check D — Virtual Wi-Fi (mac80211_hwsim + hostapd + wpa_supplicant, V4)
# ---------------------------------------------------------------------------
echo "=== [V4] Check D: Virtual Wi-Fi (pl_wifi_virt.sh) ==="
sh "$WIFI_SCRIPT" preflight
sh "$WIFI_SCRIPT" create wpa2
wifi_status="$(sh "$WIFI_SCRIPT" status)"
printf '%s\n' "$wifi_status"
printf '%s\n' "$wifi_status" | grep -q '^PL_WIFI_LAB_STATE=ACTIVE$'
printf '%s\n' "$wifi_status" | grep -q '^wpa_state=COMPLETED$'

scan_out="$(sh "$WIFI_SCRIPT" scan)"
printf '%s\n' "$scan_out"
printf '%s\n' "$scan_out" | grep -q 'PL-Virtual-AP'

if ip route show | grep -q '192\.0\.2\.'; then
    echo "ERROR: Root namespace route table leaked 192.0.2.x!" >&2
    exit 1
fi

ip netns exec pl-wifi-ap python3 - <<'PY' &
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(8.0)
s.bind(("192.0.2.1", 19221))
data, addr = s.recvfrom(256)
assert data == b"PL-WIFI-V4-PING", f"Bad AP recv: {data!r}"
s.sendto(b"PL-WIFI-V4-PONG", addr)
s.close()
PY
WIFI_SRV_PID=$!
sleep 0.3

ip netns exec pl-wifi-sta python3 - <<'PY'
import socket
c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
c.settimeout(8.0)
c.sendto(b"PL-WIFI-V4-PING", ("192.0.2.1", 19221))
resp, _ = c.recvfrom(256)
assert resp == b"PL-WIFI-V4-PONG", f"Bad STA recv: {resp!r}"
c.close()
print("WPA2 UDP round-trip verified across pl-wifi-sta <-> pl-wifi-ap")
PY
wait "$WIFI_SRV_PID"

sh "$WIFI_SCRIPT" reject-test
sh "$WIFI_SCRIPT" remove
if ip netns list | grep -qE '^pl-wifi-(ap|sta)\b'; then
    echo "ERROR: Virtual Wi-Fi netns remained after remove!" >&2
    exit 1
fi

python3 - "$OUT_JSON" "$(uname -r)" "$DUMMY_STATUS" "$PRINTER_OK" "$ACM_OK" "$HID_OK" "$COMPOSITE_OK" "$SSLB_OK" "${#hcis[@]}" <<'PY'
import json, sys
out_json, krel, dummy_status = sys.argv[1], sys.argv[2], sys.argv[3]
p_ok, a_ok, h_ok, c_ok, s_ok = (x == "true" for x in sys.argv[4:9])
hci_cnt = int(sys.argv[9])
with open(out_json, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "kernel": krel,
        "uhid_v3_roundtrip_ok": True,
        "usb_dummy_hcd_status": dummy_status,
        "usb_gadgets": {
            "printer_usblp": p_ok,
            "acm_cdc": a_ok,
            "hid_usbhid": h_ok,
            "composite_printer_acm": c_ok,
            "source_sink_loopback": s_ok,
        },
        "bluetooth_vhci_v4": {
            "passed": True,
            "controllers_created": hci_cnt,
            "btsnoop_verified": True,
            "cleaned_up": True,
        },
        "wifi_hwsim_v4": {
            "passed": True,
            "wpa2_associated": True,
            "scan_verified": True,
            "udp_roundtrip_ok": True,
            "auth_reject_verified": True,
            "host_route_isolated": True,
            "cleaned_up": True,
        },
    }, f, indent=2)
    f.write("\n")
PY
echo "ALL_LINUX_V4_DEVICE_CHECKS_PASS"
