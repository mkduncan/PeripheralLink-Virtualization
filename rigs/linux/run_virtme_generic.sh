#!/usr/bin/env bash
set -euo pipefail

OUT_DIR="${OUT_DIR:-/tmp/pl-virtme-out}"
IO_DIR="${IO_DIR:-${RUNNER_TEMP:-$PWD/.pl-virtme-io}/pl-virtme-generic}"
mkdir -p "$OUT_DIR" "$IO_DIR/out"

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

cat > "$IO_DIR/guest_check.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

GUEST_OUT="$1"
mkdir -p "$GUEST_OUT"

echo "=== Guest uname ==="
uname -a
grep -q 'hypervisor' /proc/cpuinfo || { echo "Missing hypervisor CPU flag" >&2; exit 1; }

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

if ! timeout 180s vng --verbose --run "/boot/vmlinuz-${KVER}" --memory 2G --cpus 2 --user root --rwdir="$IO_DIR" -- bash "$IO_DIR/guest_check.sh" "$IO_DIR/out"; then
    echo "vng default virtiofs failed; retrying with --force-9p" >&2
    timeout 180s vng --verbose --force-9p --run "/boot/vmlinuz-${KVER}" --memory 2G --cpus 2 --user root --rwdir="$IO_DIR" -- bash "$IO_DIR/guest_check.sh" "$IO_DIR/out"
fi

cp -f "$IO_DIR/out/"* "$OUT_DIR/"
test -f "$OUT_DIR/virtme-generic-result.json"
grep -q '"status": "pass"' "$OUT_DIR/virtme-generic-result.json"
cat "$OUT_DIR/virtme-generic-result.json"
