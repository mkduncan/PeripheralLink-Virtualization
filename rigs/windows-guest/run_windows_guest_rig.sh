#!/usr/bin/env bash
set -euo pipefail

# Windows Server 2025 Evaluation KVM Guest Rig (Second Route - Persistent Driver Verifier)
# - Expects unsigned pl_vhid package + hosted_driver_load.exe (zero Microsoft binaries staged)
# - Downloads official Microsoft Root CAs + Windows Server 2025 Eval ISO inside job
# - Verifies Microsoft Root CA SHA-256 hashes & ISO Authenticode signatures (osslsigncode) before boot
# - Uses QEMU Q35 ICH9-AHCI with -nic none (air-gapped; in-box storage drivers, no external VirtIO ISO)
# - Enforces 45-minute job budget (1500s QEMU timeout), streams COM1 steps live, deletes all media on exit

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

STAGE_DIR="${1:-}"
RESULTS_DIR="${2:-${REPO_ROOT}/build/windows-guest-results}"
DRIVER_NAME="${3:-pl_vhid}"
FORCE_BUGCHECK="${4:-false}"
PL_RUN_ID="${PL_RUN_ID:-unset}"
PL_LAB_COMMIT="${PL_LAB_COMMIT:-unset}"
PL_SDK_COMMIT="${PL_SDK_COMMIT:-unset}"

case "${DRIVER_NAME}" in
  pl_vhid|pl_vnet|pl_vusb) DRV_EXT="sys" ;;
  pl_vserial) DRV_EXT="dll" ;;
  *)
    echo "ERROR: Unsupported guest driver '${DRIVER_NAME}' (expected pl_vhid, pl_vnet, pl_vusb, or pl_vserial)" >&2
    exit 2
    ;;
esac

if [[ -z "${STAGE_DIR}" || ! -f "${STAGE_DIR}/drivers/${DRIVER_NAME}/${DRIVER_NAME}.inf" || ! -f "${STAGE_DIR}/drivers/${DRIVER_NAME}/${DRIVER_NAME}.${DRV_EXT}" || ! -f "${STAGE_DIR}/drivers/${DRIVER_NAME}/${DRIVER_NAME}.cat" || ! -f "${STAGE_DIR}/tools/hosted_driver_load.exe" ]]; then
  echo "Usage: $0 <unsigned-stage-dir> [results-dir] [driver-name]" >&2
  echo "Expected <unsigned-stage-dir>/drivers/${DRIVER_NAME}/${DRIVER_NAME}.{inf,${DRV_EXT},cat} and tools/hosted_driver_load.exe" >&2
  exit 2
fi

if find "${STAGE_DIR}" -type f \( -iname 'signtool*' -o -iname '*.pfx' -o -iname '*.p12' -o -iname '*.cer' -o -iname '*.key' \) | grep -q .; then
  echo "ERROR: Forbidden Microsoft binary or certificate material found in ${STAGE_DIR}" >&2
  find "${STAGE_DIR}" -type f >&2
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

echo "=== Installing QEMU, OVMF, genisoimage, mtools, p7zip-full, osslsigncode, openssl ==="
sudo apt-get update -qq
sudo apt-get install -y -qq qemu-system-x86 qemu-utils ovmf genisoimage mtools p7zip-full dosfstools fdisk curl python3 osslsigncode openssl msitools

OVMF_CODE="$(find /usr/share/OVMF -maxdepth 2 -type f -name 'OVMF_CODE*.fd' ! -iname '*secboot*' ! -iname '*ms*' ! -iname '*snakeoil*' | sort -r | head -n1 || true)"
OVMF_VARS="$(find /usr/share/OVMF -maxdepth 2 -type f -name 'OVMF_VARS*.fd' ! -iname '*secboot*' ! -iname '*ms*' ! -iname '*snakeoil*' | sort -r | head -n1 || true)"
if [[ -z "${OVMF_CODE}" || -z "${OVMF_VARS}" ]]; then
  echo "ERROR: Could not find non-Secure-Boot OVMF firmware under /usr/share/OVMF" >&2
  ls -la /usr/share/OVMF >&2 || true
  exit 1
fi
echo "Using OVMF: CODE=${OVMF_CODE} VARS=${OVMF_VARS}"
cp "${OVMF_VARS}" "${WORKDIR}/OVMF_VARS.fd"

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
  head -c 512 "${WIN_ISO}" | tr -dc '[:print:]\n' || true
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

echo "=== Downloading & verifying Windows SDK 10.1.26100.1742 X64 Debugging Tools (cdb.exe) ==="
DBG_MSI_URL="https://download.microsoft.com/download/e/b/3/eb320eb1-b21e-4e6e-899e-d6aec552ecb0/KIT_BUNDLE_WINDOWSSDK_MEDIACREATION/Installers/X64%20Debuggers%20And%20Tools-x64_en-us.msi"
DBG_MSI_EXPECTED_BYTES=40529920
DBG_MSI_EXPECTED_SHA256="81210584ab6423560e15756f291f5b5c67dbad49e9b2f3453e6a6b6817bef67b"
DBG_MSI="${WORKDIR}/x64-debuggers.msi"
curl -fsSL --retry 4 --retry-delay 3 -o "${DBG_MSI}" "${DBG_MSI_URL}"
DBG_MSI_BYTES="$(stat -c%s "${DBG_MSI}")"
DBG_MSI_SHA256="$(sha256sum "${DBG_MSI}" | awk '{print $1}')"
echo "Downloaded x64-debuggers.msi bytes=${DBG_MSI_BYTES} sha256=${DBG_MSI_SHA256}"
test "${DBG_MSI_BYTES}" -eq "${DBG_MSI_EXPECTED_BYTES}" || { echo "ERROR: x64-debuggers.msi size mismatch" >&2; exit 1; }
test "${DBG_MSI_SHA256}" = "${DBG_MSI_EXPECTED_SHA256}" || { echo "ERROR: x64-debuggers.msi SHA-256 mismatch" >&2; exit 1; }
DBG_EXTRACT="${WORKDIR}/dbg_msi"
mkdir -p "${DBG_EXTRACT}"
msiextract -C "${DBG_EXTRACT}" "${DBG_MSI}" >/dev/null
rm -f "${DBG_MSI}"
CDB_PATH="$(find "${DBG_EXTRACT}" -type f -iname 'cdb.exe' | head -n1 || true)"
test -n "${CDB_PATH}" && test -f "${CDB_PATH}" || { echo "ERROR: cdb.exe not found after msiextract" >&2; exit 1; }
DBG_X64_DIR="$(dirname "${CDB_PATH}")"
echo "Extracted cdb.exe at ${CDB_PATH}"
verify_ms_pe() {
  local fpath="$1"
  local fsha ossl_out ossl_rc=0
  fsha="$(sha256sum "${fpath}" | awk '{print $1}')"
  ossl_out="$(osslsigncode verify -CAfile "${MS_ROOTS_PEM}" -TSA-CAfile "${TSA_ROOTS_PEM}" -in "${fpath}" 2>&1)" || ossl_rc=$?
  if [[ "${ossl_rc}" -ne 0 ]] && grep -q "Error: certificate has expired" <<<"${ossl_out}" && grep -q "Timestamp time:" <<<"${ossl_out}"; then
    local ts_epoch
    ts_epoch="$(OSSL_OUT="${ossl_out}" python3 - <<'PY'
import datetime, os, re, sys
m = re.search(r'^\s*Timestamp time:\s*(.+)$', os.environ["OSSL_OUT"], re.MULTILINE)
if not m: sys.exit(1)
dt = datetime.datetime.strptime(" ".join(m.group(1).strip().split()), "%b %d %H:%M:%S %Y GMT").replace(tzinfo=datetime.timezone.utc)
lo = datetime.datetime(2024, 1, 1, tzinfo=datetime.timezone.utc)
hi = datetime.datetime(2026, 12, 31, tzinfo=datetime.timezone.utc)
if not (lo <= dt <= hi): sys.exit(1)
print(int(dt.timestamp()))
PY
)"
    ossl_rc=0
    ossl_out="$(osslsigncode verify -CAfile "${MS_ROOTS_PEM}" -TSA-CAfile "${TSA_ROOTS_PEM}" -time "${ts_epoch}" -in "${fpath}" 2>&1)" || ossl_rc=$?
  fi
  if [[ "${ossl_rc}" -ne 0 ]] || ! grep -q "Signature verification: ok" <<<"${ossl_out}" || ! grep -Eq "O=Microsoft Corporation/CN=Microsoft (Windows|Corporation)" <<<"${ossl_out}"; then
    echo "ERROR: Authenticode verify failed for ${fpath}" >&2
    echo "${ossl_out}" >&2
    exit 1
  fi
  echo "Verified Microsoft Authenticode on $(basename "${fpath}") (sha256=${fsha})" | tee -a "${ISO_VERIFY_LOG}"
}
verify_ms_pe "${CDB_PATH}"
if [[ -f "${DBG_X64_DIR}/dbgeng.dll" ]]; then verify_ms_pe "${DBG_X64_DIR}/dbgeng.dll"; fi
if [[ -f "${DBG_X64_DIR}/dbghelp.dll" ]]; then verify_ms_pe "${DBG_X64_DIR}/dbghelp.dll"; fi

OEM_DIR="${WORKDIR}/oemdrv"
mkdir -p "${OEM_DIR}"
cp "${SCRIPT_DIR}/firstlogon.ps1" "${OEM_DIR}/firstlogon.ps1"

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

printf '%s\n' "${DRIVER_NAME}" > "${WORKDIR}/target_driver.txt"

python3 - "${WORKDIR}/run_meta.json" "${PL_RUN_ID}" "${PL_LAB_COMMIT}" "${PL_SDK_COMMIT}" "${FORCE_BUGCHECK}" <<'PY'
import json, sys
out_p, rid, lsha, ssha, fb = sys.argv[1:6]
with open(out_p, "w", encoding="utf-8", newline="\n") as f:
    json.dump({
        "run_id": rid,
        "lab_commit": lsha,
        "sdk_commit": ssha,
        "rig": "guest",
        "force_bugcheck": fb.lower() == "true",
    }, f, indent=2)
    f.write("\n")
PY

IO_IMG="${WORKDIR}/io.img"
truncate -s 512M "${IO_IMG}"
printf 'label: dos\n2048,,c\n' | sfdisk --quiet "${IO_IMG}"
mkfs.vfat -F 32 -n "PLIO" --offset=2048 "${IO_IMG}" >/dev/null
IO_PART="${IO_IMG}@@1M"
mmd -i "${IO_PART}" ::/drivers "::/drivers/${DRIVER_NAME}" ::/tools ::/tools/dbg ::/scripts ::/results
mcopy -i "${IO_PART}" "${STAGE_DIR}/drivers/${DRIVER_NAME}"/* "::/drivers/${DRIVER_NAME}/"
mcopy -i "${IO_PART}" "${STAGE_DIR}/tools/hosted_driver_load.exe" ::/tools/
for opt_tool in pl-cli.exe test_windows_winusb_v4.exe test_pl_vserial_modem_sdk.exe test_winusb_live_planted_v4.exe test_pl_vnet_udp_sdk.exe; do
  if [[ -f "${STAGE_DIR}/tools/${opt_tool}" ]]; then
    mcopy -i "${IO_PART}" "${STAGE_DIR}/tools/${opt_tool}" ::/tools/
    echo "Copied optional tool ${opt_tool} into PLIO"
  fi
done
if [[ "${DRIVER_NAME}" == "pl_vusb" && -f "${STAGE_DIR}/drivers/pl_other_winusb/pl_other_winusb.inf" ]]; then
  mmd -i "${IO_PART}" ::/drivers/pl_other_winusb
  mcopy -i "${IO_PART}" "${STAGE_DIR}/drivers/pl_other_winusb"/* ::/drivers/pl_other_winusb/
  echo "Copied pl_other_winusb test fixture INF/CAT into PLIO"
fi
mcopy -i "${IO_PART}" "${SCRIPT_DIR}/guest_bootstrap.ps1" ::/scripts/
mcopy -i "${IO_PART}" "${SCRIPT_DIR}/firstlogon.ps1" ::/scripts/
mcopy -i "${IO_PART}" "${WORKDIR}/target_driver.txt" ::/scripts/target_driver.txt
mcopy -i "${IO_PART}" "${WORKDIR}/run_meta.json" ::/scripts/run_meta.json
# Copy cdb.exe, runtime DLLs, and core debugger extensions (winext/winxp/winnt) into ephemeral PLIO (never uploaded)
for item in "${DBG_X64_DIR}"/cdb.exe "${DBG_X64_DIR}"/*.dll "${DBG_X64_DIR}"/winext "${DBG_X64_DIR}"/winxp "${DBG_X64_DIR}"/winnt "${DBG_X64_DIR}"/triage; do
  if [[ -e "${item}" ]]; then
    mcopy -s -i "${IO_PART}" "${item}" ::/tools/dbg/
  fi
done
rm -rf "${DBG_EXTRACT}"
mdir -i "${IO_PART}" ::
mdir -i "${IO_PART}" ::/tools/dbg | head -n 30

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

EXTRA_USB_ARGS=()
if [[ "${DRIVER_NAME}" == "pl_vusb" ]]; then
  EXTRA_USB_ARGS=(-device usb-tablet)
fi
echo "=== Booting Windows Server 2025 Evaluation Guest under KVM (Q35 AHCI, no NIC) ==="
qemu-system-x86_64 \
  -machine q35,accel=kvm \
  -cpu host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_time \
  -smp 4 \
  -m 8192 \
  -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}" \
  -drive "if=pflash,format=raw,file=${WORKDIR}/OVMF_VARS.fd" \
  -drive "file=${SYS_DISK},format=qcow2,if=none,id=hd0,discard=unmap" \
  -device ide-hd,drive=hd0,bus=ide.0,bootindex=1 \
  -drive "file=${IO_IMG},format=raw,if=none,id=hd1" \
  -device ide-hd,drive=hd1,bus=ide.1 \
  -drive "file=${WIN_ISO},media=cdrom,if=none,id=cd0,readonly=on" \
  -device ide-cd,drive=cd0,bus=ide.2,bootindex=2 \
  -drive "file=${OEM_ISO},media=cdrom,if=none,id=cd1,readonly=on" \
  -device ide-cd,drive=cd1,bus=ide.3 \
  -nic none \
  -serial "file:${SERIAL_LOG}" \
  -qmp "unix:${QMP_SOCK},server=on,wait=off" \
  -display none \
  -vga std \
  -device qemu-xhci \
  -device usb-kbd \
  "${EXTRA_USB_ARGS[@]}" \
  >"${RESULTS_DIR}/qemu-stdout.log" 2>"${RESULTS_DIR}/qemu-stderr.log" &
QEMU_PID=$!

sleep 2
if ! kill -0 "${QEMU_PID}" 2>/dev/null; then
  echo "ERROR: QEMU exited immediately" >&2
  cat "${RESULTS_DIR}/qemu-stderr.log" >&2 || true
  exit 1
fi

# Wait for OVMF to launch Boot0001 (UEFI DVD-ROM cdboot.efi) on serial, then send 4 'ret'
# keystrokes over ~2.4s to pass "Press any key to boot from CD or DVD..." (and Boot Manager
# ENTER=Choose if shown) while finishing >10s before WinPE setup.exe GUI opens.
python3 - "${QMP_SOCK}" "${SERIAL_LOG}" <<'PY' || true
import json, os, socket, sys, time
sock_path, serial_path = sys.argv[1], sys.argv[2]
deadline = time.monotonic() + 20.0
while time.monotonic() < deadline:
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(2.0)
        s.connect(sock_path)
        break
    except OSError:
        time.sleep(0.3)
else:
    sys.exit(0)

with s:
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()

    boot_deadline = time.monotonic() + 12.0
    saw_cdboot = False
    while time.monotonic() < boot_deadline:
        try:
            if os.path.exists(serial_path):
                data = open(serial_path, "rb").read()
                if b"starting Boot0001" in data or b"Boot0001" in data:
                    saw_cdboot = True
                    break
        except OSError:
            pass
        time.sleep(0.2)

    time.sleep(0.3)
    cmd = json.dumps({
        "execute": "send-key",
        "arguments": {"keys": [{"type": "qcode", "data": "ret"}], "hold-time": 50},
    }).encode("utf-8") + b"\n"
    for i in range(4):
        f.write(cmd)
        f.readline()
        if i < 3:
            time.sleep(0.7)
    print(f"Sent 4 QMP 'ret' keystrokes (saw_cdboot={saw_cdboot})", flush=True)
PY

send_qmp_cmd() {
  local cmd="$1"
  python3 - "${QMP_SOCK}" "${cmd}" <<'PY' || true
import json, socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5.0)
s.connect(sys.argv[1])
with s:
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    f.write((json.dumps({"execute": sys.argv[2]}) + "\n").encode("utf-8"))
    resp = f.readline().decode("utf-8", "replace").strip()
    print(f"Sent QMP {sys.argv[2]} -> {resp}", flush=True)
PY
}

TIMEOUT_SECS=1500
ELAPSED=0
TIMED_OUT=0
LAST_SER_BYTES=0
NMI_SENT=0
NMI_SENT_AT=0
NMI_SER_BYTES=0
NMI_RESET_SENT=0
echo "=== Waiting up to ${TIMEOUT_SECS}s for unattended install + reboots + Driver Verifier + shutdown (force_bugcheck=${FORCE_BUGCHECK}) ==="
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
  ser_bytes="$(stat -c%s "${SERIAL_LOG}" 2>/dev/null || echo 0)"
  if [[ "${ser_bytes}" -gt "${LAST_SER_BYTES}" ]]; then
    dd if="${SERIAL_LOG}" bs=1 skip="${LAST_SER_BYTES}" count="$((ser_bytes - LAST_SER_BYTES))" status=none || true
    LAST_SER_BYTES="${ser_bytes}"
  fi
  if [[ "${FORCE_BUGCHECK}" == "true" && "${NMI_SENT}" -eq 0 ]] && grep -q "PL_FORCE_BUGCHECK_ARMED" "${SERIAL_LOG}" 2>/dev/null; then
    echo "=== Detected PL_FORCE_BUGCHECK_ARMED; waiting 3s and injecting NMI via QMP ==="
    sleep 3
    send_qmp_cmd "inject-nmi"
    NMI_SENT=1
    NMI_SENT_AT="${ELAPSED}"
    NMI_SER_BYTES="$(stat -c%s "${SERIAL_LOG}" 2>/dev/null || echo 0)"
  elif [[ "${FORCE_BUGCHECK}" == "true" && "${NMI_SENT}" -eq 1 && $((ELAPSED - NMI_SENT_AT)) -ge 30 ]] && grep -q "PL_FORCE_BUGCHECK_WAITING" "${SERIAL_LOG}" 2>/dev/null; then
    echo "=== Guest still waiting after first NMI; retrying inject-nmi ==="
    send_qmp_cmd "inject-nmi"
    NMI_SENT=2
    NMI_SENT_AT="${ELAPSED}"
    NMI_SER_BYTES="$(stat -c%s "${SERIAL_LOG}" 2>/dev/null || echo 0)"
  elif [[ "${FORCE_BUGCHECK}" == "true" && "${NMI_SENT}" -ge 1 && "${NMI_RESET_SENT}" -eq 0 && $((ELAPSED - NMI_SENT_AT)) -ge 90 && "${ser_bytes}" -eq "${NMI_SER_BYTES}" ]]; then
    # Windows halts at 100% complete on 0x00000080 (NMI_HARDWARE_FAILURE) even with AutoReboot=1;
    # after 90s with no new serial output (dump flushed), issue QMP system_reset to boot Stage 3 analysis.
    echo "=== Guest halted 90s after NMI (no serial growth); capturing screen and sending QMP system_reset ==="
    capture_qmp_png "${RESULTS_DIR}/screen-pre-reset.png"
    send_qmp_cmd "system_reset"
    NMI_RESET_SENT=1
  fi
  if (( ELAPSED % 60 == 0 )); then
    qcow_mb="$(du -m "${SYS_DISK}" 2>/dev/null | cut -f1 || echo 0)"
    echo "  [rig] elapsed=${ELAPSED}s qcow2=${qcow_mb}MB serial=${ser_bytes}B"
  fi
  case "${ELAPSED}" in
    180|240|300|360|420|480|600)
      capture_qmp_png "${RESULTS_DIR}/screen-${ELAPSED}s.png"
      ;;
  esac
  if (( ELAPSED % 180 == 0 )); then
    capture_qmp_png "${RESULTS_DIR}/screen-latest.png"
  fi
done

wait "${QEMU_PID}" 2>/dev/null || true
QEMU_PID=""

ser_bytes="$(stat -c%s "${SERIAL_LOG}" 2>/dev/null || echo 0)"
if [[ "${ser_bytes}" -gt "${LAST_SER_BYTES}" ]]; then
  dd if="${SERIAL_LOG}" bs=1 skip="${LAST_SER_BYTES}" count="$((ser_bytes - LAST_SER_BYTES))" status=none || true
fi

echo "=== Extracting PLIO ::/results from io.img ==="
mkdir -p "${RESULTS_DIR}/plio"
mcopy -s -i "${IO_PART}" ::/results/* "${RESULTS_DIR}/plio/" 2>/dev/null || true
if [[ -x "${SCRIPT_DIR}/sanitize_results_for_upload.sh" || -f "${SCRIPT_DIR}/sanitize_results_for_upload.sh" ]]; then
  bash "${SCRIPT_DIR}/sanitize_results_for_upload.sh" "${RESULTS_DIR}"
fi

ls -laR "${RESULTS_DIR}" || true
if [[ -s "${RESULTS_DIR}/qemu-stderr.log" ]]; then
  echo "=== qemu-stderr.log ==="
  cat "${RESULTS_DIR}/qemu-stderr.log"
fi
if [[ -s "${ISO_VERIFY_LOG}" ]]; then
  echo "=== iso-verify.txt ==="
  cat "${ISO_VERIFY_LOG}"
fi
if [[ -s "${SERIAL_LOG}" ]]; then
  echo "=== guest-serial.log ==="
  cat "${SERIAL_LOG}"
fi
if [[ -f "${RESULTS_DIR}/plio/guest.log" ]]; then
  echo "=== plio/guest.log ==="
  cat "${RESULTS_DIR}/plio/guest.log"
fi
for vqf in "${RESULTS_DIR}/plio"/verifier-query-*.txt "${RESULTS_DIR}/plio"/crash-dump-analysis-*.txt; do
  if [[ -f "${vqf}" ]]; then
    echo "=== $(basename "${vqf}") ==="
    cat "${vqf}"
  fi
done
if [[ -f "${RESULTS_DIR}/plio/winusb-v4-guest.json" ]]; then
  echo "=== winusb-v4-guest.json ==="
  cat "${RESULTS_DIR}/plio/winusb-v4-guest.json"
fi

SUMMARY_JSON="${RESULTS_DIR}/plio/guest-summary.json"
if [[ "${TIMED_OUT}" -ne 0 || ! -f "${SUMMARY_JSON}" ]]; then
  echo "ERROR: Windows guest rig failed (timed_out=${TIMED_OUT}, summary_exists=$(test -f "${SUMMARY_JSON}" && echo yes || echo no))" >&2
  exit 1
fi

echo "=== plio/guest-summary.json ==="
cat "${SUMMARY_JSON}"

python3 - "${SUMMARY_JSON}" "${DRIVER_NAME}" "${FORCE_BUGCHECK}" "${RESULTS_DIR}" <<'PY'
import glob, json, os, re, sys
raw = open(sys.argv[1], "rb").read().decode("utf-8-sig")
expected_driver = sys.argv[2]
force_bc = sys.argv[3].lower() == "true"
res_dir = sys.argv[4]
d = json.loads(raw)
print("Parsed guest-summary:",
      "driver=", d.get("driver"),
      "status=", d.get("status"),
      "testsigning=", d.get("testsigning_enabled"),
      "flags=", d.get("verifier_flags_hex"),
      "loaded=", d.get("verifier_driver_loaded"),
      "load_count=", d.get("load_count"),
      "unload_after_rem=", d.get("unload_count_after_rem"),
      "service_stopped_after_rem=", d.get("service_stopped_after_rem"),
      "summary_nonzero=", d.get("summary_nonzero"),
      "wdf_readback_ok=", d.get("wdf_verifier_readback_ok"),
      "cert_removed_root=", d.get("cert_removed_root"),
      "cert_removed_tp=", d.get("cert_removed_trusted_publisher"),
      "counters=", json.dumps(d.get("verifier_counters")),
      "test_ok=", d.get("test_under_dv_ok"),
      "remove_ok=", d.get("remove_under_dv_ok"),
      "bugcheck=", d.get("bugcheck_detected"),
      "minidumps=", d.get("minidump_count"))
is_umdf = (expected_driver == "pl_vserial")
assert d.get("driver") == expected_driver, f"Driver mismatch: {d.get('driver')} != {expected_driver}"
if force_bc:
    assert d.get("bugcheck_detected") is True, f"Expected forced bugcheck_detected=True: {d}"
    assert int(d.get("minidump_count", 0)) >= 1, f"Expected minidump_count >= 1: {d}"
    assert d.get("cdb_used") is True, f"Expected cdb_used=True: {d}"
    dmps = []
    for root, _, files in os.walk(res_dir):
        for fn in files:
            if fn.lower().endswith(".dmp"):
                dmps.append(os.path.join(root, fn))
    assert not dmps, f"Found forbidden .dmp files: {dmps}"
    analyses = sorted(glob.glob(os.path.join(res_dir, "plio", "crash-dump-analysis-*.txt")))
    assert analyses, f"Missing crash-dump-analysis-*.txt in {res_dir}/plio"
    atxt = open(analyses[0], encoding="utf-8", errors="replace").read()
    assert "cdb.exe path=" in atxt, "Analysis file missing cdb.exe header"
    assert re.search(r"(BugCheck|BUGCHECK_CODE|NMI_HARDWARE_FAILURE|MANUALLY_INITIATED_CRASH|0x00000080|0x000000E2)", atxt, re.I), "Analysis file missing bugcheck code"
    print(f"FORCED_BUGCHECK_CDB_ANALYSIS_OK file={analyses[0]} bytes={len(atxt)} dmps=0")
    sys.exit(0)
assert d.get("status") == "pass", f"Guest rig failed: {d}"
assert d.get("testsigning_enabled") is True, f"Test-signing off: {d}"
assert d.get("wdf_verifier_readback_ok") is True, f"WDF Framework Verifier registry readback failed: {d}"
assert bool(d.get("wdf_verifier_readback")), f"WDF Framework Verifier readback empty: {d}"
assert d.get("cert_removed_root") is True and d.get("cert_removed_trusted_publisher") is True, f"Throwaway cert not removed: {d}"
assert d.get("test_under_dv_ok") is True, f"Driver test failed: {d}"
assert d.get("remove_under_dv_ok") is True, f"Driver remove failed: {d}"
assert d.get("service_stopped_after_rem") is True, f"Driver/devnode did not stop/disappear after remove: {d}"
assert d.get("bugcheck_detected") is False, f"Bugcheck detected: {d}"
assert d.get("minidump_count", 1) == 0, f"Minidumps found: {d}"
if is_umdf:
    assert d.get("is_umdf") is True, f"Expected is_umdf=true for pl_vserial: {d}"
    assert d.get("pl_cli_serial_ok") is True, f"pl_vserial pl-cli parity failed in guest: {d}"
else:
    assert d.get("verifier_driver_listed") is True and d.get("verifier_driver_loaded") is True and d.get("load_count", 0) >= 1, f"{expected_driver} not listed/loaded in Driver Verifier: {d}"
    assert d.get("verifier_flags_nonzero") is True, f"Verifier flags zero: {d}"
    assert (not d.get("summary_nonzero")) or d.get("unload_count_after_rem", 0) >= 1, f"Verifier unload count did not increment for thunked driver: {d}"
if expected_driver == "pl_vusb":
    assert d.get("winusb_v4_ok") is True, f"SDK WinUSB V4 test failed in guest: {d}"
    assert int(d.get("other_native_live_checked", 0)) >= 1, f"Expected live non-pl_vusb WinUSB device check >= 1: {d}"
    assert d.get("live_other_planted_v4_rejected") is True, f"Expected live non-pl_vusb planted V4 rejection: {d}"
PY
