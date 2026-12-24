#!/usr/bin/env bash
set -euo pipefail

# Dual Windows Server 2025 Eval KVM Guests UDP Rig (Lab Work Item 9 Part 2)
# - Installs Windows Server 2025 Eval ONCE into base.qcow2 (with pl_vnet + Driver Verifier + unpacked SDK pl-cli.exe)
# - Creates two thin CoW qcow2 overlays (guestA.qcow2, guestB.qcow2)
# - Boots Guest A (192.0.2.2, MAC 02-50-4C-00-00-01) and Guest B (192.0.2.3, MAC 02-50-4C-00-00-02) concurrently
#   with -netdev user,restrict=on,guestfwd=... carrying ONLY the L2 wire tunnel to host vnet_l2_bridge.py
# - Zero static ARP entries, zero host bridging, all test IP/ARP/UDP flows over pl_vnet in both guests
# - Verifies 1,000 numbered datagrams (1..1,472 B) clean + 5% planted bridge loss (gaps == bridge drop log)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

STAGE_DIR="${1:-}"
RESULTS_DIR="${2:-${REPO_ROOT}/build/windows-two-guest-results}"
SDK_TAG="${SDK_TAG:-v0.8.0}"
PL_RUN_ID="${PL_RUN_ID:-unset}"
PL_LAB_COMMIT="${PL_LAB_COMMIT:-unset}"
PL_SDK_COMMIT="${PL_SDK_COMMIT:-unset}"
MEASURE_MODE="${MEASURE_MODE:-0}"
PACE_US="${PACE_US:-2500}"
MAX_TRIALS="${MAX_TRIALS:-1}"
# TWO_WAY_PASSES > 0 runs only the two-way test, that many times, and counts the datagrams that were lost.
TWO_WAY_PASSES="${TWO_WAY_PASSES:-0}"
if [[ "${TWO_WAY_PASSES}" -gt 0 ]]; then
  MEASURE_MODE=2
  MAX_TRIALS="${TWO_WAY_PASSES}"
fi
STOP_ON_FAILURES="${STOP_ON_FAILURES:-0}"
RING_SLOTS_LABEL="${RING_SLOTS_LABEL:-256}"
BIDI_PAIRS_AB="${BIDI_PAIRS_AB:-20,60,100,140,180,220,260,300,340,380,420,460,500,540,580,620,660,700,740,780}"
BIDI_PAIRS_BA="${BIDI_PAIRS_BA:-30,70,110,150,190,230,270,310,350,390,430,470,510,550,590,630,670,710,750,790}"

if [[ -z "${STAGE_DIR}" || ! -f "${STAGE_DIR}/drivers/pl_vnet/pl_vnet.inf" || ! -f "${STAGE_DIR}/drivers/pl_vnet/pl_vnet.sys" || ! -f "${STAGE_DIR}/drivers/pl_vnet/pl_vnet.cat" || ! -f "${STAGE_DIR}/tools/hosted_driver_load.exe" ]]; then
  echo "Usage: $0 <unsigned-stage-dir> [results-dir]" >&2
  exit 2
fi

if find "${STAGE_DIR}" -type f \( -iname 'signtool*' -o -iname '*.pfx' -o -iname '*.p12' -o -iname '*.cer' -o -iname '*.key' \) | grep -q .; then
  echo "ERROR: Forbidden Microsoft binary or certificate material found in ${STAGE_DIR}" >&2
  find "${STAGE_DIR}" -type f >&2
  exit 2
fi

mkdir -p "${RESULTS_DIR}"

echo "=== Freeing unused runner packages for dual-guest scratch space ==="
sudo rm -rf /usr/share/dotnet /usr/local/lib/android /opt/ghc /usr/share/swift /opt/hostedtoolcache/CodeQL 2>/dev/null || true

pick_workdir_base() {
  local best_path="" best_avail=0 avail
  for candidate in /mnt /var/tmp /tmp "${RUNNER_TEMP:-/tmp}"; do
    if [[ -d "${candidate}" ]]; then
      avail="$(df -Pk "${candidate}" | awk 'NR==2 {print $4}')"
      if [[ -n "${avail}" && "${avail}" -gt "${best_avail}" ]]; then
        best_avail="${avail}"
        best_path="${candidate}"
      fi
    fi
  done
  echo "${best_path}"
}

WORKDIR="$(pick_workdir_base)/pl-win-two-guest-$$"
sudo mkdir -p "${WORKDIR}"
sudo chown "$(id -u):$(id -g)" "${WORKDIR}"

QEMU_BASE_PID=""
QEMU_A_PID=""
QEMU_B_PID=""
BRIDGE_CLEAN_PID=""
BRIDGE_LOSS_PID=""
BRIDGE_BIDI_PID=""
BRIDGE_REPEAT_PIDS=()

cleanup() {
  set +e
  for pid in "${QEMU_A_PID}" "${QEMU_B_PID}" "${QEMU_BASE_PID}" "${BRIDGE_CLEAN_PID}" "${BRIDGE_LOSS_PID}" "${BRIDGE_BIDI_PID}" "${BRIDGE_REPEAT_PIDS[@]}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill "${pid}" 2>/dev/null || true
    fi
  done
  sleep 2
  for pid in "${QEMU_A_PID}" "${QEMU_B_PID}" "${QEMU_BASE_PID}" "${BRIDGE_CLEAN_PID}" "${BRIDGE_LOSS_PID}" "${BRIDGE_BIDI_PID}" "${BRIDGE_REPEAT_PIDS[@]}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill -9 "${pid}" 2>/dev/null || true
    fi
  done
  rm -rf "${WORKDIR}" 2>/dev/null || sudo rm -rf "${WORKDIR}" 2>/dev/null || true
}
trap cleanup EXIT

AVAIL_GB="$(df -BG "${WORKDIR}" | awk 'NR==2 {gsub(/G/,"",$4); print $4}')"
MEM_MB="$(awk '/MemTotal:/ {printf "%d", $2/1024}' /proc/meminfo)"
echo "WORKDIR=${WORKDIR} AVAIL_GB=${AVAIL_GB} MEM_MB=${MEM_MB}"
df -h
if [[ "${AVAIL_GB}" -lt 25 || "${MEM_MB}" -lt 12000 ]]; then
  echo "RUNNER_CAPACITY_INSUFFICIENT disk_gb=${AVAIL_GB} mem_mb=${MEM_MB}" >&2
  exit 75
fi
test -e /dev/kvm || { echo "ERROR: /dev/kvm absent" >&2; exit 1; }

echo "=== Installing QEMU, OVMF, genisoimage, mtools, p7zip-full, osslsigncode, openssl, unzip ==="
sudo apt-get update -qq
sudo apt-get install -y -qq qemu-system-x86 qemu-utils ovmf genisoimage mtools p7zip-full dosfstools fdisk curl python3 osslsigncode openssl unzip
sudo chmod 666 /dev/kvm

OVMF_CODE="$(find /usr/share/OVMF -maxdepth 2 -type f -name 'OVMF_CODE*.fd' ! -iname '*secboot*' ! -iname '*ms*' ! -iname '*snakeoil*' | sort -r | head -n1 || true)"
OVMF_VARS="$(find /usr/share/OVMF -maxdepth 2 -type f -name 'OVMF_VARS*.fd' ! -iname '*secboot*' ! -iname '*ms*' ! -iname '*snakeoil*' | sort -r | head -n1 || true)"
if [[ -z "${OVMF_CODE}" || -z "${OVMF_VARS}" ]]; then
  echo "ERROR: Could not find non-Secure-Boot OVMF firmware under /usr/share/OVMF" >&2
  exit 1
fi
cp "${OVMF_VARS}" "${WORKDIR}/OVMF_VARS_BASE.fd"

echo "=== Downloading & SHA-256 verifying published SDK release ${SDK_TAG} ==="
SDK_REL_BASE="https://github.com/mkduncan/PeripheralLink/releases/download/${SDK_TAG}"
SDK_ZIP_NAME="peripherallink-${SDK_TAG}-windows-x64.zip"
SDK_DIR="${WORKDIR}/sdk_win"
mkdir -p "${SDK_DIR}"
curl -fsSL --retry 3 --retry-delay 2 -o "${SDK_DIR}/SHA256SUMS.txt" "${SDK_REL_BASE}/SHA256SUMS.txt"
curl -fsSL --retry 3 --retry-delay 2 -o "${SDK_DIR}/${SDK_ZIP_NAME}" "${SDK_REL_BASE}/${SDK_ZIP_NAME}"
(cd "${SDK_DIR}" && grep " ${SDK_ZIP_NAME}$" SHA256SUMS.txt | sha256sum -c -)
unzip -q "${SDK_DIR}/${SDK_ZIP_NAME}" "bin/pl-cli.exe" -d "${SDK_DIR}/unpacked"
test -f "${SDK_DIR}/unpacked/bin/pl-cli.exe"
rm -f "${SDK_DIR}/${SDK_ZIP_NAME}"
echo "Verified & unpacked ${SDK_ZIP_NAME} bin/pl-cli.exe"

echo "=== Downloading and pinning Microsoft PKI Root CAs ==="
ROOTS_DIR="${WORKDIR}/ms-roots"
mkdir -p "${ROOTS_DIR}"
MS_ROOTS_PEM="${WORKDIR}/ms-roots.pem"
TSA_ROOTS_PEM="${WORKDIR}/tsa-roots.pem"
: > "${MS_ROOTS_PEM}"

fetch_and_pin_root() {
  local name="$1"
  local url="$2"
  local expected_sha="$3"
  local crt_path="${ROOTS_DIR}/${name}.crt"
  local pem_path="${ROOTS_DIR}/${name}.pem"
  curl -fsSL --retry 3 --retry-delay 2 -o "${crt_path}" "${url}"
  local actual_sha
  actual_sha="$(sha256sum "${crt_path}" | awk '{print $1}')"
  if [[ "${actual_sha}" != "${expected_sha}" ]]; then
    echo "ERROR: Root CA SHA-256 mismatch for ${name}: got ${actual_sha}, expected ${expected_sha}" >&2
    exit 1
  fi
  openssl x509 -inform DER -in "${crt_path}" -out "${pem_path}"
  cat "${pem_path}" >> "${MS_ROOTS_PEM}"
  echo "Verified Root CA ${name}: sha256=${actual_sha}"
}

fetch_and_pin_root "ms_root_2010" \
  "https://www.microsoft.com/pki/certs/MicRooCerAut_2010-06-23.crt" \
  "df545bf919a2439c36983b54cdfc903dfa4f37d3996d8d84b4c31eec6f3c163e"
fetch_and_pin_root "ms_root_2011" \
  "https://www.microsoft.com/pki/certs/MicRooCerAut2011_2011_03_22.crt" \
  "847df6a78497943f27fc72eb93f9a637320a02b561d0a91b09e87a7807ed7c61"
fetch_and_pin_root "ms_root_2017" \
  "https://www.microsoft.com/pkiops/certs/Microsoft%20RSA%20Root%20Certificate%20Authority%202017.crt" \
  "c741f70f4b2a8d88bf2e71c14122ef53ef10eba0cfa5e64cfa20f418853073e0"
fetch_and_pin_root "ms_ts_2014" \
  "https://www.microsoft.com/pkiops/certs/Microsoft%20Time%20Stamp%20Root%20Certificate%20Authority%202014.crt" \
  "65af95f4be86847344634282f941b2e605063ef0c8542f014ca088d182109e4f"

cp "${MS_ROOTS_PEM}" "${TSA_ROOTS_PEM}"
cat /etc/ssl/certs/ca-certificates.crt >> "${TSA_ROOTS_PEM}"

WIN_ISO_URL="https://go.microsoft.com/fwlink/?linkid=2293312&clcid=0x409&culture=en-us&country=us"
WIN_ISO="${WORKDIR}/win2025.iso"

echo "=== Downloading official Windows Server 2025 Evaluation ISO ==="
curl -fsSL --connect-timeout 30 --speed-limit 100000 --speed-time 30 --retry 4 --retry-delay 5 -o "${WIN_ISO}" "${WIN_ISO_URL}"
WIN_ISO_BYTES="$(stat -c%s "${WIN_ISO}")"
WIN_ISO_SHA256="$(sha256sum "${WIN_ISO}" | awk '{print $1}')"
echo "Downloaded win2025.iso size=${WIN_ISO_BYTES} bytes sha256=${WIN_ISO_SHA256}"
if [[ "${WIN_ISO_BYTES}" -lt 1000000000 ]]; then
  echo "ERROR: win2025.iso unexpectedly small (${WIN_ISO_BYTES} bytes); aborting" >&2
  exit 1
fi
if ! isoinfo -d -i "${WIN_ISO}" >/dev/null 2>&1 && ! 7z l "${WIN_ISO}" >/dev/null 2>&1; then
  echo "ERROR: win2025.iso is not a valid ISO image" >&2
  exit 1
fi

echo "=== Verifying Microsoft Authenticode signatures inside win2025.iso ==="
ISO_EXTRACT="${WORKDIR}/iso_verify"
mkdir -p "${ISO_EXTRACT}"
ISO_VERIFY_LOG="${RESULTS_DIR}/iso-verify.txt"
{
  echo "win2025_iso_url=${WIN_ISO_URL}"
  echo "win2025_iso_bytes=${WIN_ISO_BYTES}"
  echo "win2025_iso_sha256=${WIN_ISO_SHA256}"
} > "${ISO_VERIFY_LOG}"

verify_iso_member() {
  local target_rel="$1"
  local label="$2"
  local actual_member
  actual_member="$(python3 - "${WIN_ISO}" "${target_rel}" <<'PY'
import subprocess, sys
iso_path, want = sys.argv[1], sys.argv[2].lower()
out = subprocess.check_output(["7z", "l", "-ba", "-slt", iso_path], text=True, errors="replace")
for line in out.splitlines():
    if line.startswith("Path = "):
        p = line[7:].strip().replace("\\", "/")
        if p.lower() == want:
            print(p)
            sys.exit(0)
sys.exit(1)
PY
)"
  if [[ -z "${actual_member}" ]]; then
    echo "ERROR: Could not find ${target_rel} inside win2025.iso" >&2
    exit 1
  fi
  local dst_dir="${ISO_EXTRACT}/${label}"
  mkdir -p "${dst_dir}"
  7z e -y "-o${dst_dir}" "${WIN_ISO}" "${actual_member}" >/dev/null
  local bin_file="${dst_dir}/$(basename "${actual_member}")"
  if [[ ! -f "${bin_file}" ]]; then
    echo "ERROR: Failed to extract ${actual_member}" >&2
    exit 1
  fi
  local member_sha
  member_sha="$(sha256sum "${bin_file}" | awk '{print $1}')"
  local ossl_out ossl_rc verification_mode
  verification_mode="wall-clock"
  ossl_rc=0
  ossl_out="$(osslsigncode verify -CAfile "${MS_ROOTS_PEM}" -TSA-CAfile "${TSA_ROOTS_PEM}" -in "${bin_file}" 2>&1)" || ossl_rc=$?
  if [[ "${ossl_rc}" -ne 0 ]]; then
    if grep -q "Error: certificate has expired" <<<"${ossl_out}" && grep -q "Timestamp time:" <<<"${ossl_out}" && grep -Eq "O=Microsoft Corporation/CN=Microsoft (Windows|Corporation)" <<<"${ossl_out}"; then
      local ts_info ts_epoch ts_iso
      ts_info="$(OSSL_OUT="${ossl_out}" python3 - "${actual_member}" <<'PY'
import datetime, os, re, sys
member = sys.argv[1]
txt = os.environ["OSSL_OUT"]
m = re.search(r'^\s*Timestamp time:\s*(.+)$', txt, re.MULTILINE)
if not m:
    sys.stderr.write(f"ERROR: Could not parse Timestamp time for {member}\n")
    sys.exit(1)
raw_ts = " ".join(m.group(1).strip().split())
dt = datetime.datetime.strptime(raw_ts, "%b %d %H:%M:%S %Y GMT").replace(tzinfo=datetime.timezone.utc)
lo = datetime.datetime(2024, 1, 1, 0, 0, 0, tzinfo=datetime.timezone.utc)
hi = datetime.datetime(2026, 10, 19, 18, 51, 42, tzinfo=datetime.timezone.utc)
if not (lo <= dt <= hi):
    sys.stderr.write(f"ERROR: Parsed Timestamp time {dt.isoformat()} outside allowed window for {member}\n")
    sys.exit(1)
print(f"{int(dt.timestamp())}|{dt.isoformat()}")
PY
)" || {
        echo "ERROR: Timestamp extraction/window check failed for ${actual_member}:" >&2
        echo "${ossl_out}" >&2
        exit 1
      }
      ts_epoch="${ts_info%%|*}"
      ts_iso="${ts_info#*|}"
      verification_mode="countersigned-timestamp (${ts_iso} / epoch ${ts_epoch})"
      ossl_rc=0
      ossl_out="$(osslsigncode verify -CAfile "${MS_ROOTS_PEM}" -TSA-CAfile "${TSA_ROOTS_PEM}" -time "${ts_epoch}" -in "${bin_file}" 2>&1)" || ossl_rc=$?
    fi
  fi
  if [[ "${ossl_rc}" -ne 0 ]]; then
    echo "ERROR: osslsigncode verify failed for ${actual_member} (${verification_mode}):" >&2
    echo "${ossl_out}" >&2
    exit 1
  fi
  OSSL_OUT="${ossl_out}" python3 - "${actual_member}" <<'PY' || { echo "${ossl_out}" >&2; exit 1; }
import os, re, sys
member = sys.argv[1]
txt = os.environ["OSSL_OUT"]
if "Signature verification: ok" not in txt:
    sys.stderr.write(f"ERROR: Signature verification not ok for {member}\n")
    sys.exit(1)
if ("O=Microsoft Corporation/CN=Microsoft Windows" not in txt and "O=Microsoft Corporation/CN=Microsoft Corporation" not in txt) or "Microsoft Root Certificate Authority" not in txt:
    sys.stderr.write(f"ERROR: Signer/root chain mismatch for {member}\n")
    sys.exit(1)
cur = re.findall(r'Current message digest\s*:\s*([0-9A-Fa-f]+)', txt)
calc = re.findall(r'Calculated message digest\s*:\s*([0-9A-Fa-f]+)', txt)
if not cur or not calc or len(cur) != len(calc) or any(a.upper() != b.upper() for a, b in zip(cur, calc)):
    sys.stderr.write(f"ERROR: Digest mismatch in osslsigncode output for {member}\n")
    sys.exit(1)
PY
  {
    echo "=== ${actual_member} (sha256=${member_sha}, mode=${verification_mode}) ==="
    echo "${ossl_out}"
  } >> "${ISO_VERIFY_LOG}"
  echo "Verified Microsoft Authenticode signature on ${actual_member} (sha256=${member_sha}, mode=${verification_mode})"
}

verify_iso_member "efi/boot/bootx64.efi" "bootx64"
verify_iso_member "setup.exe" "setup"
rm -rf "${ISO_EXTRACT}"

OEM_DIR="${WORKDIR}/oemdrv"
mkdir -p "${OEM_DIR}"
cp "${SCRIPT_DIR}/firstlogon.ps1" "${OEM_DIR}/firstlogon.ps1"
ADMIN_PW="$(python3 -c 'import secrets, string; a = string.ascii_letters + string.digits; print("Pl!" + "".join(secrets.choice(a) for _ in range(18)) + "9#")')"
export ADMIN_PW
python3 - "${SCRIPT_DIR}/autounattend.xml.in" "${OEM_DIR}/autounattend.xml" <<'PY'
import os, sys
txt = open(sys.argv[1], encoding="utf-8").read().replace("__ADMIN_PASSWORD__", os.environ["ADMIN_PW"])
open(sys.argv[2], "w", encoding="utf-8", newline="\n").write(txt)
PY
unset ADMIN_PW
genisoimage -quiet -iso-level 3 -J -joliet-long -r -V "OEMDRV" -o "${WORKDIR}/oemdrv.iso" "${OEM_DIR}"
rm -rf "${OEM_DIR}"

BASE_DISK="${WORKDIR}/base.qcow2"
qemu-img create -f qcow2 "${BASE_DISK}" 30G >/dev/null

make_plio_img() {
  local img_path="$1"
  local role="$2"
  truncate -s 256M "${img_path}"
  printf 'label: dos\n2048,,c\n' | sfdisk --quiet "${img_path}"
  mkfs.vfat -F 32 -n "PLIO" --offset=2048 "${img_path}" >/dev/null
  local part="${img_path}@@1M"
  mmd -i "${part}" ::/drivers ::/drivers/pl_vnet ::/tools ::/sdk ::/scripts ::/results
  mcopy -i "${part}" "${STAGE_DIR}/drivers/pl_vnet"/* ::/drivers/pl_vnet/
  mcopy -i "${part}" "${STAGE_DIR}/tools/hosted_driver_load.exe" ::/tools/
  mcopy -i "${part}" "${SDK_DIR}/unpacked/bin/pl-cli.exe" ::/sdk/
  mcopy -i "${part}" "${SCRIPT_DIR}/guest_two_udp_bootstrap.ps1" ::/scripts/guest_bootstrap.ps1
  mcopy -i "${part}" "${SCRIPT_DIR}/firstlogon.ps1" ::/scripts/firstlogon.ps1
  local tmp_role
  tmp_role="$(mktemp)"
  printf '%s\n' "${role}" > "${tmp_role}"
  mcopy -i "${part}" "${tmp_role}" ::/scripts/role.txt
  rm -f "${tmp_role}"
  local tmp_meta
  tmp_meta="$(mktemp)"
  python3 - "${tmp_meta}" "${PL_RUN_ID}" "${PL_LAB_COMMIT}" "${PL_SDK_COMMIT}" "${SDK_TAG}" "${role}" "${MEASURE_MODE}" "${PACE_US}" "${MAX_TRIALS}" "${STOP_ON_FAILURES}" "${RING_SLOTS_LABEL}" <<'PY'
import json, sys
out_p, rid, lsha, ssha, stag, role, mmode, pace_us, max_trials, stop_on_fail, ring_lbl = sys.argv[1:12]
json.dump({
    "run_id": rid,
    "lab_commit": lsha,
    "sdk_commit": ssha,
    "sdk_tag": stag,
    "role": role,
    "mode": {"1": "measure_queue", "2": "two_way_repeat"}.get(mmode, "standard"),
    "pace_us": int(pace_us),
    "max_trials": int(max_trials),
    "stop_on_failures": int(stop_on_fail),
    "ring_slots": int(ring_lbl),
    "clean_port": 19501 if role == "A" else 19502,
    "loss_port": 19511 if role == "A" else 19512,
    "bidi_port": 19521 if role == "A" else 19522,
}, open(out_p, "w", encoding="utf-8", newline="\n"), indent=2)
PY
  mcopy -i "${part}" "${tmp_meta}" ::/scripts/run_meta.json
  rm -f "${tmp_meta}"
}

BASE_IO="${WORKDIR}/io_base.img"
make_plio_img "${BASE_IO}" "BASE"

echo "=== Phase 1: Single Server 2025 Eval install + base prep ==="
QMP_BASE_SOCK="${WORKDIR}/qmp-base.sock"
timeout 1200 qemu-system-x86_64 \
  -machine q35,accel=kvm \
  -cpu host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_time \
  -smp 4 -m 8192 \
  -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}" \
  -drive "if=pflash,format=raw,file=${WORKDIR}/OVMF_VARS_BASE.fd" \
  -drive "file=${BASE_DISK},format=qcow2,if=none,id=hd0,discard=unmap" \
  -device ide-hd,drive=hd0,bus=ide.0,bootindex=1 \
  -drive "file=${BASE_IO},format=raw,if=none,id=hd1" \
  -device ide-hd,drive=hd1,bus=ide.1 \
  -drive "file=${WIN_ISO},media=cdrom,if=none,id=cd0,readonly=on" \
  -device ide-cd,drive=cd0,bus=ide.2,bootindex=2 \
  -drive "file=${WORKDIR}/oemdrv.iso,media=cdrom,if=none,id=cd1,readonly=on" \
  -device ide-cd,drive=cd1,bus=ide.3 \
  -nic none \
  -qmp "unix:${QMP_BASE_SOCK},server,nowait" \
  -serial "file:${RESULTS_DIR}/base-serial.log" \
  -display none -vga std -device qemu-xhci -device usb-kbd &
QEMU_BASE_PID=$!

# Tap Enter/Space during early DVD "Press any key to boot from CD or DVD..." window
sleep 3
for k in 1 2 3 4 5 6 7 8 9 10 11 12; do
  if ! kill -0 "${QEMU_BASE_PID}" 2>/dev/null; then break; fi
  python3 - "${QMP_BASE_SOCK}" <<'PY' || true
import os, socket, sys
sock = sys.argv[1]
if not os.path.exists(sock):
    sys.exit(0)
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(2.0)
s.connect(sock)
with s:
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    f.write(b'{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"ret"}]}}\n')
    f.readline()
PY
  sleep 2
done

wait "${QEMU_BASE_PID}"
QEMU_BASE_PID=""
mkdir -p "${RESULTS_DIR}/base"
mcopy -s -i "${BASE_IO}@@1M" ::/results/* "${RESULTS_DIR}/base/" 2>/dev/null || true
if ! grep -q "PL_TWO_GUEST_BASE_PREP_DONE" "${RESULTS_DIR}/base-serial.log" 2>/dev/null; then
  echo "ERROR: Base prep did not emit PL_TWO_GUEST_BASE_PREP_DONE" >&2
  tail -n 60 "${RESULTS_DIR}/base-serial.log" >&2 || true
  exit 1
fi

# Free ~6 GB disk before launching concurrent overlays
rm -f "${WIN_ISO}" "${WORKDIR}/oemdrv.iso" "${BASE_IO}"
df -h

echo "=== Phase 2: Booting Guest A & Guest B concurrently over host L2 bridge ==="
qemu-img create -f qcow2 -b "${BASE_DISK}" -F qcow2 "${WORKDIR}/guestA.qcow2" >/dev/null
qemu-img create -f qcow2 -b "${BASE_DISK}" -F qcow2 "${WORKDIR}/guestB.qcow2" >/dev/null
cp "${WORKDIR}/OVMF_VARS_BASE.fd" "${WORKDIR}/OVMF_VARS_A.fd"
cp "${WORKDIR}/OVMF_VARS_BASE.fd" "${WORKDIR}/OVMF_VARS_B.fd"

IO_A="${WORKDIR}/io_A.img"
IO_B="${WORKDIR}/io_B.img"
make_plio_img "${IO_A}" "A"
make_plio_img "${IO_B}" "B"

wait_listen_ports() {
  local ports=("$@")
  local i p missing
  for i in $(seq 1 50); do
    missing=0
    local snap
    snap="$(ss -ltn 2>/dev/null || true)"
    for p in "${ports[@]}"; do
      if ! printf '%s\n' "${snap}" | grep -qE "[:.]${p}[[:space:]]"; then
        missing=1
        break
      fi
    done
    if [[ "${missing}" -eq 0 ]]; then
      echo "L2 bridge ports listening: ${ports[*]}"
      return 0
    fi
    sleep 0.2
  done
  echo "ERROR: Timed out waiting for L2 bridge TCP ports: ${ports[*]}" >&2
  exit 1
}

if [[ "${MEASURE_MODE}" == "1" ]]; then
  echo "=== MEASURE_MODE=1 ring_slots=${RING_SLOTS_LABEL} pace_us=${PACE_US} max_trials=${MAX_TRIALS} stop_on_failures=${STOP_ON_FAILURES} ==="
  mkdir -p "${RESULTS_DIR}/bridge-trials"
  python3 "${SCRIPT_DIR}/vnet_l2_bridge.py" \
    --tcp-port-a 19501 --tcp-port-b 19502 \
    --loss-pct 0 --udp-port 19101 \
    --sessions 1 --measure-trials \
    --session-log-dir "${RESULTS_DIR}/bridge-trials" \
    --drop-log "${RESULTS_DIR}/bridge-sessions.json" \
    >"${RESULTS_DIR}/bridge-sessions.log" 2>&1 &
  BRIDGE_CLEAN_PID=$!
  wait_listen_ports 19501 19502
  NETDEV_A="user,id=net0,restrict=on,guestfwd=tcp:10.0.2.100:19501-tcp:127.0.0.1:19501"
  NETDEV_B="user,id=net0,restrict=on,guestfwd=tcp:10.0.2.100:19502-tcp:127.0.0.1:19502"
  PHASE2_TIMEOUT=3600
elif [[ "${TWO_WAY_PASSES}" -gt 0 ]]; then
  echo "=== The two-way test alone, ${TWO_WAY_PASSES} passes, pace_us=${PACE_US} ==="
  NETDEV_A="user,id=net0,restrict=on"
  NETDEV_B="user,id=net0,restrict=on"
  for n in $(seq 1 "${TWO_WAY_PASSES}"); do
    port_a=$((19521 + 10 * (n - 1)))
    port_b=$((port_a + 1))
    python3 "${SCRIPT_DIR}/vnet_l2_bridge.py" \
      --tcp-port-a "${port_a}" --tcp-port-b "${port_b}" \
      --loss-pct 0 --udp-port 19101 --udp-port-ba 19201 \
      --reorder-pairs-ab "${BIDI_PAIRS_AB}" \
      --reorder-pairs-ba "${BIDI_PAIRS_BA}" \
      --drop-log "${RESULTS_DIR}/bridge-two_way_${n}.json" \
      >"${RESULTS_DIR}/bridge-two_way_${n}.log" 2>&1 &
    BRIDGE_REPEAT_PIDS+=("$!")
    wait_listen_ports "${port_a}" "${port_b}"
    NETDEV_A+=",guestfwd=tcp:10.0.2.100:${port_a}-tcp:127.0.0.1:${port_a}"
    NETDEV_B+=",guestfwd=tcp:10.0.2.100:${port_b}-tcp:127.0.0.1:${port_b}"
  done
  PHASE2_TIMEOUT=3600
else
  python3 "${SCRIPT_DIR}/vnet_l2_bridge.py" --tcp-port-a 19501 --tcp-port-b 19502 --loss-pct 0 --udp-port 19101 --drop-log "${RESULTS_DIR}/bridge-clean.json" >"${RESULTS_DIR}/bridge-clean.log" 2>&1 &
  BRIDGE_CLEAN_PID=$!
  python3 "${SCRIPT_DIR}/vnet_l2_bridge.py" --tcp-port-a 19511 --tcp-port-b 19512 --loss-pct 5 --udp-port 19101 --drop-log "${RESULTS_DIR}/bridge-loss5.json" >"${RESULTS_DIR}/bridge-loss5.log" 2>&1 &
  BRIDGE_LOSS_PID=$!
  python3 "${SCRIPT_DIR}/vnet_l2_bridge.py" \
    --tcp-port-a 19521 --tcp-port-b 19522 \
    --loss-pct 0 --udp-port 19101 --udp-port-ba 19201 \
    --reorder-pairs-ab "${BIDI_PAIRS_AB}" \
    --reorder-pairs-ba "${BIDI_PAIRS_BA}" \
    --drop-log "${RESULTS_DIR}/bridge-bidi-reorder.json" \
    >"${RESULTS_DIR}/bridge-bidi-reorder.log" 2>&1 &
  BRIDGE_BIDI_PID=$!
  wait_listen_ports 19501 19502 19511 19512 19521 19522
  NETDEV_A="user,id=net0,restrict=on,guestfwd=tcp:10.0.2.100:19501-tcp:127.0.0.1:19501,guestfwd=tcp:10.0.2.100:19511-tcp:127.0.0.1:19511,guestfwd=tcp:10.0.2.100:19521-tcp:127.0.0.1:19521"
  NETDEV_B="user,id=net0,restrict=on,guestfwd=tcp:10.0.2.100:19502-tcp:127.0.0.1:19502,guestfwd=tcp:10.0.2.100:19512-tcp:127.0.0.1:19512,guestfwd=tcp:10.0.2.100:19522-tcp:127.0.0.1:19522"
  PHASE2_TIMEOUT=1200
fi

timeout "${PHASE2_TIMEOUT}" qemu-system-x86_64 \
  -machine q35,accel=kvm \
  -cpu host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_time \
  -smp 2 -m 5120 \
  -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}" \
  -drive "if=pflash,format=raw,file=${WORKDIR}/OVMF_VARS_A.fd" \
  -drive "file=${WORKDIR}/guestA.qcow2,format=qcow2,if=none,id=hd0" \
  -device ide-hd,drive=hd0,bus=ide.0,bootindex=1 \
  -drive "file=${IO_A},format=raw,if=none,id=hd1" \
  -device ide-hd,drive=hd1,bus=ide.1 \
  -netdev "${NETDEV_A}" \
  -device e1000e,netdev=net0 \
  -serial "file:${RESULTS_DIR}/guestA-serial.log" \
  -display none -vga std -device qemu-xhci -device usb-kbd &
QEMU_A_PID=$!

timeout "${PHASE2_TIMEOUT}" qemu-system-x86_64 \
  -machine q35,accel=kvm \
  -cpu host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_time \
  -smp 2 -m 5120 \
  -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}" \
  -drive "if=pflash,format=raw,file=${WORKDIR}/OVMF_VARS_B.fd" \
  -drive "file=${WORKDIR}/guestB.qcow2,format=qcow2,if=none,id=hd0" \
  -device ide-hd,drive=hd0,bus=ide.0,bootindex=1 \
  -drive "file=${IO_B},format=raw,if=none,id=hd1" \
  -device ide-hd,drive=hd1,bus=ide.1 \
  -netdev "${NETDEV_B}" \
  -device e1000e,netdev=net0 \
  -serial "file:${RESULTS_DIR}/guestB-serial.log" \
  -display none -vga std -device qemu-xhci -device usb-kbd &
QEMU_B_PID=$!

RC_A=0; RC_B=0
wait "${QEMU_A_PID}" || RC_A=$?
QEMU_A_PID=""
wait "${QEMU_B_PID}" || RC_B=$?
QEMU_B_PID=""
sleep 2
for bpid in "${BRIDGE_CLEAN_PID}" "${BRIDGE_LOSS_PID}" "${BRIDGE_BIDI_PID}" "${BRIDGE_REPEAT_PIDS[@]}"; do
  if [[ -n "${bpid}" ]]; then
    kill "${bpid}" 2>/dev/null || true
    wait "${bpid}" 2>/dev/null || true
  fi
done
BRIDGE_CLEAN_PID=""
BRIDGE_LOSS_PID=""
BRIDGE_BIDI_PID=""

mkdir -p "${RESULTS_DIR}/guestA" "${RESULTS_DIR}/guestB"
mcopy -s -i "${IO_A}@@1M" ::/results/* "${RESULTS_DIR}/guestA/" 2>/dev/null || true
mcopy -s -i "${IO_B}@@1M" ::/results/* "${RESULTS_DIR}/guestB/" 2>/dev/null || true
bash "${SCRIPT_DIR}/sanitize_results_for_upload.sh" "${RESULTS_DIR}"

if [[ "${RC_A}" -ne 0 || "${RC_B}" -ne 0 ]]; then
  echo "ERROR: Guest exit codes A=${RC_A} B=${RC_B}" >&2
  exit 1
fi

if [[ "${TWO_WAY_PASSES}" -gt 0 ]]; then
  python3 "${SCRIPT_DIR}/two_way_repeat_report.py" "${RESULTS_DIR}" "${TWO_WAY_PASSES}"
elif [[ "${MEASURE_MODE}" == "1" ]]; then
  python3 - "${RESULTS_DIR}" "${RING_SLOTS_LABEL}" "${PACE_US}" "${PL_RUN_ID}" "${PL_LAB_COMMIT}" "${PL_SDK_COMMIT}" <<'PY'
import json, sys
from pathlib import Path

rd = Path(sys.argv[1])
ring_slots = int(sys.argv[2])
pace_us = int(sys.argv[3])
run_id, lab_sha, sdk_sha = sys.argv[4:7]

ga = json.loads((rd / "guestA" / "summary.json").read_text(encoding="utf-8-sig"))
gb = json.loads((rd / "guestB" / "summary.json").read_text(encoding="utf-8-sig"))
assert ga["status"] == "pass" and gb["status"] == "pass", (ga, gb)
assert ga["verifier_active"] is True and gb["verifier_active"] is True, (ga, gb)
assert ga["verifier_summary_nonzero"] is True and gb["verifier_summary_nonzero"] is True, (ga, gb)
assert ga["minidump_count"] == 0 and gb["minidump_count"] == 0, (ga, gb)

ta_list = ga.get("trials") or []
tb_list = gb.get("trials") or []
assert len(ta_list) > 0 and len(tb_list) > 0, "Zero trials completed"
n = min(len(ta_list), len(tb_list))

print(f"=== QUEUE MEASUREMENT SUMMARY ring_slots={ring_slots} pace_us={pace_us} run={run_id} lab={lab_sha} sdk={sdk_sha} trials={n} ===")
print(f"Guest A verifier: flags={ga['verifier_flags_hex']} load={ga['verifier_load_count']} counters={json.dumps(ga.get('verifier_counters', {}), sort_keys=True)}")
print(f"Guest B verifier: flags={gb['verifier_flags_hex']} load={gb['verifier_load_count']} counters={json.dumps(gb.get('verifier_counters', {}), sort_keys=True)}")

records = []
passed_cnt = 0
failed_cnt = 0
for idx in range(n):
    ta = ta_list[idx]
    tb = tb_list[idx]
    tnum = int(tb["trial"])
    br_path = rd / "bridge-trials" / f"trial-{tnum:03d}.json"
    br = json.loads(br_path.read_text(encoding="utf-8")) if br_path.is_file() else {}
    ok = (
        int(ta.get("tx_exit_code", 1)) == 0
        and int(tb.get("rx_exit_code", 1)) == 0
        and int(tb.get("trial_exit_code", 1)) == 0
        and int(ta.get("sent_count", 0)) == 1000
        and int(tb.get("received_count", 0)) == 1000
        and ta.get("sha256") == tb.get("sha256")
        and ta.get("framed_sha256") == tb.get("framed_sha256")
        and not (tb.get("missing_seqs") or [])
        and bool(ta.get("arp_dynamic"))
        and bool(tb.get("arp_dynamic"))
        and int(br.get("arp_requests", 0)) >= 1
        and int(br.get("arp_replies", 0)) >= 1
    )
    if ok:
        passed_cnt += 1
    else:
        failed_cnt += 1
    rec = {
        "trial": tnum,
        "exit_code": 0 if ok else 1,
        "tx_exit_code": ta.get("tx_exit_code"),
        "rx_exit_code": tb.get("rx_exit_code"),
        "sent_count": ta.get("sent_count"),
        "received_count": tb.get("received_count"),
        "missing_count": len(tb.get("missing_seqs") or []),
        "missing_seqs": tb.get("missing_seqs") or [],
        "bridge_seen_a_to_b": br.get("data_udp_seen_a_to_b"),
        "bridge_missing_a_to_b": br.get("data_udp_missing_at_bridge") or [],
        "arp_requests": br.get("arp_requests"),
        "arp_replies": br.get("arp_replies"),
        "arp_dynamic_a": ta.get("arp_dynamic"),
        "arp_dynamic_b": tb.get("arp_dynamic"),
        "sha256_a": ta.get("sha256"),
        "sha256_b": tb.get("sha256"),
        "framed_sha256_a": ta.get("framed_sha256"),
        "framed_sha256_b": tb.get("framed_sha256"),
    }
    records.append(rec)
    print(
        f"TRIAL {tnum:03d} exit={rec['exit_code']} sent={rec['sent_count']} recv={rec['received_count']} "
        f"missing={rec['missing_count']} br_seen={rec['bridge_seen_a_to_b']} "
        f"arp=({rec['arp_requests']},{rec['arp_replies']}) dyn=({rec['arp_dynamic_a']},{rec['arp_dynamic_b']}) "
        f"sha={str(rec['sha256_b'])[:12]} fsha={str(rec['framed_sha256_b'])[:12]}"
    )

out = {
    "run_id": run_id,
    "lab_commit": lab_sha,
    "sdk_commit": sdk_sha,
    "ring_slots": ring_slots,
    "pace_us": pace_us,
    "trials_completed": n,
    "passed": passed_cnt,
    "failed": failed_cnt,
    "guest_a_verifier": {
        "active": ga["verifier_active"],
        "flags_hex": ga["verifier_flags_hex"],
        "summary_nonzero": ga["verifier_summary_nonzero"],
        "load_count": ga["verifier_load_count"],
        "counters": ga.get("verifier_counters", {}),
    },
    "guest_b_verifier": {
        "active": gb["verifier_active"],
        "flags_hex": gb["verifier_flags_hex"],
        "summary_nonzero": gb["verifier_summary_nonzero"],
        "load_count": gb["verifier_load_count"],
        "counters": gb.get("verifier_counters", {}),
    },
    "minidump_count_a": ga["minidump_count"],
    "minidump_count_b": gb["minidump_count"],
    "trials": records,
}
(rd / "queue-measurement-summary.json").write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
print(f"VNET_QUEUE_MEASURE_DONE ring_slots={ring_slots} pace_us={pace_us} trials={n} passed={passed_cnt} failed={failed_cnt}")
PY
else
  python3 - "${RESULTS_DIR}" <<'PY'
import datetime, hashlib, json, struct, sys
from pathlib import Path

rd = Path(sys.argv[1])
ga = json.loads((rd / "guestA" / "summary.json").read_text(encoding="utf-8-sig"))
gb = json.loads((rd / "guestB" / "summary.json").read_text(encoding="utf-8-sig"))
bc = json.loads((rd / "bridge-clean.json").read_text(encoding="utf-8"))
bl = json.loads((rd / "bridge-loss5.json").read_text(encoding="utf-8"))
bb = json.loads((rd / "bridge-bidi-reorder.json").read_text(encoding="utf-8"))

def decode_seq(payload: bytes):
    n = len(payload)
    if n == 1 and payload == b"\x00": return 0
    if n == 2 and payload == b"\x01\x01": return 1
    if n == 3 and payload == b"\x02\x02\x02": return 2
    if n >= 4:
        magic, seq = struct.unpack_from(">HH", payload, 0)
        if magic == 0x504C and 3 <= seq < 1000:
            return seq
    return None

def find_inversions(seqs):
    out = []
    n = len(seqs)
    for i in range(n):
        si = seqs[i]
        for j in range(i + 1, n):
            sj = seqs[j]
            if si > sj:
                out.append([sj, si])
    out.sort()
    return out

def check_jsonl(path: Path):
    seqs = []
    by_seq = {}
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        if not line.strip(): continue
        row = json.loads(line)
        pay = bytes.fromhex(row["payload_hex"])
        sq = decode_seq(pay)
        assert sq is not None, f"bad seq in {path}"
        seqs.append(sq)
        by_seq[sq] = pay
    h = hashlib.sha256()
    for sq in sorted(by_seq):
        p = by_seq[sq]
        h.update(struct.pack(">I", len(p)))
        h.update(p)
    return len(seqs), h.hexdigest(), find_inversions(seqs)

def parse_iso(s: str) -> float:
    return datetime.datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()

assert ga["status"] == "pass" and gb["status"] == "pass", (ga, gb)
assert ga["clean"]["sent_count"] == 1000 and gb["clean"]["received_count"] == 1000, (ga["clean"], gb["clean"])
assert gb["clean"]["min_len"] == 1 and gb["clean"]["max_len"] == 1472, gb["clean"]
assert ga["clean"]["sha256"] == gb["clean"]["sha256"], (ga["clean"], gb["clean"])
assert ga["clean"]["framed_sha256"] == gb["clean"]["framed_sha256"], (ga["clean"], gb["clean"])
assert bc["arp_requests"] >= 1 and bc["arp_replies"] >= 1, bc
assert ga["clean"]["arp_dynamic"] is True and gb["clean"]["arp_dynamic"] is True, (ga["clean"], gb["clean"])

assert ga["loss5"]["sent_count"] == 1000, ga["loss5"]
assert gb["loss5"]["received_count"] == 950, gb["loss5"]
assert bl["dropped_count"] == 50, bl
assert sorted(gb["loss5"]["missing_seqs"]) == sorted(bl["dropped_seqs"]), (gb["loss5"]["missing_seqs"], bl["dropped_seqs"])

# Bidirectional concurrent reordering checks
ba = ga["bidi_reorder"]
brb = gb["bidi_reorder"]

def _wire_done_line(guest_dir: str) -> str:
    p = rd / guest_dir / "wire-bidi_reorder-stdout.txt"
    if not p.is_file():
        return "(missing)"
    for ln in p.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        if ln.startswith("VNET_WIRE_BRIDGE_DONE"):
            return ln.strip()
    return "(no VNET_WIRE_BRIDGE_DONE)"

print(
    "BIDI_DIAG bridge "
    f"missing_ab={bb.get('data_udp_missing_at_bridge')} "
    f"missing_ba={bb.get('data_udp_missing_at_bridge_b_to_a')} "
    f"gaps_ab={bb.get('gap_events_a_to_b')} "
    f"gaps_ba={bb.get('gap_events_b_to_a')} "
    f"max_ia_ms_ab={bb.get('max_interarrival_ms_a_to_b')} "
    f"max_ia_ms_ba={bb.get('max_interarrival_ms_b_to_a')} "
    f"arp=({bb.get('arp_requests')},{bb.get('arp_replies')}) "
    f"arp_events_count={len(bb.get('arp_events') or [])}"
)
print(f"BIDI_DIAG guestA_net_stats={json.dumps(ba.get('net_stats_delta'), sort_keys=True)}")
print(f"BIDI_DIAG guestB_net_stats={json.dumps(brb.get('net_stats_delta'), sort_keys=True)}")
print(f"BIDI_DIAG guestA_wire={_wire_done_line('guestA')}")
print(f"BIDI_DIAG guestB_wire={_wire_done_line('guestB')}")

assert ba["tx"]["sent_count"] == 1000 and brb["rx"]["received_count"] == 1000
assert brb["tx"]["sent_count"] == 1000 and ba["rx"]["received_count"] == 1000
assert brb["rx"]["min_len"] == 1 and brb["rx"]["max_len"] == 1472
assert ba["rx"]["min_len"] == 1 and ba["rx"]["max_len"] == 1472
assert brb["rx"]["sorted_framed_sha256"] == ba["tx"]["framed_sha256"]
assert ba["rx"]["sorted_framed_sha256"] == brb["tx"]["framed_sha256"]
assert brb["rx"]["arrival_framed_sha256"] != ba["tx"]["framed_sha256"]
assert ba["rx"]["arrival_framed_sha256"] != brb["tx"]["framed_sha256"]
assert ba["arp_dynamic"] is True and brb["arp_dynamic"] is True
assert bb["arp_requests"] >= 1 and bb["arp_replies"] >= 1, bb

# Verify send windows overlapped concurrently
a0, a1 = parse_iso(ba["tx"]["send_start_utc"]), parse_iso(ba["tx"]["send_end_utc"])
b0, b1 = parse_iso(brb["tx"]["send_start_utc"]), parse_iso(brb["tx"]["send_end_utc"])
assert max(a0, b0) < min(a1, b1), f"Bidirectional send windows did not overlap: A=[{a0},{a1}] B=[{b0},{b1}]"

# Reconcile host JSONL files directly against guest summaries and bridge swap logs
cnt_b, sfsha_b, inv_b = check_jsonl(rd / "guestB" / "recv-bidi_reorder.jsonl")
cnt_a, sfsha_a, inv_a = check_jsonl(rd / "guestA" / "recv-bidi_reorder.jsonl")
assert cnt_b == 1000 and sfsha_b == ba["tx"]["framed_sha256"]
assert cnt_a == 1000 and sfsha_a == brb["tx"]["framed_sha256"]
assert len(bb["swapped_pairs_a_to_b"]) == 20 and len(bb["swapped_pairs_b_to_a"]) == 20
assert inv_b == bb["swapped_pairs_a_to_b"], (inv_b, bb["swapped_pairs_a_to_b"])
assert inv_a == bb["swapped_pairs_b_to_a"], (inv_a, bb["swapped_pairs_b_to_a"])
assert brb["rx"]["observed_swapped_pairs"] == bb["swapped_pairs_a_to_b"]
assert ba["rx"]["observed_swapped_pairs"] == bb["swapped_pairs_b_to_a"]

assert ga["verifier_active"] is True and gb["verifier_active"] is True, (ga, gb)
assert ga["verifier_summary_nonzero"] is True and gb["verifier_summary_nonzero"] is True, (ga, gb)
assert ga["minidump_count"] == 0 and gb["minidump_count"] == 0, (ga, gb)

print(f"DIGESTS clean sha256={gb['clean']['sha256']} framed_sha256={gb['clean']['framed_sha256']}")
print(f"DIGESTS bidi_ab tx_framed={ba['tx']['framed_sha256']} rx_sorted_framed={sfsha_b} rx_arrival_framed={brb['rx']['arrival_framed_sha256']}")
print(f"DIGESTS bidi_ba tx_framed={brb['tx']['framed_sha256']} rx_sorted_framed={sfsha_a} rx_arrival_framed={ba['rx']['arrival_framed_sha256']}")
print(f"ARP clean=({bc['arp_requests']},{bc['arp_replies']}) loss5=({bl['arp_requests']},{bl['arp_replies']}) bidi=({bb['arp_requests']},{bb['arp_replies']})")
print(f"SWAPPED_AB {bb['swapped_pairs_a_to_b']}")
print(f"SWAPPED_BA {bb['swapped_pairs_b_to_a']}")
print(f"VERIFIER_A flags={ga['verifier_flags_hex']} load={ga['verifier_load_count']} counters={json.dumps(ga.get('verifier_counters', {}), sort_keys=True)}")
print(f"VERIFIER_B flags={gb['verifier_flags_hex']} load={gb['verifier_load_count']} counters={json.dumps(gb.get('verifier_counters', {}), sort_keys=True)}")
print("TWO_WINDOWS_GUEST_UDP_OK clean=1000/1000 loss5_gaps_eq_drop_log=50/50 bidi_reorder_ab=20/20 bidi_reorder_ba=20/20 arp_dynamic=true")
PY
fi
