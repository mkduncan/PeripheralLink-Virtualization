#!/usr/bin/env bash
set -euo pipefail

KMOD_DIR="$1"
RUNTIME_BIN="$2"
SDK_BIN="${3:-}"
OUT_JSON="${4:-/tmp/pl-vtty-summary.json}"

KUNIT_STATUS="not_built"
SDK_STATUS="not_run"

rmmod pl_vtty 2>/dev/null || true
insmod "$KMOD_DIR/pl_vtty.ko" pairs=2
sleep 0.2
for n in 0 1 2 3; do
    test -c "/dev/plvtty${n}" || { echo "ERROR: /dev/plvtty${n} missing" >&2; exit 1; }
done

"$RUNTIME_BIN"

rmmod pl_vtty
insmod "$KMOD_DIR/pl_vtty.ko" pairs=1
test -c /dev/plvtty0 && test -c /dev/plvtty1

if [ -n "$SDK_BIN" ] && [ -x "$SDK_BIN" ]; then
    "$SDK_BIN" /dev/plvtty0 /dev/plvtty1
    SDK_STATUS="pass"
fi

echo "Unloading pl_vtty module..."
rmmod pl_vtty
if grep -q '^pl_vtty ' /proc/modules; then
    echo "ERROR: pl_vtty still listed in /proc/modules after rmmod" >&2
    exit 1
fi
if ls /dev/plvtty* >/dev/null 2>&1; then
    echo "ERROR: /dev/plvtty* device nodes remain after rmmod" >&2
    ls -la /dev/plvtty* >&2
    exit 1
fi
echo "PL_VTTY_UNLOAD_OK"

if [ -f "$KMOD_DIR/pl_vtty_kunit.ko" ]; then
    insmod "$KMOD_DIR/pl_vtty_kunit.ko"
    sleep 0.2
    if [ -r /sys/kernel/debug/kunit/pl_vtty/results ]; then
        cat /sys/kernel/debug/kunit/pl_vtty/results
    fi
    dmesg > /tmp/pl-vtty-dmesg.txt
    grep -E 'pl_vtty|KTAP' /tmp/pl-vtty-dmesg.txt | tail -n 30 || true
    grep -q 'ok [0-9]* pl_vtty' /tmp/pl-vtty-dmesg.txt || { echo "ERROR: KUnit pl_vtty did not report pass" >&2; exit 1; }
    rmmod pl_vtty_kunit
    KUNIT_STATUS="pass"
fi

KREL="$(uname -r)"
python3 - "$OUT_JSON" "$KREL" "$KUNIT_STATUS" "$SDK_STATUS" <<'PY'
import json, sys
out, krel, kunit, sdk = sys.argv[1:5]
with open(out, "w", encoding="utf-8") as f:
    json.dump({
        "status": "pass",
        "kernel": krel,
        "runtime_test": "pass",
        "kunit": kunit,
        "sdk_modem_test": sdk,
        "reload_unload": "pass"
    }, f, indent=2)
    f.write("\n")
PY
