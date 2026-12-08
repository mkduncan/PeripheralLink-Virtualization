#!/bin/sh
# PeripheralLink-Virtualization — Reproducible QEMU Linux Guest Image Recipe (V4).
#
# Describes and orchestrates fetching/verifying a minimal Debian or Alpine Linux
# cloud guest image configured with stock mainline kernel drivers:
#   - 8250            (16550A UART serial controller)
#   - parport_pc      (IEEE 1284 PC-style parallel port controller)
#   - ppdev           (user-space parallel port character device /dev/parport*)
#   - usblp           (USB printer-class driver /dev/usb/lp*)
#   - cdc_acm         (USB CDC-ACM serial driver /dev/ttyACM*)
#   - dummy_hcd       (USB virtual host controller / gadget loopback)
#   - hci_vhci        (virtual Bluetooth HCI /dev/vhci)
#   - mac80211_hwsim  (virtual 802.11 Wi-Fi PHY simulator)
#
# Safety & policy compliance:
#   - This repository NEVER redistributes OS binaries or prebuilt disk images.
#   - Downloaded images MUST pass cryptographic checksum verification before use.
#   - ZERO hardcoded passwords or credentials: guest SSH login is configured solely
#     via caller-supplied public key (${PL_GUEST_SSH_PUBKEY:-}) with password auth
#     disabled; console access uses QEMU `-nographic` serial inside the local host.
#   - QEMU launch templates strictly isolate guest networking (`-netdev user,restrict=on`)
#     and protect base images with `-snapshot` or CoW overlays.
#
# Exit codes:
#   0  Success
#   1  Runtime / verification error
#   2  Invalid CLI usage
#   3  Environment blocker (missing qemu-system-x86_64, qemu-img, or fetch tooling)

set -eu

ACTION="${1:-plan}"
TARGET_DISTRO="${2:-debian}"
OUT_DIR="${PL_QEMU_IMAGE_DIR:-./qemu-guest-work}"

DEBIAN_BASE_URL="${PL_DEBIAN_CLOUD_URL:-https://cloud.debian.org/images/cloud/bookworm/latest}"
DEBIAN_IMAGE_NAME="${PL_DEBIAN_IMAGE_NAME:-debian-12-generic-amd64.qcow2}"

ALPINE_BASE_URL="${PL_ALPINE_CLOUD_URL:-https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/cloud}"
ALPINE_IMAGE_NAME="${PL_ALPINE_IMAGE_NAME:-nocloud_alpine-3.21.3-x86_64-bios-cloudinit-r0.qcow2}"

REQUIRED_MODULES="8250 parport_pc ppdev usblp cdc_acm dummy_hcd hci_vhci mac80211_hwsim"

log_info() {
    printf '[build_guest_image] INFO: %s\n' "$*"
}

log_warn() {
    printf '[build_guest_image] WARN: %s\n' "$*" >&2
}

log_err() {
    printf '[build_guest_image] ERROR: %s\n' "$*" >&2
}

cmd_preflight() {
    blockers=0
    for tool in qemu-system-x86_64 qemu-img; do
        if command -v "$tool" >/dev/null 2>&1; then
            printf 'PL_QEMU_TOOL_%s=%s\n' "$tool" "$(command -v "$tool")"
        else
            printf 'PL_QEMU_TOOL_%s=absent\n' "$tool"
            log_warn "BLOCKER: '$tool' not found in PATH."
            blockers=$((blockers + 1))
        fi
    done

    downloader="absent"
    if command -v curl >/dev/null 2>&1; then
        downloader="$(command -v curl)"
    elif command -v wget >/dev/null 2>&1; then
        downloader="$(command -v wget)"
    fi
    printf 'PL_QEMU_TOOL_downloader=%s\n' "$downloader"

    iso_builder="absent"
    for candidate in cloud-localds xorriso genisoimage mkisofs; do
        if command -v "$candidate" >/dev/null 2>&1; then
            iso_builder="$(command -v "$candidate")"
            break
        fi
    done
    printf 'PL_QEMU_TOOL_iso_builder=%s\n' "$iso_builder"

    hash_tool="absent"
    if command -v sha512sum >/dev/null 2>&1; then
        hash_tool="$(command -v sha512sum)"
    elif command -v sha256sum >/dev/null 2>&1; then
        hash_tool="$(command -v sha256sum)"
    fi
    printf 'PL_QEMU_TOOL_checksum=%s\n' "$hash_tool"

    if [ "$blockers" -gt 0 ]; then
        printf 'PL_QEMU_GUEST_STATUS=BLOCKED\n'
        log_warn "QEMU binaries are absent on this host. Live guest execution is blocked;"
        log_warn "use test_virt_qemu_qmp for V2 QMP protocol/lifecycle verification."
        return 3
    fi

    printf 'PL_QEMU_GUEST_STATUS=READY\n'
    return 0
}

write_seed_files() {
    seed_dir="$1"
    distro="$2"
    mkdir -p "$seed_dir"
    chmod 0700 "$seed_dir"

    cat > "$seed_dir/meta-data" <<EOF
instance-id: pl-virt-guest-001
local-hostname: pl-virt-guest
EOF

    ssh_block=""
    if [ -n "${PL_GUEST_SSH_PUBKEY:-}" ] && [ -r "${PL_GUEST_SSH_PUBKEY}" ]; then
        pub_key="$(head -n 1 "${PL_GUEST_SSH_PUBKEY}")"
        ssh_block="    ssh_authorized_keys:
      - ${pub_key}"
    fi

    pkg_section=""
    if [ "$distro" = "debian" ]; then
        pkg_section="packages:
  - usbutils
  - iproute2
  - iw
  - bluez
  - hostapd
  - wpasupplicant
  - python3
  - socat"
    else
        # Note: Alpine's minimal linux-virt kernel omits parport_pc/hci_vhci/mac80211_hwsim.
        # Install linux-lts inside the guest (or build with linux-lts) for full V4 driver coverage.
        pkg_section="packages:
  - linux-lts
  - usbutils
  - iproute2
  - iw
  - bluez
  - hostapd
  - wpa_supplicant
  - python3
  - socat"
    fi

    cat > "$seed_dir/user-data" <<EOF
#cloud-config
hostname: pl-virt-guest
ssh_pwauth: false
users:
  - name: plguest
    gecos: PeripheralLink Isolated Test Guest
    sudo: ALL=(ALL) NOPASSWD:ALL
    lock_passwd: true
    shell: /bin/sh
${ssh_block}
${pkg_section}
write_files:
  - path: /etc/modules-load.d/peripherallink.conf
    permissions: '0644'
    content: |
      # Stock mainline kernel drivers required for PeripheralLink V4 verification
      8250
      parport_pc
      ppdev
      usblp
      cdc_acm
      dummy_hcd
      hci_vhci
      mac80211_hwsim
  - path: /usr/local/bin/pl-guest-check.sh
    permissions: '0755'
    content: |
      #!/bin/sh
      set -eu
      echo "=== PeripheralLink Guest Kernel Driver Verification ==="
      uname -a
      for mod in ${REQUIRED_MODULES}; do
          if lsmod 2>/dev/null | awk '{print \$1}' | grep -qx "\$mod" || [ -d "/sys/module/\$mod" ]; then
              echo "MODULE_\${mod}=loaded"
          elif modprobe "\$mod" 2>/dev/null; then
              echo "MODULE_\${mod}=loaded_on_demand"
          else
              echo "MODULE_\${mod}=unavailable"
          fi
      done
      ls -l /dev/ttyS* /dev/parport* /dev/vhci 2>/dev/null || true
runcmd:
  - [ sh, -c, "for m in ${REQUIRED_MODULES}; do modprobe \$m || true; done" ]
  - [ /usr/local/bin/pl-guest-check.sh ]
EOF

    log_info "Generated NoCloud seed files under $seed_dir (password auth disabled; zero hardcoded credentials)."

    seed_iso="$seed_dir/seed.iso"
    if command -v cloud-localds >/dev/null 2>&1; then
        cloud-localds "$seed_iso" "$seed_dir/user-data" "$seed_dir/meta-data"
        log_info "Built cloud-init seed ISO: $seed_iso"
    elif command -v xorriso >/dev/null 2>&1; then
        xorriso -as mkisofs -output "$seed_iso" -volid cidata -joliet -rock \
            "$seed_dir/user-data" "$seed_dir/meta-data" >/dev/null 2>&1
        log_info "Built cloud-init seed ISO via xorriso: $seed_iso"
    elif command -v genisoimage >/dev/null 2>&1; then
        genisoimage -output "$seed_iso" -volid cidata -joliet -rock \
            "$seed_dir/user-data" "$seed_dir/meta-data" >/dev/null 2>&1
        log_info "Built cloud-init seed ISO via genisoimage: $seed_iso"
    else
        log_warn "No ISO generator (cloud-localds/xorriso/genisoimage) found; user-data/meta-data written without seed.iso."
    fi
}

download_file() {
    url="$1"
    dest="$2"
    if command -v curl >/dev/null 2>&1; then
        curl --fail --location --proto '=https' --tlsv1.2 --retry 3 -o "$dest" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget --https-only --secure-protocol=TLSv1_2 --tries=3 -O "$dest" "$url"
    else
        log_err "Neither 'curl' nor 'wget' is installed."
        return 3
    fi
}

cmd_plan() {
    distro="${1:-debian}"
    cat <<EOF
=== PeripheralLink-Virtualization Reproducible QEMU Guest Image Plan ($distro) ===

Policy:
  - No OS disk images or binaries are stored in or redistributed by this repository.
  - Base images are verified via upstream cryptographic checksums and mounted read-only
    under CoW overlays or QEMU '-snapshot' mode.
  - Guest networking is ALWAYS isolated ('-netdev user,restrict=on,net=192.0.2.0/24').

Target stock guest kernel drivers (8):
  ${REQUIRED_MODULES}

EOF
    if [ "$distro" = "debian" ]; then
        cat <<EOF
Debian Generic Cloud Recipe (recommended — ships full stock module set):
  1. Upstream image : ${DEBIAN_BASE_URL}/${DEBIAN_IMAGE_NAME}
  2. Checksum file  : ${DEBIAN_BASE_URL}/SHA512SUMS
  3. Fetch & verify : $0 fetch-debian "${OUT_DIR}"
  4. Note           : Debian 'generic' (NOT 'genericcloud') kernel includes full
                      parport_pc, ppdev, usblp, cdc_acm, dummy_hcd, hci_vhci,
                      and mac80211_hwsim modules out of the box.
EOF
    elif [ "$distro" = "alpine" ]; then
        cat <<EOF
Alpine Linux Minimal Cloud Recipe:
  1. Upstream image : ${ALPINE_BASE_URL}/${ALPINE_IMAGE_NAME}
  2. Checksum file  : ${ALPINE_BASE_URL}/${ALPINE_IMAGE_NAME}.sha512
  3. Fetch & verify : $0 fetch-alpine "${OUT_DIR}"
  4. Kernel caveat  : Alpine's default 'linux-virt' kernel strips parport_pc,
                      hci_vhci, and mac80211_hwsim. The generated cloud-init seed
                      requests 'linux-lts' (reboot once into linux-lts) so all 8
                      stock kernel drivers are present.
EOF
    else
        log_err "Unknown distro '$distro'. Expected: debian or alpine."
        return 2
    fi

    cat <<EOF

Example isolated QEMU launch command (generated equivalently by PlQemuOrchestrator):
  qemu-system-x86_64 \\
    -nodefaults -nographic -snapshot \\
    -machine q35 -m 1024 -smp 2 \\
    -qmp tcp:127.0.0.1:4444,server=on,wait=off \\
    -drive file=${OUT_DIR}/guest-overlay.qcow2,if=virtio,format=qcow2 \\
    -drive file=${OUT_DIR}/seed/seed.iso,if=virtio,media=cdrom,readonly=on \\
    -chardev socket,id=plser0_chr,host=127.0.0.1,port=19201,server=off,wait=off \\
    -device isa-serial,id=plser0,chardev=plser0_chr \\
    -chardev socket,id=plpar0_chr,host=127.0.0.1,port=19202,server=off,wait=off \\
    -device isa-parallel,id=plpar0,chardev=plpar0_chr \\
    -device qemu-xhci,id=xhci0 \\
    -chardev socket,id=plusb0_chr,host=127.0.0.1,port=19203,server=off,wait=off \\
    -device usb-redir,id=plusb0,chardev=plusb0_chr,bus=xhci0.0 \\
    -netdev user,id=plnet0,restrict=on,net=192.0.2.0/24,dhcpstart=192.0.2.15 \\
    -device virtio-net-pci,id=plnic0,netdev=plnet0,mac=02:50:4c:51:00:01
EOF
}

cmd_fetch_debian() {
    work_dir="${1:-$OUT_DIR}"
    cmd_preflight || return $?
    if ! command -v sha512sum >/dev/null 2>&1; then
        log_err "sha512sum is required to verify upstream Debian image integrity."
        return 3
    fi

    mkdir -p "$work_dir"
    base_img="$work_dir/$DEBIAN_IMAGE_NAME"
    sums_file="$work_dir/SHA512SUMS"

    log_info "Downloading Debian generic cloud image and SHA512SUMS..."
    download_file "${DEBIAN_BASE_URL}/SHA512SUMS" "$sums_file"
    download_file "${DEBIAN_BASE_URL}/${DEBIAN_IMAGE_NAME}" "$base_img"

    log_info "Verifying SHA-512 integrity of $DEBIAN_IMAGE_NAME..."
    expected_line="$(grep "  ${DEBIAN_IMAGE_NAME}\$" "$sums_file" || true)"
    if [ -z "$expected_line" ]; then
        log_err "Checksum entry for ${DEBIAN_IMAGE_NAME} not found in SHA512SUMS; refusing unverified image."
        rm -f "$base_img"
        return 1
    fi
    (cd "$work_dir" && printf '%s\n' "$expected_line" | sha512sum -c -)

    overlay_img="$work_dir/guest-overlay.qcow2"
    qemu-img create -f qcow2 -F qcow2 -b "$DEBIAN_IMAGE_NAME" "$overlay_img" 4G
    write_seed_files "$work_dir/seed" debian
    log_info "Debian guest image ready: base=$base_img overlay=$overlay_img"
}

cmd_fetch_alpine() {
    work_dir="${1:-$OUT_DIR}"
    cmd_preflight || return $?
    if ! command -v sha512sum >/dev/null 2>&1; then
        log_err "sha512sum is required to verify upstream Alpine image integrity."
        return 3
    fi

    mkdir -p "$work_dir"
    base_img="$work_dir/$ALPINE_IMAGE_NAME"
    sums_file="$work_dir/${ALPINE_IMAGE_NAME}.sha512"

    log_info "Downloading Alpine cloud image and SHA-512 checksum..."
    download_file "${ALPINE_BASE_URL}/${ALPINE_IMAGE_NAME}.sha512" "$sums_file"
    download_file "${ALPINE_BASE_URL}/${ALPINE_IMAGE_NAME}" "$base_img"

    log_info "Verifying SHA-512 integrity of $ALPINE_IMAGE_NAME..."
    expected_hash="$(awk '{print $1}' "$sums_file" | head -n 1)"
    if [ -z "$expected_hash" ]; then
        log_err "Empty checksum file; refusing unverified Alpine image."
        rm -f "$base_img"
        return 1
    fi
    (cd "$work_dir" && printf '%s  %s\n' "$expected_hash" "$ALPINE_IMAGE_NAME" | sha512sum -c -)

    overlay_img="$work_dir/guest-overlay.qcow2"
    qemu-img create -f qcow2 -F qcow2 -b "$ALPINE_IMAGE_NAME" "$overlay_img" 2G
    write_seed_files "$work_dir/seed" alpine
    log_info "Alpine guest image ready: base=$base_img overlay=$overlay_img"
}

usage() {
    cat >&2 <<EOF
Usage: $0 <command> [args...]

Commands:
  preflight                      Check qemu-system-x86_64, qemu-img, downloader, ISO, checksum tools
  plan [debian|alpine]           Print reproducible guest image recipe and isolated QEMU command line
  generate-seed [dir] [distro]   Generate cloud-init NoCloud seed config (+ seed.iso if tool present)
  fetch-debian [out_dir]         Fetch, SHA-512 verify, and prepare Debian generic cloud guest image
  fetch-alpine [out_dir]         Fetch, SHA-512 verify, and prepare Alpine cloud guest image
EOF
}

case "$ACTION" in
    preflight)
        cmd_preflight
        ;;
    plan)
        cmd_plan "$TARGET_DISTRO"
        ;;
    generate-seed)
        write_seed_files "${2:-$OUT_DIR/seed}" "${3:-debian}"
        ;;
    fetch-debian)
        cmd_fetch_debian "${2:-$OUT_DIR}"
        ;;
    fetch-alpine)
        cmd_fetch_alpine "${2:-$OUT_DIR}"
        ;;
    -h|--help|help)
        usage
        exit 0
        ;;
    *)
        log_err "Unknown command: '$ACTION'"
        usage
        exit 2
        ;;
esac
