#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VIRT_ROOT="${VIRT_ROOT:-$(cd "$SCRIPT_DIR/../.." && pwd)}"
KERNEL_SERIES="${KERNEL_SERIES:-6.12}"
CACHE_DIR="${CACHE_DIR:-/tmp/pl-debug-kernel-cache}"
OUT_DIR="${OUT_DIR:-/tmp/pl-debug-kernel-out}"
WORK_DIR="${WORK_DIR:-/tmp/pl-debug-kernel-work}"
FRAG_PATH="$VIRT_ROOT/rigs/linux/kasan-lockdep.config"

mkdir -p "$CACHE_DIR" "$OUT_DIR" "$WORK_DIR"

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

if [ -f "$CACHE_DIR/bzImage" ] && [ -f "$CACHE_DIR/STAMP" ] && [ "$(cat "$CACHE_DIR/STAMP")" = "$STAMP" ]; then
    echo "=== Debug kernel cache HIT ($STAMP) ==="
else
    echo "=== Building Linux $KVER with KASAN + UBSAN + lockdep + KUnit ==="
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

    for opt in CONFIG_KASAN=y CONFIG_UBSAN=y CONFIG_PROVE_LOCKING=y CONFIG_KUNIT=y CONFIG_MODULES=y; do
        grep -q "^${opt}$" "$SRC/.config" || { echo "ERROR: Missing $opt in merged .config" >&2; exit 1; }
    done

    make -C "$SRC" -j"$(nproc)" bzImage modules_prepare

    rm -rf "$CACHE_DIR/kbuild"
    mkdir -p "$CACHE_DIR/kbuild/arch/x86"
    cp "$SRC/arch/x86/boot/bzImage" "$CACHE_DIR/bzImage"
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

cat > "$WORK_DIR/guest_debug_check.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

OUT_DIR="$1"
mkdir -p "$OUT_DIR"

echo "=== Debug kernel guest uname ==="
uname -a

test -r /proc/config.gz
zcat /proc/config.gz > "$OUT_DIR/debug-kernel-proc-config.txt"
for opt in CONFIG_KASAN=y CONFIG_UBSAN=y CONFIG_PROVE_LOCKING=y CONFIG_KUNIT=y CONFIG_MODULES=y; do
    grep -q "^${opt}$" "$OUT_DIR/debug-kernel-proc-config.txt" || { echo "ERROR: Runtime /proc/config.gz missing $opt" >&2; exit 1; }
done

test -r /proc/lockdep_stats
head -n 10 /proc/lockdep_stats

dmesg > "$OUT_DIR/debug-kernel-dmesg.txt"
grep -E -q '(KASAN|KernelAddressSanitizer)' "$OUT_DIR/debug-kernel-dmesg.txt" || { echo "ERROR: KASAN init not found in dmesg" >&2; exit 1; }
grep -E -q '(Lock dependency validator|lockdep)' "$OUT_DIR/debug-kernel-dmesg.txt" || { echo "ERROR: lockdep init not found in dmesg" >&2; exit 1; }

if grep -E -q '(BUG:|Oops:|KASAN:|UBSAN:|possible circular locking dependency|WARNING:)' "$OUT_DIR/debug-kernel-dmesg.txt"; then
    echo "ERROR: Sanitizer/lockdep/kernel warning detected in dmesg:" >&2
    grep -E -n '(BUG:|Oops:|KASAN:|UBSAN:|possible circular locking dependency|WARNING:)' "$OUT_DIR/debug-kernel-dmesg.txt" >&2
    exit 1
fi

KREL="$(uname -r)"
python3 - "$OUT_DIR/debug-kernel-result.json" "$KREL" <<'PY'
import json, sys
out_path, krel = sys.argv[1], sys.argv[2]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "kernel": krel,
        "features": ["KASAN", "UBSAN", "PROVE_LOCKING", "KUNIT", "MODULES"],
        "dmesg_clean": True
    }, f, indent=2)
    f.write("\n")
PY
echo "DEBUG_KERNEL_BOOT_CHECK_PASS"
EOF
chmod +x "$WORK_DIR/guest_debug_check.sh"

if ! vng --run "$CACHE_DIR/bzImage" --memory 2G --cpus 2 --user root -- bash "$WORK_DIR/guest_debug_check.sh" "$OUT_DIR"; then
    echo "vng default virtiofs failed; retrying with --force-9p" >&2
    vng --force-9p --run "$CACHE_DIR/bzImage" --memory 2G --cpus 2 --user root -- bash "$WORK_DIR/guest_debug_check.sh" "$OUT_DIR"
fi

test -f "$OUT_DIR/debug-kernel-result.json"
grep -q '"status": "pass"' "$OUT_DIR/debug-kernel-result.json"
cat "$OUT_DIR/debug-kernel-result.json"
