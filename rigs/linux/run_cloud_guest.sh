#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VIRT_ROOT="${VIRT_ROOT:-$(cd "$SCRIPT_DIR/../.." && pwd)}"
BUILD_DIR="${BUILD_DIR:-$VIRT_ROOT/build/linux}"
OUT_DIR="${OUT_DIR:-/tmp/pl-cloud-guest-out}"
WORK_DIR="${WORK_DIR:-/tmp/pl-cloud-guest-work}"
SSH_PORT="${SSH_PORT:-2222}"
PL_QEMU_ACCEL="${PL_QEMU_ACCEL:-kvm}"

mkdir -p "$OUT_DIR" "$WORK_DIR"

case "$PL_QEMU_ACCEL" in
    kvm)
        if [ ! -e /dev/kvm ] || [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
            echo "ERROR: /dev/kvm is missing or inaccessible" >&2
            ls -l /dev/kvm 2>/dev/null || true
            exit 1
        fi
        QEMU_CPU="host"
        QEMU_MEM="2048"
        LAUNCH_TIMEOUT_MS="20000"
        SSH_MAX_ITERS=80
        QGA_WAIT_PRE_MS="60000"
        QGA_WAIT_POST_MS="120000"
        HOTPLUG_SCALE="1"
        EXPECT_VIRT="kvm"
        KVM_VERIFIED="true"
        ;;
    tcg)
        QEMU_CPU="qemu64"
        QEMU_MEM="1024"
        LAUNCH_TIMEOUT_MS="60000"
        SSH_MAX_ITERS=240
        QGA_WAIT_PRE_MS="120000"
        QGA_WAIT_POST_MS="600000"
        HOTPLUG_SCALE="4"
        EXPECT_VIRT="qemu"
        KVM_VERIFIED="false"
        ;;
    *)
        echo "ERROR: Invalid PL_QEMU_ACCEL='$PL_QEMU_ACCEL' (expected kvm or tcg)" >&2
        exit 2
        ;;
esac

for tool in qemu-system-x86_64 qemu-img cloud-localds ssh scp ssh-keygen curl python3; do
    command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: Missing required tool: $tool" >&2; exit 1; }
done

for bin in pl_pty_bridge pl_qemu_cli test_virt_serial_net test_virt_usb_hid test_virt_qemu_qmp; do
    test -x "$BUILD_DIR/$bin" || { echo "ERROR: Missing built binary: $BUILD_DIR/$bin" >&2; exit 1; }
done

IMG_NAME="noble-server-cloudimg-amd64.img"
BASE_URL="https://cloud-images.ubuntu.com/noble/current"
IMG_PATH="$WORK_DIR/$IMG_NAME"
SHA_PATH="$WORK_DIR/SHA256SUMS"

if [ ! -f "$IMG_PATH" ]; then
    echo "=== Downloading Ubuntu 24.04 cloud image and SHA256SUMS ==="
    curl -fsSL -o "$SHA_PATH" "$BASE_URL/SHA256SUMS"
    curl -fSL -o "$IMG_PATH" "$BASE_URL/$IMG_NAME"
    EXPECTED_SHA="$(awk -v img="$IMG_NAME" '$2 == "*"img || $2 == img { print $1; exit }' "$SHA_PATH")"
    test -n "$EXPECTED_SHA" || { echo "ERROR: Could not find SHA-256 for $IMG_NAME in SHA256SUMS" >&2; exit 1; }
    ACTUAL_SHA="$(sha256sum "$IMG_PATH" | awk '{print $1}')"
    if [ "$EXPECTED_SHA" != "$ACTUAL_SHA" ]; then
        echo "ERROR: SHA-256 mismatch for $IMG_NAME: expected $EXPECTED_SHA got $ACTUAL_SHA" >&2
        rm -f "$IMG_PATH"
        exit 1
    fi
    echo "Verified $IMG_NAME SHA-256: $ACTUAL_SHA"
fi

QMP_SOCK="$WORK_DIR/qmp.sock"
QGA_SOCK="$WORK_DIR/qga.sock"
rm -f "$WORK_DIR/guest-disk.qcow2" "$WORK_DIR/cidata.iso" "$WORK_DIR/id_ed25519" "$WORK_DIR/id_ed25519.pub" "$QMP_SOCK" "$QGA_SOCK"
qemu-img create -f qcow2 -F qcow2 -b "$IMG_PATH" "$WORK_DIR/guest-disk.qcow2" 10G
ssh-keygen -t ed25519 -N "" -f "$WORK_DIR/id_ed25519" >/dev/null
PUB_KEY="$(cat "$WORK_DIR/id_ed25519.pub")"

cat > "$WORK_DIR/user-data" <<EOF
#cloud-config
users:
  - name: pltest
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - ${PUB_KEY}
ssh_pwauth: false
package_update: false
EOF

cat > "$WORK_DIR/meta-data" <<EOF
instance-id: pl-linux-guest-01
local-hostname: pl-linux-guest
EOF

cloud-localds "$WORK_DIR/cidata.iso" "$WORK_DIR/user-data" "$WORK_DIR/meta-data"

QEMU_PID=""
cleanup() {
    if [ -n "$QEMU_PID" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill "$QEMU_PID" 2>/dev/null || true
        wait "$QEMU_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

echo "=== Booting Ubuntu 24.04 cloud guest under ${PL_QEMU_ACCEL} via pl_qemu_cli ==="
LAUNCH_JSON="$("$BUILD_DIR/pl_qemu_cli" launch \
    --machine pc \
    --accel "$PL_QEMU_ACCEL" \
    --cpu "$QEMU_CPU" \
    --smp 2 \
    --memory "$QEMU_MEM" \
    --timeout-ms "$LAUNCH_TIMEOUT_MS" \
    --no-snapshot \
    --disk "$WORK_DIR/guest-disk.qcow2" \
    --cdrom "$WORK_DIR/cidata.iso" \
    --console-log "$OUT_DIR/cloud-guest-serial.log" \
    --run-dir "$OUT_DIR/qemu-run" \
    --qmp-unix "$QMP_SOCK" \
    --qga-unix "$QGA_SOCK" \
    --ssh-host-port "$SSH_PORT" \
    --subnet 203.0.113.0/24 \
    --dhcp-start 203.0.113.15 \
    --slirp-outbound)"
echo "LAUNCH_JSON=$LAUNCH_JSON"
QEMU_PID="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["pid"])' "$LAUNCH_JSON")"
test -n "$QEMU_PID" && kill -0 "$QEMU_PID"

SSH_OPTS=(
    -o BatchMode=yes
    -o ConnectTimeout=5
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o LogLevel=ERROR
    -i "$WORK_DIR/id_ed25519"
    -p "$SSH_PORT"
)

echo "Waiting for guest SSH on 127.0.0.1:${SSH_PORT}..."
READY=0
for i in $(seq 1 "$SSH_MAX_ITERS"); do
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
        echo "ERROR: QEMU exited prematurely during boot" >&2
        tail -n 60 "$OUT_DIR/cloud-guest-serial.log" >&2 || true
        exit 1
    fi
    if ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 true >/dev/null 2>&1; then
        READY=1
        echo "Guest SSH ready after ~$((i * 3))s"
        break
    fi
    sleep 3
done

if [ "$READY" -ne 1 ]; then
    echo "ERROR: Timed out waiting for guest SSH" >&2
    tail -n 80 "$OUT_DIR/cloud-guest-serial.log" >&2 || true
    exit 1
fi

ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 "uname -a"

if [ "$PL_QEMU_ACCEL" = "kvm" ]; then
echo "=== Ensuring Ubuntu generic kernel extra modules & V4 daemons (btvirt, hostapd, wpa_supplicant, iw) in guest ==="
ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 bash -s <<'EOF'
set -euo pipefail
PKGS=()
if ! sudo modinfo hci_vhci >/dev/null 2>&1 || ! sudo modinfo mac80211_hwsim >/dev/null 2>&1; then
    PKGS+=("linux-modules-extra-$(uname -r)")
fi
for bin_pkg in qemu-ga:qemu-guest-agent btvirt:bluez-test-tools bluetoothctl:bluez hostapd:hostapd wpa_supplicant:wpasupplicant iw:iw; do
    bin="${bin_pkg%%:*}"
    pkg="${bin_pkg##*:}"
    if [ "$bin" = "btvirt" ]; then
        if ! command -v btvirt >/dev/null 2>&1 && [ ! -x /usr/libexec/bluetooth/btvirt ] && [ ! -x /usr/lib/bluetooth/btvirt ]; then
            PKGS+=("$pkg")
        fi
    elif ! command -v "$bin" >/dev/null 2>&1; then
        PKGS+=("$pkg")
    fi
done
if [ "${#PKGS[@]}" -gt 0 ]; then
    sudo DEBIAN_FRONTEND=noninteractive apt-get update -qq
    sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq "${PKGS[@]}"
fi
sudo systemctl enable --now qemu-guest-agent
for m in libcomposite uhid hci_vhci mac80211_hwsim; do
    sudo modinfo "$m" >/dev/null
done
if sudo modinfo dummy_hcd >/dev/null 2>&1; then
    echo "dummy_hcd: PRESENT"
else
    echo "dummy_hcd: ABSENT in Ubuntu $(uname -r) (covered by 6.12 LTS kernel rig)"
fi
EOF

echo "=== Copying test binaries and scripts into guest ==="
STAGE="$WORK_DIR/bundle"
rm -rf "$STAGE"
mkdir -p "$STAGE/bin"
cp "$BUILD_DIR/pl_pty_bridge" "$BUILD_DIR/test_virt_serial_net" "$BUILD_DIR/test_virt_usb_hid" "$BUILD_DIR/test_virt_qemu_qmp" "$STAGE/bin/"
cp -R "$VIRT_ROOT/linux" "$STAGE/linux"
cp -R "$VIRT_ROOT/scripts" "$STAGE/scripts"
cp "$VIRT_ROOT/rigs/linux/verify_linux_v4_devices.sh" "$STAGE/verify_linux_v4_devices.sh"

ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 "rm -rf /tmp/pl-guest-bundle /tmp/pl-guest-results && mkdir -p /tmp/pl-guest-bundle /tmp/pl-guest-results"
tar -C "$STAGE" -czf - . | ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 "tar -C /tmp/pl-guest-bundle -xzf -"

echo "=== Running in-guest verification script over SSH ==="
ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 bash -s <<'EOF'
set -euo pipefail
mkdir -p /tmp/pl-guest-results

sudo dmesg > /tmp/cloud-boot-dmesg.txt
grep -q 'Hypervisor detected: KVM' /tmp/cloud-boot-dmesg.txt || { echo "ERROR: Guest dmesg does not show KVM" >&2; exit 1; }
test "$(systemd-detect-virt)" = "kvm" || { echo "ERROR: systemd-detect-virt did not return kvm" >&2; exit 1; }

/tmp/pl-guest-bundle/bin/test_virt_serial_net
/tmp/pl-guest-bundle/bin/test_virt_usb_hid
/tmp/pl-guest-bundle/bin/test_virt_qemu_qmp

/tmp/pl-guest-bundle/bin/pl_pty_bridge 5000 > /tmp/pl_pty.out &
BPID=$!
SLAVE=""
for _ in $(seq 1 50); do
    SLAVE="$(grep '^PTY_SLAVE=' /tmp/pl_pty.out 2>/dev/null | head -n1 | cut -d= -f2 || true)"
    if [ -n "$SLAVE" ] && [ -c "$SLAVE" ]; then break; fi
    sleep 0.1
done
test -c "$SLAVE"
python3 - "$SLAVE" <<'PY'
import os, sys, termios, select
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
try:
    attrs = termios.tcgetattr(fd)
    attrs[3] &= ~(termios.ECHO | termios.ICANON | termios.ISIG)
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    os.write(fd, b"@ID?\r\n")
    r, _, _ = select.select([fd], [], [], 1.5)
    assert r, "Timeout reading from PTY in guest"
    reply = os.read(fd, 256).decode("utf-8", errors="replace")
    assert "PL-REF-LP1" in reply, f"Bad PTY reply: {reply!r}"
    print("GUEST_PTY_OK:", reply.strip())
finally:
    os.close(fd)
PY
kill "$BPID" 2>/dev/null || true
wait "$BPID" 2>/dev/null || true

sudo sh /tmp/pl-guest-bundle/linux/network/pl_net_virt.sh demo

MODULES=(libcomposite uhid hci_vhci mac80211_hwsim)
for opt_mod in usbip-core vhci-hcd dummy_hcd; do
    if sudo modinfo "$opt_mod" >/dev/null 2>&1; then
        MODULES+=("$opt_mod")
    fi
done

DUMMY_PRESENT="false"
LOADED=()
for mod in "${MODULES[@]}"; do
    sudo modprobe "$mod"
    norm="${mod//-/_}"
    lsmod | grep -q "^${norm}[[:space:]]" || { echo "Module $mod failed to load" >&2; exit 1; }
    LOADED+=("$mod")
    if [ "$mod" = "dummy_hcd" ]; then
        DUMMY_PRESENT="true"
    fi
done

test -c /dev/uhid
test -c /dev/vhci
test -d /sys/class/ieee80211

for idx in $(seq $((${#LOADED[@]} - 1)) -1 0); do
    sudo modprobe -r "${LOADED[$idx]}"
done

echo "=== Executing Linux V3/V4 device scripts inside Ubuntu cloud KVM guest ==="
sudo bash /tmp/pl-guest-bundle/verify_linux_v4_devices.sh /tmp/pl-guest-bundle /tmp/pl-guest-results/v4-devices-summary.json

sudo dmesg > /tmp/pl-guest-results/cloud-guest-dmesg.txt
FAULT_RE='(^|[] ])(BUG:|Oops:|KASAN:|UBSAN:|Call Trace:|WARNING: CPU:|general protection fault|possible circular locking dependency|---\[ end trace)'
if grep -E -q "$FAULT_RE" /tmp/pl-guest-results/cloud-guest-dmesg.txt; then
    echo "ERROR: Kernel bug/warning in guest dmesg" >&2
    grep -E -n "$FAULT_RE" /tmp/pl-guest-results/cloud-guest-dmesg.txt >&2
    exit 1
fi

KREL="$(uname -r)"
python3 - /tmp/pl-guest-results/cloud-guest-summary.json "$KREL" "$DUMMY_PRESENT" "${LOADED[@]}" <<'PY'
import json, sys
out_path, krel, dummy_present = sys.argv[1], sys.argv[2], sys.argv[3] == "true"
mods = sys.argv[4:]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "accelerator_tested": "kvm",
        "guest_virt": "kvm",
        "kernel": krel,
        "kvm_verified": True,
        "dummy_hcd_present": dummy_present,
        "modules_verified": mods,
        "checks": [
            "test_virt_serial_net",
            "test_virt_usb_hid",
            "test_virt_qemu_qmp",
            "pl_pty_bridge",
            "pl_net_virt.sh demo",
            "verify_linux_v4_devices.sh"
        ],
        "v4_scripts_passed": True,
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
EOF
else
echo "=== Ensuring qemu-guest-agent in TCG guest & verifying systemd-detect-virt == qemu ==="
ssh "${SSH_OPTS[@]}" pltest@127.0.0.1 bash -s <<'EOF'
set -euo pipefail
mkdir -p /tmp/pl-guest-results
if ! command -v qemu-ga >/dev/null 2>&1; then
    sudo DEBIAN_FRONTEND=noninteractive apt-get update -qq
    sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq qemu-guest-agent
fi
sudo systemctl enable --now qemu-guest-agent
sudo dmesg > /tmp/pl-guest-results/cloud-guest-dmesg.txt
if grep -q 'Hypervisor detected: KVM' /tmp/pl-guest-results/cloud-guest-dmesg.txt; then
    echo "ERROR: TCG guest unexpectedly shows Hypervisor detected: KVM" >&2
    exit 1
fi
VIRT_KIND="$(systemd-detect-virt)"
echo "GUEST_VIRT=$VIRT_KIND"
test "$VIRT_KIND" = "qemu" || { echo "ERROR: expected systemd-detect-virt=qemu, got $VIRT_KIND" >&2; exit 1; }
FAULT_RE='(^|[] ])(BUG:|Oops:|KASAN:|UBSAN:|Call Trace:|WARNING: CPU:|general protection fault|possible circular locking dependency|---\[ end trace)'
if grep -E -q "$FAULT_RE" /tmp/pl-guest-results/cloud-guest-dmesg.txt; then
    echo "ERROR: Kernel bug/warning in TCG guest dmesg" >&2
    grep -E -n "$FAULT_RE" /tmp/pl-guest-results/cloud-guest-dmesg.txt >&2
    exit 1
fi
KREL="$(uname -r)"
python3 - /tmp/pl-guest-results/cloud-guest-summary.json "$KREL" "$VIRT_KIND" <<'PY'
import json, sys
out_path, krel, virt_kind = sys.argv[1], sys.argv[2], sys.argv[3]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "accelerator_tested": "tcg",
        "guest_virt": virt_kind,
        "kernel": krel,
        "kvm_verified": False,
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
EOF
fi

echo "=== Copying guest results back out ==="
scp -r -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
    -i "$WORK_DIR/id_ed25519" -P "$SSH_PORT" \
    "pltest@127.0.0.1:/tmp/pl-guest-results/*" "$OUT_DIR/"

echo "=== Exercising real QEMU QGA + QMP hot-plug (serial/USB/NIC), snapshot & reset via pl_qemu_cli ==="
"$BUILD_DIR/pl_qemu_cli" qmp-status --qmp-unix "$QMP_SOCK" | tee "$OUT_DIR/qmp-status.json"
"$BUILD_DIR/pl_qemu_cli" qga-wait --qga-unix "$QGA_SOCK" --timeout-ms "$QGA_WAIT_PRE_MS"
QGA_PRE="$("$BUILD_DIR/pl_qemu_cli" qga-exec --qga-unix "$QGA_SOCK" -- /bin/uname -sr)"
echo "QGA_PRE=$QGA_PRE"
echo "=== Planted-fault negative check (skip USB attach; must exit non-zero with ok=false, usb_hotplug=false) ==="
FAULT_RC=0
FAULT_JSON="$("$BUILD_DIR/pl_qemu_cli" hotplug-test \
    --qmp-unix "$QMP_SOCK" \
    --qga-unix "$QGA_SOCK" \
    --serial-sock "$WORK_DIR/hpser-fault.sock" \
    --no-snapshot --no-reset \
    --timeout-scale "$HOTPLUG_SCALE" \
    --planted-fault usb)" || FAULT_RC=$?
echo "FAULT_RC=$FAULT_RC FAULT_JSON=$FAULT_JSON"
test "$FAULT_RC" -ne 0 || { echo "ERROR: planted-fault=usb unexpectedly returned 0" >&2; exit 1; }
python3 - "$FAULT_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False, d
assert d["planted_fault"] == "usb", d
assert d["usb_hotplug"] is False and d["usb_qmp_added"] is False and d["usb_guest_present"] is False, d
assert d["serial_hotplug"] is True and d["nic_hotplug"] is True, d
print("QEMU_PLANTED_FAULT_GATE_OK")
PY

HOTPLUG_JSON="$("$BUILD_DIR/pl_qemu_cli" hotplug-test \
    --qmp-unix "$QMP_SOCK" \
    --qga-unix "$QGA_SOCK" \
    --serial-sock "$WORK_DIR/hpser0.sock" \
    --timeout-scale "$HOTPLUG_SCALE" \
    --diag-dir "$OUT_DIR/qemu-orchestrator-diag")"
echo "HOTPLUG_JSON=$HOTPLUG_JSON"
"$BUILD_DIR/pl_qemu_cli" qga-wait --qga-unix "$QGA_SOCK" --timeout-ms "$QGA_WAIT_POST_MS"
QGA_POST="$("$BUILD_DIR/pl_qemu_cli" qga-exec --qga-unix "$QGA_SOCK" -- /bin/echo pl-qga-post-reset-ok)"
echo "QGA_POST=$QGA_POST"
python3 - "$OUT_DIR/qemu-real-qmp-qga-summary.json" "$PL_QEMU_ACCEL" "$EXPECT_VIRT" "$LAUNCH_JSON" "$QGA_PRE" "$HOTPLUG_JSON" "$QGA_POST" "$FAULT_JSON" "$FAULT_RC" <<'PY'
import json, sys
out_path, accel, guest_virt, launch_s, pre_s, hp_s, post_s, fault_s, fault_rc = sys.argv[1:10]
summary = {
    "status": "pass",
    "accelerator_tested": accel,
    "guest_virt": guest_virt,
    "launch": json.loads(launch_s),
    "qga_pre": json.loads(pre_s),
    "planted_fault_usb": {"exit_code": int(fault_rc), "result": json.loads(fault_s)},
    "hotplug_snapshot_reset": json.loads(hp_s),
    "qga_post_reset": json.loads(post_s),
}
assert summary["qga_pre"]["exit_code"] == 0 and "Linux" in summary["qga_pre"]["stdout"]
hp = summary["hotplug_snapshot_reset"]
for key in (
    "ok",
    "serial_hotplug", "serial_qmp_added", "serial_guest_present", "serial_echo_ok",
    "serial_deleted_event", "serial_qmp_removed", "serial_guest_gone",
    "usb_hotplug", "usb_qmp_added", "usb_guest_present", "usb_desc_ok",
    "usb_deleted_event", "usb_qmp_removed", "usb_guest_gone",
    "nic_hotplug", "nic_qmp_added", "nic_guest_present", "nic_ping_ok",
    "nic_deleted_event", "nic_qmp_removed", "nic_guest_gone",
    "snapshot", "reset",
):
    assert hp.get(key) is True, f"hotplug_snapshot_reset.{key} != True: {hp}"
assert summary["qga_post_reset"]["exit_code"] == 0 and "pl-qga-post-reset-ok" in summary["qga_post_reset"]["stdout"]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump(summary, f, indent=2)
    f.write("\n")
PY

echo "=== Stopping guest via pl_qemu_cli quit ==="
"$BUILD_DIR/pl_qemu_cli" quit --qmp-unix "$QMP_SOCK"
for _ in $(seq 1 30); do
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
        QEMU_PID=""
        break
    fi
    sleep 1
done

if [ "$PL_QEMU_ACCEL" = "kvm" ]; then
    grep -q 'Hypervisor detected: KVM' "$OUT_DIR/cloud-guest-serial.log" || { echo "ERROR: cloud-guest-serial.log does not show KVM" >&2; exit 1; }
else
    if grep -q 'Hypervisor detected: KVM' "$OUT_DIR/cloud-guest-serial.log"; then
        echo "ERROR: TCG cloud-guest-serial.log unexpectedly shows KVM" >&2
        exit 1
    fi
    echo "QEMU_TCG_HOTPLUG_OK"
fi
test -f "$OUT_DIR/cloud-guest-summary.json"
grep -q '"status": "pass"' "$OUT_DIR/cloud-guest-summary.json"
cat "$OUT_DIR/cloud-guest-summary.json"
