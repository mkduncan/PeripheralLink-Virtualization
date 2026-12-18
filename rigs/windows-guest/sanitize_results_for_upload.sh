#!/usr/bin/env bash
# Sanitize a Windows guest rig results directory prior to artifact upload.
# Project policy: never upload crash dumps (*.dmp, case-insensitive) as artifacts.
# After a bugcheck, guest_bootstrap.ps1 writes text-only analysis inside the guest;
# this guard strips any stray *.dmp files before actions/upload-artifact and logs
# their metadata (name, byte size, SHA-256) to removed-dumps.txt.
#
# Usage:
#   sanitize_results_for_upload.sh [--check-only] <results-dir>
#
# Exit codes:
#   0  Directory is clean (no *.dmp files present after operation)
#   1  --check-only found one or more *.dmp files, or removal failed
#   2  Invalid arguments / missing directory
set -euo pipefail

CHECK_ONLY=0
if [[ "${1:-}" == "--check-only" ]]; then
  CHECK_ONLY=1
  shift
fi

TARGET_DIR="${1:-}"
if [[ -z "${TARGET_DIR}" || ! -d "${TARGET_DIR}" ]]; then
  echo "Usage: $0 [--check-only] <results-dir>" >&2
  exit 2
fi

mapfile -d '' -t DUMPS < <(find "${TARGET_DIR}" -type f -iname '*.dmp' -print0 | sort -z)

if [[ "${CHECK_ONLY}" -eq 1 ]]; then
  if [[ "${#DUMPS[@]}" -gt 0 ]]; then
    echo "ERROR: Found ${#DUMPS[@]} forbidden crash dump file(s) in ${TARGET_DIR}:" >&2
    for d in "${DUMPS[@]}"; do
      echo "  ${d}" >&2
    done
    exit 1
  fi
  echo "OK: Zero *.dmp files in ${TARGET_DIR}"
  exit 0
fi

if [[ "${#DUMPS[@]}" -gt 0 ]]; then
  LOG_FILE="${TARGET_DIR}/removed-dumps.txt"
  {
    echo "# Crash dump files stripped prior to artifact upload (UTC $(date -u +%Y-%m-%dT%H:%M:%SZ))"
    for d in "${DUMPS[@]}"; do
      rel="${d#"${TARGET_DIR}"/}"
      sz="$(stat -c%s "${d}" 2>/dev/null || wc -c < "${d}")"
      sha="$(sha256sum "${d}" | awk '{print $1}')"
      echo "REMOVED rel=${rel} bytes=${sz} sha256=${sha}"
      rm -f "${d}"
    done
  } >> "${LOG_FILE}"
  # Remove empty dumps/ subdirectories left behind after stripping.
  find "${TARGET_DIR}" -type d -iname 'dumps' -empty -delete 2>/dev/null || true
  echo "Stripped ${#DUMPS[@]} *.dmp file(s) from ${TARGET_DIR} (recorded in ${LOG_FILE})"
else
  echo "OK: Zero *.dmp files found in ${TARGET_DIR}"
fi

# Final verification gate: must be zero *.dmp files remaining.
REMAINING="$(find "${TARGET_DIR}" -type f -iname '*.dmp' | wc -l | tr -d ' ')"
if [[ "${REMAINING}" -ne 0 ]]; then
  echo "ERROR: ${REMAINING} *.dmp file(s) still remain in ${TARGET_DIR}" >&2
  exit 1
fi

mapfile -d '' -t FORBIDDEN_BINS < <(find "${TARGET_DIR}" -type f \( -iname '*.exe' -o -iname '*.dll' -o -iname '*.sys' -o -iname '*.msi' -o -iname '*.cab' \) -print0 | sort -z)
if [[ "${#FORBIDDEN_BINS[@]}" -gt 0 ]]; then
  echo "ERROR: Found ${#FORBIDDEN_BINS[@]} forbidden binary file(s) in ${TARGET_DIR}:" >&2
  for fb in "${FORBIDDEN_BINS[@]}"; do echo "  ${fb}" >&2; done
  exit 1
fi
