#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VIRT_ROOT="${VIRT_ROOT:-$(cd "$SCRIPT_DIR/../.." && pwd)}"
BUILD_DIR="${BUILD_DIR:-$VIRT_ROOT/build/linux}"
OUT_DIR="${OUT_DIR:-/tmp/pl-virtme-out}"
IO_DIR="${IO_DIR:-${RUNNER_TEMP:-$PWD/.pl-virtme-io}/pl-virtme-generic}"
mkdir -p "$OUT_DIR" "$IO_DIR/out" "$IO_DIR/project/bin"

for bin in pl_pty_bridge test_virt_serial_net test_virt_usb_hid test_virt_qemu_qmp; do
    test -x "$BUILD_DIR/$bin" || { echo "ERROR: Missing built binary: $BUILD_DIR/$bin" >&2; exit 1; }
    cp "$BUILD_DIR/$bin" "$IO_DIR/project/bin/"
done
rm -rf "$IO_DIR/project/linux"
cp -R "$VIRT_ROOT/linux" "$IO_DIR/project/linux"
cp "$VIRT_ROOT/rigs/linux/verify_linux_v4_devices.sh" "$IO_DIR/project/verify_linux_v4_devices.sh"
cp "$VIRT_ROOT/rigs/linux/verify_pl_vtty.sh" "$IO_DIR/project/verify_pl_vtty.sh"

if [ ! -e /dev/kvm ] || [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
    echo "ERROR: /dev/kvm is missing or inaccessible" >&2
    ls -l /dev/kvm 2>/dev/null || true
    exit 1
fi

vng --version

KVER="$(ls -1 /lib/modules | grep -- '-generic$' | sort -V | tail -n1 || true)"
if [ -z "$KVER" ]; then
    echo "ERROR: No *-generic kernel found under /lib/modules" >&2
    ls -1 /lib/modules >&2 || true
    exit 1
fi
echo "Selected generic kernel: $KVER"

if [ ! -e "/boot/vmlinuz-${KVER}" ]; then
    echo "ERROR: /boot/vmlinuz-${KVER} not found" >&2
    exit 1
fi

DUMMY_PRESENT="false"
if find "/lib/modules/${KVER}" -name 'dummy_hcd.ko*' | grep -q .; then
    DUMMY_PRESENT="true"
fi
echo "Ubuntu generic kernel ($KVER) dummy_hcd present: $DUMMY_PRESENT"

sudo chmod a+r "/boot/vmlinuz-${KVER}"
trap 'cp -f "$IO_DIR/out/"* "$OUT_DIR/" 2>/dev/null || true' EXIT

if [ -d "/lib/modules/${KVER}/build" ] && [ -d "$VIRT_ROOT/linux/kmod/pl_vtty" ]; then
    echo "=== Building pl_vtty.ko against Ubuntu generic headers (${KVER}) ==="
    VTTY_BUILD="$IO_DIR/pl_vtty_build"
    rm -rf "$VTTY_BUILD"
    cp -R "$VIRT_ROOT/linux/kmod/pl_vtty" "$VTTY_BUILD"
    make -C "/lib/modules/${KVER}/build" M="$VTTY_BUILD" modules
    CONTRACT_DIR="${CONTRACT_DIR:-$(cd "$VIRT_ROOT/../PeripheralLink-Contract" && pwd)}"
    gcc -std=c11 -Wall -Wextra -Werror -pthread -O2 "-I$CONTRACT_DIR/include" \
        "$VTTY_BUILD/test_pl_vtty_runtime.c" "$CONTRACT_DIR/src/pl_contract_wire.c" \
        -o "$IO_DIR/project/bin/test_pl_vtty_runtime"
    mkdir -p "$IO_DIR/project/kmod"
    cp "$VTTY_BUILD/pl_vtty.ko" "$IO_DIR/project/kmod/pl_vtty.ko"
fi

cat > "$IO_DIR/guest_check.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

GUEST_OUT="$1"
IO_ROOT="$(dirname "$GUEST_OUT")"
mkdir -p "$GUEST_OUT"

echo "=== Guest uname ==="
uname -a
dmesg > /tmp/boot-dmesg.txt
grep -q 'Hypervisor detected: KVM' /tmp/boot-dmesg.txt || { echo "ERROR: Guest dmesg does not show KVM" >&2; exit 1; }

echo "=== Running project binaries inside generic KVM guest ==="
{
    /bin/true
    "$IO_ROOT/project/bin/test_virt_serial_net"
    "$IO_ROOT/project/bin/test_virt_usb_hid"
    "$IO_ROOT/project/bin/test_virt_qemu_qmp"

    "$IO_ROOT/project/bin/pl_pty_bridge" 5000 > /tmp/pl_pty.out &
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
} | tee "$GUEST_OUT/project-tests.log"

MODULES=(libcomposite uhid hci_vhci mac80211_hwsim)
for opt_mod in usbip-core vhci-hcd dummy_hcd; do
    if modinfo "$opt_mod" >/dev/null 2>&1; then
        MODULES+=("$opt_mod")
    else
        echo "Optional module absent in Ubuntu -generic: $opt_mod"
    fi
done

DUMMY_LOADED="false"
LOADED=()
for mod in "${MODULES[@]}"; do
    modprobe "$mod"
    norm="${mod//-/_}"
    lsmod | grep -q "^${norm}[[:space:]]" || { echo "Module $mod failed to appear in lsmod" >&2; exit 1; }
    echo "Loaded module: $mod"
    LOADED+=("$mod")
    if [ "$mod" = "dummy_hcd" ]; then
        DUMMY_LOADED="true"
    fi
done

test -c /dev/uhid
test -c /dev/vhci
test -d /sys/class/ieee80211
ls -la /sys/class/ieee80211

for idx in $(seq $((${#LOADED[@]} - 1)) -1 0); do
    mod="${LOADED[$idx]}"
    modprobe -r "$mod"
    echo "Unloaded module: $mod"
done

echo "=== Executing Linux V3/V4 device scripts inside generic KVM guest ==="
bash "$IO_ROOT/project/verify_linux_v4_devices.sh" "$IO_ROOT/project" "$GUEST_OUT/v4-devices-summary.json" | tee -a "$GUEST_OUT/project-tests.log"

if [ -f "$IO_ROOT/project/kmod/pl_vtty.ko" ]; then
    echo "=== Executing pl_vtty runtime test inside generic KVM guest ==="
    bash "$IO_ROOT/project/verify_pl_vtty.sh" "$IO_ROOT/project/kmod" "$IO_ROOT/project/bin/test_pl_vtty_runtime" "" "$GUEST_OUT/pl-vtty-generic-summary.json" | tee -a "$GUEST_OUT/project-tests.log"
fi

dmesg > "$GUEST_OUT/virtme-generic-dmesg.txt"
FAULT_RE='(^|[] ])(BUG:|Oops:|KASAN:|UBSAN:|Call Trace:|WARNING: CPU:|general protection fault|possible circular locking dependency|---\[ end trace)'
if grep -E -q "$FAULT_RE" "$GUEST_OUT/virtme-generic-dmesg.txt"; then
    echo "ERROR: Kernel warning/bug detected in dmesg:" >&2
    grep -E -n "$FAULT_RE" "$GUEST_OUT/virtme-generic-dmesg.txt" >&2
    exit 1
fi

KREL="$(uname -r)"
python3 - "$GUEST_OUT/virtme-generic-result.json" "$KREL" "$DUMMY_LOADED" "${LOADED[@]}" <<'PY'
import json, sys
out_path, krel, dummy_loaded = sys.argv[1], sys.argv[2], sys.argv[3] == "true"
mods = sys.argv[4:]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "kernel": krel,
        "kvm_verified": True,
        "project_tests_passed": True,
        "v4_scripts_passed": True,
        "dummy_hcd_present": dummy_loaded,
        "modules_verified": mods,
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
chmod -R a+rX "$GUEST_OUT"
echo "VIRTME_GENERIC_CHECK_PASS"
EOF
chmod +x "$IO_DIR/guest_check.sh"

timeout 300s vng --verbose --force-9p --run "/boot/vmlinuz-${KVER}" --memory 2G --cpus 2 --user root --rwdir="$IO_DIR" -- bash "$IO_DIR/guest_check.sh" "$IO_DIR/out"

cp -f "$IO_DIR/out/"* "$OUT_DIR/"
test -f "$OUT_DIR/virtme-generic-result.json"
grep -q '"status": "pass"' "$OUT_DIR/virtme-generic-result.json"
cat "$OUT_DIR/virtme-generic-result.json"
