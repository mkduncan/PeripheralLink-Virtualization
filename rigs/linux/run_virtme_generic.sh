#!/usr/bin/env bash
set -euo pipefail

OUT_DIR="${OUT_DIR:-/tmp/pl-virtme-out}"
WORK_DIR="${WORK_DIR:-/tmp/pl-virtme-work}"
mkdir -p "$OUT_DIR" "$WORK_DIR"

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

if ! find "/lib/modules/${KVER}" -name 'dummy_hcd.ko*' | grep -q .; then
    echo "ERROR: dummy_hcd module not found under /lib/modules/${KVER}" >&2
    exit 1
fi

sudo cp "/boot/vmlinuz-${KVER}" "$WORK_DIR/vmlinuz-generic"
sudo chmod 644 "$WORK_DIR/vmlinuz-generic"

cat > "$WORK_DIR/guest_check.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

OUT_DIR="$1"
mkdir -p "$OUT_DIR"

echo "=== Guest uname ==="
uname -a
grep -q 'hypervisor' /proc/cpuinfo || { echo "Missing hypervisor CPU flag" >&2; exit 1; }

MODULES=(dummy_hcd libcomposite uhid hci_vhci mac80211_hwsim)
for mod in "${MODULES[@]}"; do
    modprobe "$mod"
    lsmod | grep -q "^${mod}[[:space:]]" || { echo "Module $mod failed to appear in lsmod" >&2; exit 1; }
    echo "Loaded module: $mod"
done

test -d /sys/class/udc
ls -la /sys/class/udc
test -c /dev/uhid
test -c /dev/vhci
test -d /sys/class/ieee80211
ls -la /sys/class/ieee80211

for idx in $(seq $((${#MODULES[@]} - 1)) -1 0); do
    mod="${MODULES[$idx]}"
    modprobe -r "$mod"
    echo "Unloaded module: $mod"
done

dmesg > "$OUT_DIR/virtme-generic-dmesg.txt"
if grep -E -q '(BUG:|Oops:|Call Trace:|WARNING:)' "$OUT_DIR/virtme-generic-dmesg.txt"; then
    echo "ERROR: Kernel warning/bug detected in dmesg:" >&2
    grep -E -n '(BUG:|Oops:|Call Trace:|WARNING:)' "$OUT_DIR/virtme-generic-dmesg.txt" >&2
    exit 1
fi

KREL="$(uname -r)"
python3 - "$OUT_DIR/virtme-generic-result.json" "$KREL" <<'PY'
import json, sys
out_path, krel = sys.argv[1], sys.argv[2]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "kernel": krel,
        "modules_verified": ["dummy_hcd", "libcomposite", "uhid", "hci_vhci", "mac80211_hwsim"],
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
echo "VIRTME_GENERIC_CHECK_PASS"
EOF
chmod +x "$WORK_DIR/guest_check.sh"

if ! vng --run "$WORK_DIR/vmlinuz-generic" --memory 2G --cpus 2 --user root -- bash "$WORK_DIR/guest_check.sh" "$OUT_DIR"; then
    echo "vng default virtiofs failed; retrying with --force-9p" >&2
    vng --force-9p --run "$WORK_DIR/vmlinuz-generic" --memory 2G --cpus 2 --user root -- bash "$WORK_DIR/guest_check.sh" "$OUT_DIR"
fi

test -f "$OUT_DIR/virtme-generic-result.json"
grep -q '"status": "pass"' "$OUT_DIR/virtme-generic-result.json"
cat "$OUT_DIR/virtme-generic-result.json"
