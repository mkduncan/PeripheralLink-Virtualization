#!/usr/bin/env bash
set -euo pipefail

# Windows Server 2025 Evaluation KVM Guest Rig (Work Item 3C)
# Downloads official evaluation & VirtIO ISOs inside the job (never cached/uploaded),
# installs Windows Server Core unattended under OVMF/KVM, enables test-signing and
# Driver Verifier on KMDF drivers inside the guest, runs verification + removal,
# collects results via the PLIO secondary FAT32 disk, and deletes all VM media on exit.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

STAGE_DIR="${1:-}"
RESULTS_DIR="${2:-${REPO_ROOT}/build/windows-guest-results}"

if [[ -z "${STAGE_DIR}" || ! -d "${STAGE_DIR}/drivers" || ! -f "${STAGE_DIR}/tools/guest_driver_test.exe" || ! -f "${STAGE_DIR}/tools/signtool.exe" ]]; then
  echo "Usage: $0 <unsigned-stage-dir> [results-dir]" >&2
  echo "Expected <unsigned-stage-dir>/drivers, tools/guest_driver_test.exe, tools/signtool.exe" >&2
  exit 2
fi

mkdir -p "${RESULTS_DIR}"

echo "=== Freeing unused runner packages for VM scratch space ==="
sudo rm -rf /usr/share/dotnet /usr/local/lib/android /opt/ghc /usr/share/swift /opt/hostedtoolcache/CodeQL 2>/dev/null || true

pick_workdir_base() {
  local best_path=""
  local best_avail=0
  for candidate in /mnt /var/tmp /tmp "${RUNNER_TEMP:-/tmp}"; do
    if [[ -d "${candidate}" ]]; then
      local avail
      avail="$(df -Pk "${candidate}" | awk 'NR==2 {print $4}')"
      if [[ -n "${avail}" && "${avail}" -gt "${best_avail}" ]]; then
        best_avail="${avail}"
        best_path="${candidate}"
      fi
    fi
  done
  echo "${best_path}"
}

WORK_BASE="$(pick_workdir_base)"
WORKDIR="${WORK_BASE}/pl-win-guest-$$"
sudo mkdir -p "${WORKDIR}"
sudo chown "$(id -u):$(id -g)" "${WORKDIR}"

cleanup() {
  set +e
  if [[ -n "${QEMU_PID:-}" ]] && kill -0 "${QEMU_PID}" 2>/dev/null; then
    kill "${QEMU_PID}" 2>/dev/null || true
    sleep 2
    kill -9 "${QEMU_PID}" 2>/dev/null || true
  fi
  rm -rf "${WORKDIR}" 2>/dev/null || sudo rm -rf "${WORKDIR}" 2>/dev/null || true
}
trap cleanup EXIT

AVAIL_GB="$(df -BG "${WORKDIR}" | awk 'NR==2 {gsub(/G/,"",$4); print $4}')"
echo "Selected WORKDIR=${WORKDIR} with ${AVAIL_GB} GB free disk"
df -h
if [[ "${AVAIL_GB}" -lt 25 ]]; then
  echo "ERROR: Insufficient free disk space (${AVAIL_GB} GB < 25 GB required)" >&2
  exit 1
fi

if [[ ! -e /dev/kvm ]]; then
  echo "ERROR: /dev/kvm is absent on runner" >&2
  exit 1
fi

echo "=== Installing QEMU, OVMF, genisoimage, mtools, p7zip-full ==="
sudo apt-get update -qq
sudo apt-get install -y -qq qemu-system-x86 qemu-utils ovmf genisoimage mtools p7zip-full dosfstools fdisk curl python3

OVMF_CODE="$(find /usr/share/OVMF -maxdepth 2 -type f -name 'OVMF_CODE*.fd' ! -iname '*secboot*' ! -iname '*ms*' ! -iname '*snakeoil*' | sort -r | head -n1 || true)"
OVMF_VARS="$(find /usr/share/OVMF -maxdepth 2 -type f -name 'OVMF_VARS*.fd' ! -iname '*secboot*' ! -iname '*ms*' ! -iname '*snakeoil*' | sort -r | head -n1 || true)"
if [[ -z "${OVMF_CODE}" || -z "${OVMF_VARS}" ]]; then
  echo "ERROR: Could not find non-Secure-Boot OVMF firmware under /usr/share/OVMF" >&2
  ls -la /usr/share/OVMF >&2 || true
  exit 1
fi
echo "Using OVMF: CODE=${OVMF_CODE} VARS=${OVMF_VARS}"
cp "${OVMF_VARS}" "${WORKDIR}/OVMF_VARS.fd"

WIN_ISO_URL="https://go.microsoft.com/fwlink/?linkid=2293312&clcid=0x409&culture=en-us&country=us"
VIRTIO_ISO_URL="https://fedorapeople.org/groups/virt/virtio-win/direct-downloads/stable-virtio/virtio-win.iso"

WIN_ISO="${WORKDIR}/win2025.iso"
VIRTIO_ISO="${WORKDIR}/virtio-win.iso"

echo "=== Downloading official Windows Server 2025 Evaluation ISO ==="
curl -fsSL --retry 4 --retry-delay 5 -o "${WIN_ISO}" "${WIN_ISO_URL}"
WIN_ISO_BYTES="$(stat -c%s "${WIN_ISO}")"
echo "Downloaded win2025.iso size=${WIN_ISO_BYTES} bytes"
if [[ "${WIN_ISO_BYTES}" -lt 1000000000 ]]; then
  echo "ERROR: win2025.iso unexpectedly small (${WIN_ISO_BYTES} bytes); aborting" >&2
  head -c 512 "${WIN_ISO}" | tr -dc '[:print:]\n' || true
  exit 1
fi
if ! isoinfo -d -i "${WIN_ISO}" >/dev/null 2>&1 && ! 7z l "${WIN_ISO}" >/dev/null 2>&1; then
  echo "ERROR: win2025.iso is not a valid ISO image" >&2
  exit 1
fi

echo "=== Downloading official stable virtio-win.iso ==="
curl -fsSL --retry 4 --retry-delay 5 -o "${VIRTIO_ISO}" "${VIRTIO_ISO_URL}"
echo "Downloaded virtio-win.iso size=$(stat -c%s "${VIRTIO_ISO}") bytes"

OEM_DIR="${WORKDIR}/oemdrv"
WINPE_DRV_DIR="${OEM_DIR}/\$WinpeDriver\$"
mkdir -p "${WINPE_DRV_DIR}/vioscsi" "${WINPE_DRV_DIR}/viostor" "${WINPE_DRV_DIR}/NetKVM"

echo "=== Extracting Windows Server 2025 (2k25 amd64) VirtIO drivers ==="
extract_virtio_drv() {
  local drv_name="$1"
  local dst_dir="${WINPE_DRV_DIR}/${drv_name}"
  7z e -y "-o${dst_dir}" "${VIRTIO_ISO}" "${drv_name}/2k25/amd64/*" >/dev/null || true
  if ! find "${dst_dir}" -maxdepth 1 -iname '*.inf' | grep -q .; then
    rm -f "${dst_dir}"/* 2>/dev/null || true
    7z e -y "-o${dst_dir}" "${VIRTIO_ISO}" "${drv_name}/2k22/amd64/*" >/dev/null || true
  fi
  if ! find "${dst_dir}" -maxdepth 1 -iname '*.inf' | grep -q .; then
    echo "ERROR: No .inf found for VirtIO driver ${drv_name} under 2k25/amd64 or 2k22/amd64" >&2
    7z l "${VIRTIO_ISO}" | head -n 80 >&2 || true
    exit 1
  fi
}

extract_virtio_drv "vioscsi"
extract_virtio_drv "viostor"
extract_virtio_drv "NetKVM"
find "${WINPE_DRV_DIR}" -type f | sort
rm -f "${VIRTIO_ISO}"

ADMIN_PW="$(python3 -c 'import secrets, string; alpha = string.ascii_letters + string.digits; print("Pl!" + "".join(secrets.choice(alpha) for _ in range(18)) + "9#")')"
export ADMIN_PW
python3 - "${SCRIPT_DIR}/autounattend.xml.in" "${OEM_DIR}/autounattend.xml" <<'PY'
import os, sys
src, dst = sys.argv[1], sys.argv[2]
txt = open(src, encoding="utf-8").read()
txt = txt.replace("__ADMIN_PASSWORD__", os.environ["ADMIN_PW"])
open(dst, "w", encoding="utf-8", newline="\n").write(txt)
PY
unset ADMIN_PW

OEM_ISO="${WORKDIR}/oemdrv.iso"
genisoimage -quiet -iso-level 3 -J -joliet-long -r -V "OEMDRV" -o "${OEM_ISO}" "${OEM_DIR}"
isoinfo -J -f -i "${OEM_ISO}" || true
rm -rf "${OEM_DIR}"

SYS_DISK="${WORKDIR}/win2025.qcow2"
qemu-img create -f qcow2 "${SYS_DISK}" 30G >/dev/null

IO_IMG="${WORKDIR}/io.img"
truncate -s 256M "${IO_IMG}"
printf 'label: dos\n2048,,c\n' | sfdisk --quiet "${IO_IMG}"
mkfs.vfat -F 32 -n "PLIO" --offset=2048 "${IO_IMG}" >/dev/null
IO_PART="${IO_IMG}@@1M"
mmd -i "${IO_PART}" ::/drivers ::/tools ::/scripts ::/results
for drv in pl_vhid pl_vnet pl_vusb; do
  if [[ -d "${STAGE_DIR}/drivers/${drv}" ]]; then
    mmd -i "${IO_PART}" "::/drivers/${drv}"
    mcopy -i "${IO_PART}" "${STAGE_DIR}/drivers/${drv}"/* "::/drivers/${drv}/"
  fi
done
mcopy -i "${IO_PART}" "${STAGE_DIR}/tools/guest_driver_test.exe" ::/tools/
mcopy -i "${IO_PART}" "${STAGE_DIR}/tools/signtool.exe" ::/tools/
if [[ -f "${STAGE_DIR}/tools/signtool.exe.manifest" ]]; then
  mcopy -i "${IO_PART}" "${STAGE_DIR}/tools/signtool.exe.manifest" ::/tools/
fi
mcopy -i "${IO_PART}" "${SCRIPT_DIR}/guest_bootstrap.ps1" ::/scripts/
mdir -i "${IO_PART}" ::

SERIAL_LOG="${RESULTS_DIR}/guest-serial.log"
: > "${SERIAL_LOG}"
QMP_SOCK="${WORKDIR}/qmp.sock"

capture_qmp_png() {
  local out_png="$1"
  local ppm_path="${WORKDIR}/screen.ppm"
  rm -f "${ppm_path}"
  python3 - "${QMP_SOCK}" "${ppm_path}" "${out_png}" <<'PY' || true
import json, os, socket, struct, sys, time, zlib

sock_path, ppm_path, out_png = sys.argv[1], sys.argv[2], sys.argv[3]
if not os.path.exists(sock_path):
    sys.exit(0)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5.0)
s.connect(sock_path)
with s:
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    cmd = json.dumps({"execute": "screendump", "arguments": {"filename": ppm_path}}).encode("utf-8") + b"\n"
    f.write(cmd)
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        line = f.readline()
        if not line:
            break
        msg = json.loads(line.decode("utf-8"))
        if "return" in msg or "error" in msg:
            break

if not os.path.exists(ppm_path):
    sys.exit(0)

raw = open(ppm_path, "rb").read()
tokens = []
i = 0
n = len(raw)
while len(tokens) < 4 and i < n:
    while i < n and raw[i] in b" \t\r\n":
        i += 1
    if i < n and raw[i] == ord("#"):
        while i < n and raw[i] != ord("\n"):
            i += 1
        continue
    start = i
    while i < n and raw[i] not in b" \t\r\n#":
        i += 1
    if i > start:
        tokens.append(raw[start:i].decode("ascii"))
i += 1
if len(tokens) < 4 or tokens[0] != "P6":
    sys.exit(0)
w, h = int(tokens[1]), int(tokens[2])
pixels = raw[i:i + w * h * 3]
if len(pixels) < w * h * 3:
    sys.exit(0)

stride = w * 3
scanlines = bytearray()
for y in range(h):
    scanlines.append(0)
    scanlines.extend(pixels[y * stride:(y + 1) * stride])

def png_chunk(tag, payload):
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)

ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
idat = zlib.compress(bytes(scanlines), level=6)
png_bytes = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) + png_chunk(b"IDAT", idat) + png_chunk(b"IEND", b"")
tmp_png = out_png + ".tmp"
open(tmp_png, "wb").write(png_bytes)
os.replace(tmp_png, out_png)
PY
  rm -f "${ppm_path}" 2>/dev/null || true
}

# Re-apply /dev/kvm permissions AFTER apt-get (installing qemu resets udev permissions on /dev/kvm)
sudo chmod 666 /dev/kvm
ls -la /dev/kvm

echo "=== Booting Windows Server 2025 Evaluation Guest under KVM ==="
qemu-system-x86_64 \
  -machine q35,accel=kvm \
  -cpu host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_time \
  -smp 4 \
  -m 8192 \
  -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}" \
  -drive "if=pflash,format=raw,file=${WORKDIR}/OVMF_VARS.fd" \
  -device virtio-scsi-pci,id=scsi0 \
  -drive "file=${SYS_DISK},format=qcow2,if=none,id=hd0,discard=unmap" \
  -device scsi-hd,drive=hd0,bus=scsi0.0,scsi-id=0,lun=0,bootindex=1 \
  -drive "file=${IO_IMG},format=raw,if=none,id=hd1" \
  -device scsi-hd,drive=hd1,bus=scsi0.0,scsi-id=1,lun=0 \
  -drive "file=${WIN_ISO},media=cdrom,if=none,id=cd0,readonly=on" \
  -device ide-cd,drive=cd0,bus=ide.0,bootindex=2 \
  -drive "file=${OEM_ISO},media=cdrom,if=none,id=cd1,readonly=on" \
  -device ide-cd,drive=cd1,bus=ide.1 \
  -netdev user,id=net0 \
  -device virtio-net-pci,netdev=net0 \
  -serial "file:${SERIAL_LOG}" \
  -qmp "unix:${QMP_SOCK},server=on,wait=off" \
  -display none \
  -vga std \
  -device qemu-xhci \
  -device usb-kbd \
  >"${RESULTS_DIR}/qemu-stdout.log" 2>"${RESULTS_DIR}/qemu-stderr.log" &
QEMU_PID=$!

sleep 2
if ! kill -0 "${QEMU_PID}" 2>/dev/null; then
  echo "ERROR: QEMU exited immediately" >&2
  cat "${RESULTS_DIR}/qemu-stderr.log" >&2 || true
  exit 1
fi

# Feed space/return over QMP during initial UEFI boot to pass "Press any key to boot from CD or DVD..."
python3 - "${QMP_SOCK}" <<'PY' || true
import json, socket, sys, time
sock_path = sys.argv[1]
deadline = time.monotonic() + 20.0
while time.monotonic() < deadline:
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(2.0)
        s.connect(sock_path)
        break
    except OSError:
        time.sleep(0.5)
else:
    sys.exit(0)

with s:
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    for _ in range(25):
        for key in ("spc", "ret"):
            cmd = json.dumps({
                "execute": "send-key",
                "arguments": {"keys": [{"type": "qcode", "data": key}], "hold-time": 50},
            }).encode("utf-8") + b"\n"
            f.write(cmd)
            f.readline()
        time.sleep(1.0)
PY

TIMEOUT_SECS=5400
ELAPSED=0
TIMED_OUT=0
echo "=== Waiting up to ${TIMEOUT_SECS}s for unattended install + 2 reboots + Driver Verifier + shutdown ==="
while kill -0 "${QEMU_PID}" 2>/dev/null; do
  if [[ "${ELAPSED}" -ge "${TIMEOUT_SECS}" ]]; then
    TIMED_OUT=1
    capture_qmp_png "${RESULTS_DIR}/screen-timeout.png"
    echo "ERROR: Guest exceeded ${TIMEOUT_SECS}s timeout; shutting down QEMU" >&2
    kill "${QEMU_PID}" 2>/dev/null || true
    sleep 3
    kill -9 "${QEMU_PID}" 2>/dev/null || true
    break
  fi
  sleep 15
  ELAPSED=$((ELAPSED + 15))
  if (( ELAPSED % 60 == 0 )); then
    qcow_mb="$(du -m "${SYS_DISK}" 2>/dev/null | cut -f1 || echo 0)"
    ser_bytes="$(stat -c%s "${SERIAL_LOG}" 2>/dev/null || echo 0)"
    echo "  elapsed=${ELAPSED}s qcow2=${qcow_mb}MB serial=${ser_bytes}B"
  fi
  if (( ELAPSED % 300 == 0 )); then
    capture_qmp_png "${RESULTS_DIR}/screen-latest.png"
  fi
done

wait "${QEMU_PID}" 2>/dev/null || true
QEMU_PID=""

echo "=== Extracting PLIO ::/results from io.img ==="
mkdir -p "${RESULTS_DIR}/plio"
mcopy -s -i "${IO_PART}" ::/results/* "${RESULTS_DIR}/plio/" 2>/dev/null || true

ls -laR "${RESULTS_DIR}" || true
if [[ -s "${RESULTS_DIR}/qemu-stderr.log" ]]; then
  echo "=== qemu-stderr.log ==="
  cat "${RESULTS_DIR}/qemu-stderr.log"
fi
if [[ -s "${SERIAL_LOG}" ]]; then
  echo "=== guest-serial.log ==="
  cat "${SERIAL_LOG}"
fi
if [[ -f "${RESULTS_DIR}/plio/guest.log" ]]; then
  echo "=== plio/guest.log ==="
  cat "${RESULTS_DIR}/plio/guest.log"
fi

SUMMARY_JSON="${RESULTS_DIR}/plio/guest-summary.json"
if [[ "${TIMED_OUT}" -ne 0 || ! -f "${SUMMARY_JSON}" ]]; then
  echo "ERROR: Windows guest rig failed (timed_out=${TIMED_OUT}, summary_exists=$(test -f "${SUMMARY_JSON}" && echo yes || echo no))" >&2
  exit 1
fi

echo "=== plio/guest-summary.json ==="
cat "${SUMMARY_JSON}"

python3 - "${SUMMARY_JSON}" <<'PY'
import json, sys
raw = open(sys.argv[1], "rb").read().decode("utf-8-sig")
d = json.loads(raw)
print("Parsed guest-summary:", d.get("status"), "verifier=", d.get("verifier_active"),
      "bugcheck=", d.get("bugcheck_detected"), "minidumps=", d.get("minidump_count"))
assert d.get("status") == "pass", f"Guest rig failed: {d}"
assert d.get("testsigning_enabled") is True, f"Test-signing off: {d}"
assert d.get("verifier_active") is True, f"Driver Verifier inactive: {d}"
assert d.get("bugcheck_detected") is False, f"Bugcheck detected: {d}"
assert d.get("minidump_count", 1) == 0, f"Minidumps found: {d}"
PY
