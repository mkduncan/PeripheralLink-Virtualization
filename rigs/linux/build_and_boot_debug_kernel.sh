#!/usr/bin/env bash
set -euo pipefail

KERNEL_SERIES="${KERNEL_SERIES:-6.12}"
case "$KERNEL_SERIES" in
    6.12)
        PINNED_KERNEL_VERSION="6.12.123"
        PINNED_KERNEL_SHA256="392e4f76ff9c70efabf4dc6d35ed340934b8b8c58e1c02fe8e19c53d842d37d5"
        ;;
    6.6)
        PINNED_KERNEL_VERSION="6.6.165"
        PINNED_KERNEL_SHA256="d843e7bf83dda952fd3630f3eca90130898c96727af8801eaf12b5b27d6b4d08"
        ;;
    *)
        echo "ERROR: Unsupported KERNEL_SERIES '$KERNEL_SERIES' (add an explicit version + SHA-256 pin)" >&2
        exit 1
        ;;
esac

CHECK_PIN_ONLY=0
if [ "${1:-}" = "--check-pin" ]; then
    CHECK_PIN_ONLY=1
fi

KVER="${KERNEL_VERSION:-$PINNED_KERNEL_VERSION}"
KSHA="${KERNEL_SHA256:-$PINNED_KERNEL_SHA256}"
if [ "$KVER" != "$PINNED_KERNEL_VERSION" ]; then
    echo "ERROR: Debug kernel version mismatch: got '$KVER', pinned '$PINNED_KERNEL_VERSION'" >&2
    exit 1
fi
if [ "$KSHA" != "$PINNED_KERNEL_SHA256" ]; then
    echo "ERROR: Debug kernel SHA-256 pin mismatch: got '$KSHA', pinned '$PINNED_KERNEL_SHA256'" >&2
    exit 1
fi
echo "Pinned debug kernel verified: version=$KVER sha256=$KSHA"
if [ "$CHECK_PIN_ONLY" -eq 1 ]; then
    exit 0
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VIRT_ROOT="${VIRT_ROOT:-$(cd "$SCRIPT_DIR/../.." && pwd)}"
BUILD_DIR="${BUILD_DIR:-$VIRT_ROOT/build/linux}"
CACHE_DIR="${CACHE_DIR:-/tmp/pl-debug-kernel-cache}"
OUT_DIR="${OUT_DIR:-/tmp/pl-debug-kernel-out}"
WORK_DIR="${WORK_DIR:-/tmp/pl-debug-kernel-work}"
IO_DIR="${IO_DIR:-${RUNNER_TEMP:-$PWD/.pl-debug-vng-io}/pl-debug-vng}"
FRAG_PATH="$VIRT_ROOT/rigs/linux/kasan-lockdep.config"

mkdir -p "$CACHE_DIR" "$OUT_DIR" "$WORK_DIR" "$IO_DIR/out" "$IO_DIR/project/bin"
trap 'cp -f "$IO_DIR/out/"* "$OUT_DIR/" 2>/dev/null || true' EXIT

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

FRAG_SHA="$(sha256sum "$FRAG_PATH" | awk '{print $1}')"
STAMP="${KVER}:${PINNED_KERNEL_SHA256}:${FRAG_SHA}"

if [ -f "$CACHE_DIR/bzImage" ] && [ -f "$CACHE_DIR/STAMP" ] && [ -f "$CACHE_DIR/PGP_VERIFIED" ] && [ -d "$CACHE_DIR/mods/lib/modules" ] && [ "$(cat "$CACHE_DIR/STAMP")" = "$STAMP" ] && [ "$(cat "$CACHE_DIR/PGP_VERIFIED")" = "true" ]; then
    echo "=== Debug kernel cache HIT ($STAMP, PGP verified) ==="
else
    echo "=== Building Linux $KVER with KASAN + UBSAN + lockdep + V4 modules ==="
    TARBALL="linux-${KVER}.tar.xz"
    SIGNFILE="linux-${KVER}.tar.sign"
    BASE_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x"
    curl -fsSL -o "$WORK_DIR/sha256sums.asc" "$BASE_URL/sha256sums.asc"
    curl -fsSL -o "$WORK_DIR/$SIGNFILE" "$BASE_URL/$SIGNFILE"
    curl -fsSL -o "$WORK_DIR/$TARBALL" "$BASE_URL/$TARBALL"

    EXPECTED_SHA="$(awk -v tb="$TARBALL" '$2 == tb { print $1; exit }' "$WORK_DIR/sha256sums.asc")"
    test -n "$EXPECTED_SHA" || { echo "ERROR: Missing SHA-256 for $TARBALL in sha256sums.asc" >&2; exit 1; }
    if [ "$EXPECTED_SHA" != "$PINNED_KERNEL_SHA256" ]; then
        echo "ERROR: Upstream sha256sums.asc disagrees with pinned SHA-256 for $TARBALL: got $EXPECTED_SHA pinned $PINNED_KERNEL_SHA256" >&2
        exit 1
    fi
    ACTUAL_SHA="$(sha256sum "$WORK_DIR/$TARBALL" | awk '{print $1}')"
    if [ "$PINNED_KERNEL_SHA256" != "$ACTUAL_SHA" ]; then
        echo "ERROR: SHA-256 mismatch for $TARBALL: expected $PINNED_KERNEL_SHA256 got $ACTUAL_SHA" >&2
        exit 1
    fi
    echo "Verified $TARBALL pinned SHA-256: $ACTUAL_SHA"

    export GNUPGHOME="$WORK_DIR/gnupg"
    rm -rf "$GNUPGHOME"
    mkdir -p "$GNUPGHOME"
    chmod 700 "$GNUPGHOME"
    KEY_GREGKH="647F28654894E3BD457199BE38DBBDC86092693E"
    KEY_SASHAL="E27E5D8A3403A2EF66873BBCDEA66FF797772CDC"
    gpg --batch --locate-keys gregkh@kernel.org sashal@kernel.org || \
        gpg --batch --keyserver hkps://keyserver.ubuntu.com --recv-keys "$KEY_GREGKH" "$KEY_SASHAL" || \
        gpg --batch --keyserver hkps://keys.openpgp.org --recv-keys "$KEY_GREGKH" "$KEY_SASHAL"

    rm -f "$WORK_DIR/gpg-status.txt"
    xz -cd "$WORK_DIR/$TARBALL" | gpg --batch --status-fd 3 --verify "$WORK_DIR/$SIGNFILE" - 3>"$WORK_DIR/gpg-status.txt"
    cat "$WORK_DIR/gpg-status.txt"
    grep -E -q "^\[GNUPG:\] VALIDSIG (${KEY_GREGKH}|${KEY_SASHAL})\\b" "$WORK_DIR/gpg-status.txt" || {
        echo "ERROR: PGP VALIDSIG check failed for $TARBALL ($SIGNFILE)" >&2
        exit 1
    }
    echo "Verified kernel tarball PGP signature ($SIGNFILE)"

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
        CONFIG_USB_CONFIGFS_ACM=y CONFIG_USB_CONFIGFS_F_PRINTER=y CONFIG_UHID=m \
        CONFIG_BT_HCIVHCI=m CONFIG_MAC80211_HWSIM=m \
        CONFIG_CRYPTO_USER_API_HASH=y CONFIG_CRYPTO_USER_API_SKCIPHER=y; do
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
    printf 'true\n' > "$CACHE_DIR/PGP_VERIFIED"

    rm -rf "$WORK_DIR/src" "$GNUPGHOME"
fi

CONTRACT_DIR="${CONTRACT_DIR:-$(cd "$VIRT_ROOT/../PeripheralLink-Contract" && pwd)}"
if [ -d "$VIRT_ROOT/linux/kmod/pl_vtty" ] && [ -d "$CACHE_DIR/kbuild" ]; then
    echo "=== Static checks & build for pl_vtty.ko + pl_vtty_kunit.ko (${KERNEL_SERIES} LTS) ==="
    VTTY_BUILD="$WORK_DIR/pl_vtty"
    rm -rf "$VTTY_BUILD"
    cp -R "$VIRT_ROOT/linux/kmod/pl_vtty" "$VTTY_BUILD"

    echo "--- Running test_pl_vtty_uapi (35 static asserts vs PeripheralLink-Contract) ---"
    gcc -std=c11 -Wall -Wextra -Werror "-I$CONTRACT_DIR/include" "$VTTY_BUILD/test_pl_vtty_uapi.c" -o "$VTTY_BUILD/test_pl_vtty_uapi"
    "$VTTY_BUILD/test_pl_vtty_uapi"

    echo "--- Running checkpatch.pl --strict ---"
    if [ -x "$CACHE_DIR/kbuild/scripts/checkpatch.pl" ] || [ -f "$CACHE_DIR/kbuild/scripts/checkpatch.pl" ]; then
        perl "$CACHE_DIR/kbuild/scripts/checkpatch.pl" --strict --no-tree -f \
            "$VTTY_BUILD/pl_vtty.c" "$VTTY_BUILD/pl_vtty_kunit.c" \
            "$VTTY_BUILD/pl_vtty_uapi.h" "$VTTY_BUILD/pl_vtty_wire.h" \
            | tee "$OUT_DIR/pl-vtty-checkpatch.log"
    fi

    echo "--- Building pl_vtty.ko & pl_vtty_kunit.ko with sparse (C=2) ---"
    make -C "$CACHE_DIR/kbuild" M="$VTTY_BUILD" ARCH=x86 PL_VTTY_BUILD_KUNIT=1 C=2 CHECK=sparse CF="-D__CHECK_ENDIAN__" modules \
        2>&1 | tee "$OUT_DIR/pl-vtty-kbuild-sparse.log"
    if grep -E 'pl_vtty.*:[[:space:]]*(warning|error):' "$OUT_DIR/pl-vtty-kbuild-sparse.log"; then
        echo "ERROR: sparse/compiler diagnostic in pl_vtty" >&2
        exit 1
    fi

    gcc -std=c11 -Wall -Wextra -Werror -pthread -O2 "-I$CONTRACT_DIR/include" \
        "$VTTY_BUILD/test_pl_vtty_runtime.c" "$CONTRACT_DIR/src/pl_contract_wire.c" \
        -o "$IO_DIR/project/bin/test_pl_vtty_runtime"
    mkdir -p "$IO_DIR/project/kmod"
    cp "$VTTY_BUILD/pl_vtty.ko" "$IO_DIR/project/kmod/pl_vtty.ko"
    cp "$VTTY_BUILD/pl_vtty_kunit.ko" "$IO_DIR/project/kmod/pl_vtty_kunit.ko"
    if [ -n "${PL_VTTY_SDK_BIN:-}" ] && [ -x "${PL_VTTY_SDK_BIN:-}" ]; then
        cp "$PL_VTTY_SDK_BIN" "$IO_DIR/project/bin/test_pl_vtty_sdk"
    fi
fi

cat > "$IO_DIR/guest_debug_check.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

GUEST_OUT="$1"
IO_ROOT="$(dirname "$GUEST_OUT")"
mkdir -p "$GUEST_OUT"

echo "=== Debug kernel guest uname ==="
uname -a
dmesg > /tmp/boot-dmesg.txt
grep -q 'Hypervisor detected: KVM' /tmp/boot-dmesg.txt || { echo "ERROR: Guest dmesg does not show KVM" >&2; exit 1; }

echo "=== Running project binaries inside KASAN+UBSAN+lockdep KVM guest ==="
{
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
    assert r, "Timeout reading from PTY in debug guest"
    reply = os.read(fd, 256).decode("utf-8", errors="replace")
    assert "PL-REF-LP1" in reply, f"Bad PTY reply: {reply!r}"
    print("DEBUG_GUEST_PTY_OK:", reply.strip())
finally:
    os.close(fd)
PY
    kill "$BPID" 2>/dev/null || true
    wait "$BPID" 2>/dev/null || true
} | tee "$GUEST_OUT/project-tests.log"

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

echo "=== Executing all Linux V3/V4 device scripts inside $(uname -r) KASAN+UBSAN+lockdep KVM guest ==="
bash "$IO_ROOT/project/verify_linux_v4_devices.sh" "$IO_ROOT/project" "$GUEST_OUT/v4-devices-summary.json" --require-dummy-hcd | tee -a "$GUEST_OUT/project-tests.log"

if [ -f "$IO_ROOT/project/kmod/pl_vtty.ko" ]; then
    echo "=== Executing pl_vtty runtime, SDK modem-line & KUnit tests inside $(uname -r) debug KVM guest ==="
    SDK_ARG=""
    if [ -x "$IO_ROOT/project/bin/test_pl_vtty_sdk" ]; then
        SDK_ARG="$IO_ROOT/project/bin/test_pl_vtty_sdk"
    fi
    bash "$IO_ROOT/project/verify_pl_vtty.sh" "$IO_ROOT/project/kmod" "$IO_ROOT/project/bin/test_pl_vtty_runtime" "$SDK_ARG" "$GUEST_OUT/pl-vtty-debug-summary.json" | tee -a "$GUEST_OUT/project-tests.log"
    grep -q "PL_VTTY_UNLOAD_OK" "$GUEST_OUT/project-tests.log" || { echo "ERROR: Missing PL_VTTY_UNLOAD_OK" >&2; exit 1; }
fi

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
        "kvm_verified": True,
        "pgp_verified": True,
        "project_tests_passed": True,
        "features": ["KASAN", "UBSAN", "PROVE_LOCKING", "KUNIT", "MODULES"],
        "v4_scripts_passed": True,
        "modules_verified": mods,
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
chmod -R a+rX "$GUEST_OUT"
echo "DEBUG_KERNEL_BOOT_CHECK_PASS"
EOF
chmod +x "$IO_DIR/guest_debug_check.sh"

timeout 300s vng --force-9p --run "$CACHE_DIR/bzImage" --memory 2G --cpus 2 --user root --rwdir="$IO_DIR" --rodir="/lib/modules=$CACHE_DIR/mods/lib/modules" -- bash "$IO_DIR/guest_debug_check.sh" "$IO_DIR/out"

cp -f "$IO_DIR/out/"* "$OUT_DIR/"
test -f "$OUT_DIR/debug-kernel-result.json"
grep -q '"status": "pass"' "$OUT_DIR/debug-kernel-result.json"
cat "$OUT_DIR/debug-kernel-result.json"
