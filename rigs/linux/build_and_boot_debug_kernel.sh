#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VIRT_ROOT="${VIRT_ROOT:-$(cd "$SCRIPT_DIR/../.." && pwd)}"
KERNEL_SERIES="${KERNEL_SERIES:-6.12}"
CACHE_DIR="${CACHE_DIR:-/tmp/pl-debug-kernel-cache}"
OUT_DIR="${OUT_DIR:-/tmp/pl-debug-kernel-out}"
WORK_DIR="${WORK_DIR:-/tmp/pl-debug-kernel-work}"
IO_DIR="${IO_DIR:-${RUNNER_TEMP:-$PWD/.pl-debug-vng-io}/pl-debug-vng}"
FRAG_PATH="$VIRT_ROOT/rigs/linux/kasan-lockdep.config"

mkdir -p "$CACHE_DIR" "$OUT_DIR" "$WORK_DIR" "$IO_DIR/out"
trap 'cp -f "$IO_DIR/out/"* "$OUT_DIR/" 2>/dev/null || true' EXIT

if [ ! -e /dev/kvm ] || [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
    echo "ERROR: /dev/kvm is missing or inaccessible" >&2
    ls -l /dev/kvm 2>/dev/null || true
    exit 1
fi

if [ -n "${KERNEL_VERSION:-}" ]; then
    KVER="$KERNEL_VERSION"
else
    KVER="$(python3 - "$KERNEL_SERIES" <<'PY'
import json, sys, urllib.request
series = sys.argv[1] + "."
with urllib.request.urlopen("https://www.kernel.org/releases.json", timeout=20) as resp:
    data = json.load(resp)
for rel in data.get("releases", []):
    ver = rel.get("version", "")
    if ver.startswith(series):
        print(ver)
        sys.exit(0)
sys.exit(1)
PY
)"
fi

if [ -z "$KVER" ]; then
    echo "ERROR: Could not resolve kernel version for series $KERNEL_SERIES" >&2
    exit 1
fi
echo "Resolved debug kernel version: $KVER"

FRAG_SHA="$(sha256sum "$FRAG_PATH" | awk '{print $1}')"
STAMP="${KVER}:${FRAG_SHA}"

if [ -f "$CACHE_DIR/bzImage" ] && [ -f "$CACHE_DIR/STAMP" ] && [ -d "$CACHE_DIR/mods/lib/modules" ] && [ "$(cat "$CACHE_DIR/STAMP")" = "$STAMP" ]; then
    echo "=== Debug kernel cache HIT ($STAMP) ==="
else
    echo "=== Building Linux $KVER with KASAN + UBSAN + lockdep + KUnit + V4 modules ==="
    TARBALL="linux-${KVER}.tar.xz"
    BASE_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x"
    curl -fsSL -o "$WORK_DIR/sha256sums.asc" "$BASE_URL/sha256sums.asc"
    curl -fSL -o "$WORK_DIR/$TARBALL" "$BASE_URL/$TARBALL"

    EXPECTED_SHA="$(awk -v tb="$TARBALL" '$2 == tb { print $1; exit }' "$WORK_DIR/sha256sums.asc")"
    test -n "$EXPECTED_SHA" || { echo "ERROR: Missing SHA-256 for $TARBALL in sha256sums.asc" >&2; exit 1; }
    ACTUAL_SHA="$(sha256sum "$WORK_DIR/$TARBALL" | awk '{print $1}')"
    if [ "$EXPECTED_SHA" != "$ACTUAL_SHA" ]; then
        echo "ERROR: SHA-256 mismatch for $TARBALL: expected $EXPECTED_SHA got $ACTUAL_SHA" >&2
        exit 1
    fi
    echo "Verified $TARBALL SHA-256: $ACTUAL_SHA"

    rm -rf "$WORK_DIR/src"
    mkdir -p "$WORK_DIR/src"
    tar -C "$WORK_DIR/src" --strip-components=1 -xf "$WORK_DIR/$TARBALL"
    rm -f "$WORK_DIR/$TARBALL"

    SRC="$WORK_DIR/src"
    make -C "$SRC" x86_64_defconfig
    "$SRC/scripts/kconfig/merge_config.sh" -m -O "$SRC" "$SRC/.config" "$FRAG_PATH"
    make -C "$SRC" olddefconfig

    for opt in \
        CONFIG_KASAN=y CONFIG_UBSAN=y CONFIG_PROVE_LOCKING=y CONFIG_KUNIT=y CONFIG_MODULES=y \
        CONFIG_USB_DUMMY_HCD=m CONFIG_USB_CONFIGFS=m CONFIG_USB_CONFIGFS_F_LB_SS=y \
        CONFIG_USB_CONFIGFS_F_PRINTER=y CONFIG_UHID=m CONFIG_BT_HCIVHCI=m CONFIG_MAC80211_HWSIM=m; do
        grep -q "^${opt}$" "$SRC/.config" || { echo "ERROR: Missing $opt in merged .config" >&2; exit 1; }
    done

    make -C "$SRC" -j"$(nproc)" bzImage modules modules_prepare

    KREL="$(make -s -C "$SRC" kernelrelease)"
    rm -rf "$CACHE_DIR/mods" "$CACHE_DIR/kbuild"
    mkdir -p "$CACHE_DIR/mods" "$CACHE_DIR/kbuild/arch/x86"
    make -C "$SRC" INSTALL_MOD_PATH="$CACHE_DIR/mods" INSTALL_MOD_STRIP=1 modules_install
    PATH="/sbin:/usr/sbin:$PATH" depmod -b "$CACHE_DIR/mods" "$KREL"

    cp "$SRC/arch/x86/boot/bzImage" "$CACHE_DIR/bzImage"
    printf '%s\n' "$KREL" > "$CACHE_DIR/KREL"
    cp "$SRC/.config" "$CACHE_DIR/kbuild/.config"
    cp "$SRC/Makefile" "$CACHE_DIR/kbuild/Makefile"
    if [ -f "$SRC/Kbuild" ]; then cp "$SRC/Kbuild" "$CACHE_DIR/kbuild/Kbuild"; fi
    if [ -f "$SRC/Module.symvers" ]; then cp "$SRC/Module.symvers" "$CACHE_DIR/kbuild/Module.symvers"; fi
    cp -a "$SRC/include" "$CACHE_DIR/kbuild/include"
    cp -a "$SRC/scripts" "$CACHE_DIR/kbuild/scripts"
    cp -a "$SRC/arch/x86/include" "$CACHE_DIR/kbuild/arch/x86/include"
    cp "$SRC/arch/x86/Makefile"* "$CACHE_DIR/kbuild/arch/x86/"
    if [ -d "$SRC/tools/objtool" ]; then
        mkdir -p "$CACHE_DIR/kbuild/tools"
        cp -a "$SRC/tools/objtool" "$CACHE_DIR/kbuild/tools/objtool"
    fi
    printf '%s\n' "$STAMP" > "$CACHE_DIR/STAMP"

    rm -rf "$WORK_DIR/src"
fi

cat > "$IO_DIR/guest_debug_check.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

GUEST_OUT="$1"
mkdir -p "$GUEST_OUT"

echo "=== Debug kernel guest uname ==="
uname -a

test -r /proc/config.gz
zcat /proc/config.gz > "$GUEST_OUT/debug-kernel-proc-config.txt"
for opt in CONFIG_KASAN=y CONFIG_UBSAN=y CONFIG_PROVE_LOCKING=y CONFIG_KUNIT=y CONFIG_MODULES=y; do
    grep -q "^${opt}$" "$GUEST_OUT/debug-kernel-proc-config.txt" || { echo "ERROR: Runtime /proc/config.gz missing $opt" >&2; exit 1; }
done

test -r /proc/lockdep_stats
head -n 10 /proc/lockdep_stats

MODULES=(dummy_hcd libcomposite usb_f_printer usb_f_ss_lb uhid hci_vhci mac80211_hwsim)
for mod in "${MODULES[@]}"; do
    modprobe "$mod"
    lsmod | grep -q "^${mod}[[:space:]]" || { echo "ERROR: Module $mod failed to appear in lsmod" >&2; exit 1; }
    echo "Loaded debug-kernel module: $mod"
done

test -d /sys/class/udc
ls -la /sys/class/udc
test -n "$(ls -A /sys/class/udc)"
test -c /dev/uhid
test -c /dev/vhci
test -d /sys/class/ieee80211
ls -la /sys/class/ieee80211

for idx in $(seq $((${#MODULES[@]} - 1)) -1 0); do
    mod="${MODULES[$idx]}"
    modprobe -r "$mod"
    echo "Unloaded debug-kernel module: $mod"
done

dmesg > "$GUEST_OUT/debug-kernel-dmesg.txt"
grep -E -q '(KASAN|KernelAddressSanitizer)' "$GUEST_OUT/debug-kernel-dmesg.txt" || { echo "ERROR: KASAN init not found in dmesg" >&2; exit 1; }
grep -E -q '(Lock dependency validator|lockdep)' "$GUEST_OUT/debug-kernel-dmesg.txt" || { echo "ERROR: lockdep init not found in dmesg" >&2; exit 1; }

FAULT_RE='(^|[] ])(BUG:|Oops:|KASAN:|UBSAN:|Call Trace:|WARNING: CPU:|general protection fault|possible circular locking dependency|---\[ end trace)'
if grep -E -q "$FAULT_RE" "$GUEST_OUT/debug-kernel-dmesg.txt"; then
    echo "ERROR: Sanitizer/lockdep/kernel warning detected in dmesg:" >&2
    grep -E -n "$FAULT_RE" "$GUEST_OUT/debug-kernel-dmesg.txt" >&2
    exit 1
fi

KREL="$(uname -r)"
python3 - "$GUEST_OUT/debug-kernel-result.json" "$KREL" "${MODULES[@]}" <<'PY'
import json, sys
out_path, krel = sys.argv[1], sys.argv[2]
mods = sys.argv[3:]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "kernel": krel,
        "features": ["KASAN", "UBSAN", "PROVE_LOCKING", "KUNIT", "MODULES"],
        "modules_verified": mods,
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
chmod -R a+rX "$GUEST_OUT"
echo "DEBUG_KERNEL_BOOT_CHECK_PASS"
EOF
chmod +x "$IO_DIR/guest_debug_check.sh"

if ! timeout 180s vng --run "$CACHE_DIR/bzImage" --memory 2G --cpus 2 --user root --rwdir="$IO_DIR" --rodir="/lib/modules=$CACHE_DIR/mods/lib/modules" -- bash "$IO_DIR/guest_debug_check.sh" "$IO_DIR/out"; then
    echo "vng default virtiofs failed; retrying with --force-9p" >&2
    timeout 180s vng --force-9p --run "$CACHE_DIR/bzImage" --memory 2G --cpus 2 --user root --rwdir="$IO_DIR" --rodir="/lib/modules=$CACHE_DIR/mods/lib/modules" -- bash "$IO_DIR/guest_debug_check.sh" "$IO_DIR/out"
fi

cp -f "$IO_DIR/out/"* "$OUT_DIR/"
test -f "$OUT_DIR/debug-kernel-result.json"
grep -q '"status": "pass"' "$OUT_DIR/debug-kernel-result.json"
cat "$OUT_DIR/debug-kernel-result.json"
