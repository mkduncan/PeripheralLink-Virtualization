#!/bin/sh
# PeripheralLink-Virtualization — Linux USB Virtualization Orchestrator (V4 & V3).
#
# Supports:
#   1. V4 USB Bus Emulation via `dummy_hcd` + USB Gadget ConfigFS:
#        - printer   (functions/printer.usb0, VID 0x1209, PID 0x0001 -> usblp)
#        - acm       (functions/acm.usb0,     VID 0x1209, PID 0x0002 -> cdc_acm)
#        - hid       (functions/hid.usb0,     VID 0x1209, PID 0x0003 -> usbhid)
#        - ffs       (functions/ffs.usb0,     VID 0x1209, PID 0x0004 -> FunctionFS)
#        - composite (printer.usb0 + acm.usb0, VID 0x1209, PID 0x0005)
#   2. V4 Remote/Loopback USB Bus Emulation via USB/IP (`usbipd` / `usbip attach`).
#   3. V3 Lightweight Virtual HID via UHID (`/dev/uhid`) — explicitly V3, NOT V4 USB.
#
# Safety & Identity Policy:
#   - Uses ONLY pid.codes private test VID 0x1209 and PIDs 0x0001..0x0005
#     (for private testing only; not unique; must not be redistributed on physical hardware).
#   - NEVER detaches or modifies physical host USB devices.
#   - Fails cleanly and honestly when run unprivileged or when required kernel
#     modules (`dummy_hcd`, `libcomposite`, `usb_f_printer`, etc.) are absent.
set -eu

GADGET_ROOT="/sys/kernel/config/usb_gadget"
GADGET_PREFIX="pl_vusb"
FFS_MOUNT="/run/pl_vusb_ffs"

PL_VID="0x1209"
PL_PID_PRINTER="0x0001"
PL_PID_ACM="0x0002"
PL_PID_HID="0x0003"
PL_PID_FFS="0x0004"
PL_PID_COMPOSITE="0x0005"
PL_PID_SSLB="0x0006"

PL_MANUFACTURER="PeripheralLink Virtualization Lab"
PL_SERIAL="PL-VUSB-0001"
PL_IEEE1284_PNP="MFG:PeripheralLink;MDL:PL-REF-LP1;CMD:PLDL;CLS:PRINTER;DES:PeripheralLink Reference Label Printer;"

log_info() {
  printf '[pl_usb_virt] %s\n' "$*"
}

log_err() {
  printf '[pl_usb_virt] ERROR: %s\n' "$*" >&2
}

require_root() {
  if [ "$(id -u)" -ne 0 ]; then
    log_err "Root privileges (UID 0) are required for '$1'. Current UID=$(id -u)."
    log_err "Run inside a disposable Linux VM as root (never weaken host security)."
    exit 1
  fi
}

check_module_available() {
  mod="$1"
  mod_underscore=$(printf '%s' "$mod" | tr '-' '_')
  if [ -d "/sys/module/${mod_underscore}" ]; then
    return 0
  fi
  if command -v modprobe >/dev/null 2>&1; then
    if modprobe -n -q "$mod" 2>/dev/null; then
      return 0
    fi
  fi
  return 1
}

ensure_module_loaded() {
  mod="$1"
  mod_underscore=$(printf '%s' "$mod" | tr '-' '_')
  if [ -d "/sys/module/${mod_underscore}" ]; then
    return 0
  fi
  if ! command -v modprobe >/dev/null 2>&1; then
    log_err "modprobe not found; cannot load kernel module '${mod}'."
    exit 1
  fi
  if ! modprobe "$mod" 2>/dev/null; then
    log_err "Kernel module '${mod}' is unavailable or failed to load (kernel $(uname -r))."
    log_err "Ensure CONFIG_USB_DUMMY_HCD / CONFIG_USB_CONFIGFS* are enabled in a Linux VM."
    exit 1
  fi
}

ensure_configfs() {
  if [ ! -d "/sys/kernel/config" ]; then
    log_err "/sys/kernel/config does not exist (CONFIG_CONFIGFS_FS not enabled)."
    exit 1
  fi
  if [ ! -d "$GADGET_ROOT" ]; then
    mount -t configfs none /sys/kernel/config 2>/dev/null || true
  fi
  if [ ! -d "$GADGET_ROOT" ]; then
    log_err "USB Gadget ConfigFS path '${GADGET_ROOT}' is unavailable even after mount attempt."
    exit 1
  fi
}

find_dummy_udc() {
  if [ -d "/sys/class/udc" ]; then
    for udc_path in /sys/class/udc/dummy_udc*; do
      if [ -e "$udc_path" ]; then
        basename "$udc_path"
        return 0
      fi
    done
  fi
  return 1
}

preflight_check() {
  missing=0
  log_info "Running Linux USB virtualization preflight on kernel $(uname -r) (UID=$(id -u))..."

  if [ "$(id -u)" -ne 0 ]; then
    log_err "Privilege check: FAIL (UID=$(id -u); root required for ConfigFS/dummy_hcd/USB-IP)"
    missing=$((missing + 1))
  else
    log_info "Privilege check: OK (root)"
  fi

  for mod in dummy_hcd libcomposite usb_f_printer; do
    if check_module_available "$mod"; then
      log_info "Required module '${mod}': AVAILABLE"
    else
      log_err "Required module '${mod}': MISSING"
      missing=$((missing + 1))
    fi
  done

  for opt_mod in usb_f_acm usb_f_hid usb_f_fs usbip_core vhci-hcd uhid; do
    if check_module_available "$opt_mod"; then
      log_info "Optional module '${opt_mod}': AVAILABLE"
    else
      log_info "Optional module '${opt_mod}': unavailable"
    fi
  done

  if [ -d "$GADGET_ROOT" ]; then
    log_info "ConfigFS '${GADGET_ROOT}': MOUNTED"
  else
    log_info "ConfigFS '${GADGET_ROOT}': not mounted"
  fi

  if command -v usbip >/dev/null 2>&1 && command -v usbipd >/dev/null 2>&1; then
    log_info "USB/IP CLI (usbip + usbipd): AVAILABLE"
  else
    log_info "USB/IP CLI (usbip + usbipd): unavailable"
  fi

  if [ -c "/dev/uhid" ]; then
    log_info "UHID node (/dev/uhid, V3 virtual HID): PRESENT"
  else
    log_info "UHID node (/dev/uhid, V3 virtual HID): absent"
  fi

  if [ "$missing" -gt 0 ]; then
    log_err "Preflight FAILED (${missing} required prerequisite(s) missing for V4 USB gadget)."
    exit 3
  fi
  log_info "Preflight PASSED: host meets V4 dummy_hcd + ConfigFS prerequisites."
}

write_hid_report_desc() {
  # 31-byte synthetic Vendor-Defined (0xFF00) HID report descriptor, Report ID 1 (8B In/Out/Feature)
  # Uses POSIX octal escapes so /bin/sh (dash, ash, bash) emits exact binary bytes.
  printf '\006\000\377\011\001\241\001\205\001\025\000\046\377\000\165\010\225\010\011\002\201\002\011\003\221\002\011\004\261\002\300' > "$1"
}

gadget_up() {
  mode="${1:-printer}"
  require_root "gadget-up ${mode}"

  ensure_module_loaded "dummy_hcd"
  ensure_module_loaded "libcomposite"

  case "$mode" in
    printer)
      ensure_module_loaded "usb_f_printer"
      pid="$PL_PID_PRINTER"
      product="PL-REF-LP1"
      ep0_mps="64"
      dev_class="0x00"
      dev_sub="0x00"
      dev_proto="0x00"
      ;;
    acm)
      ensure_module_loaded "usb_f_acm"
      pid="$PL_PID_ACM"
      product="PL-VCDC-01"
      ep0_mps="64"
      dev_class="0x02"
      dev_sub="0x02"
      dev_proto="0x00"
      ;;
    hid)
      ensure_module_loaded "usb_f_hid"
      pid="$PL_PID_HID"
      product="PL-VHID-01"
      ep0_mps="64"
      dev_class="0x00"
      dev_sub="0x00"
      dev_proto="0x00"
      ;;
    ffs)
      ensure_module_loaded "usb_f_fs"
      pid="$PL_PID_FFS"
      product="PL-VBLK-01"
      ep0_mps="64"
      dev_class="0x00"
      dev_sub="0x00"
      dev_proto="0x00"
      ;;
    composite)
      ensure_module_loaded "usb_f_printer"
      ensure_module_loaded "usb_f_acm"
      pid="$PL_PID_COMPOSITE"
      product="PL-VCMP-01"
      ep0_mps="64"
      dev_class="0xef"
      dev_sub="0x02"
      dev_proto="0x01"
      ;;
    sslb)
      ensure_module_loaded "usb_f_ss_lb"
      pid="$PL_PID_SSLB"
      product="PL-VSSLB-01"
      ep0_mps="64"
      dev_class="0xff"
      dev_sub="0x00"
      dev_proto="0x00"
      ;;
    *)
      log_err "Unknown gadget mode '${mode}'. Expected: printer|acm|hid|ffs|composite|sslb."
      exit 2
      ;;
  esac

  ensure_configfs
  udc=$(find_dummy_udc) || {
    log_err "No dummy_udc* controller found under /sys/class/udc after loading dummy_hcd."
    exit 1
  }

  gdir="${GADGET_ROOT}/${GADGET_PREFIX}_${mode}"
  if [ -d "$gdir" ]; then
    log_info "Cleaning existing gadget '${gdir}' before recreation..."
    gadget_down "$mode"
  fi

  mkdir -p "$gdir"
  printf '%s\n' "$PL_VID" > "${gdir}/idVendor"
  printf '%s\n' "$pid" > "${gdir}/idProduct"
  printf '0x0200\n' > "${gdir}/bcdUSB"
  printf '0x0100\n' > "${gdir}/bcdDevice"
  printf '%s\n' "$ep0_mps" > "${gdir}/bMaxPacketSize0"
  printf '%s\n' "$dev_class" > "${gdir}/bDeviceClass"
  printf '%s\n' "$dev_sub" > "${gdir}/bDeviceSubClass"
  printf '%s\n' "$dev_proto" > "${gdir}/bDeviceProtocol"

  mkdir -p "${gdir}/strings/0x409"
  printf '%s\n' "$PL_MANUFACTURER" > "${gdir}/strings/0x409/manufacturer"
  printf '%s\n' "$product" > "${gdir}/strings/0x409/product"
  printf '%s\n' "$PL_SERIAL" > "${gdir}/strings/0x409/serialnumber"

  mkdir -p "${gdir}/configs/c.1/strings/0x409"
  printf 'PeripheralLink Config 1 (%s)\n' "$mode" > "${gdir}/configs/c.1/strings/0x409/configuration"
  printf '100\n' > "${gdir}/configs/c.1/MaxPower"

  case "$mode" in
    printer)
      mkdir -p "${gdir}/functions/printer.usb0"
      printf '%s\n' "$PL_IEEE1284_PNP" > "${gdir}/functions/printer.usb0/pnp_string"
      printf '10\n' > "${gdir}/functions/printer.usb0/q_len"
      ln -s "${gdir}/functions/printer.usb0" "${gdir}/configs/c.1/printer.usb0"
      ;;
    acm)
      mkdir -p "${gdir}/functions/acm.usb0"
      ln -s "${gdir}/functions/acm.usb0" "${gdir}/configs/c.1/acm.usb0"
      ;;
    hid)
      mkdir -p "${gdir}/functions/hid.usb0"
      printf '0\n' > "${gdir}/functions/hid.usb0/protocol"
      printf '0\n' > "${gdir}/functions/hid.usb0/subclass"
      printf '9\n' > "${gdir}/functions/hid.usb0/report_length"
      write_hid_report_desc "${gdir}/functions/hid.usb0/report_desc"
      ln -s "${gdir}/functions/hid.usb0" "${gdir}/configs/c.1/hid.usb0"
      ;;
    ffs)
      mkdir -p "${gdir}/functions/ffs.usb0"
      ln -s "${gdir}/functions/ffs.usb0" "${gdir}/configs/c.1/ffs.usb0"
      mkdir -p "$FFS_MOUNT"
      mount -t functionfs usb0 "$FFS_MOUNT"
      log_info "FunctionFS mounted at ${FFS_MOUNT}. Write descriptors to ${FFS_MOUNT}/ep0 before binding UDC '${udc}'."
      return 0
      ;;
    composite)
      mkdir -p "${gdir}/functions/printer.usb0"
      printf '%s\n' "$PL_IEEE1284_PNP" > "${gdir}/functions/printer.usb0/pnp_string"
      printf '10\n' > "${gdir}/functions/printer.usb0/q_len"
      ln -s "${gdir}/functions/printer.usb0" "${gdir}/configs/c.1/printer.usb0"

      mkdir -p "${gdir}/functions/acm.usb0"
      ln -s "${gdir}/functions/acm.usb0" "${gdir}/configs/c.1/acm.usb0"
      ;;
    sslb)
      mkdir -p "${gdir}/functions/SourceSink.usb0"
      ln -s "${gdir}/functions/SourceSink.usb0" "${gdir}/configs/c.1/SourceSink.usb0"

      mkdir -p "${gdir}/functions/Loopback.usb0"
      ln -s "${gdir}/functions/Loopback.usb0" "${gdir}/configs/c.1/Loopback.usb0"
      ;;
  esac

  printf '%s\n' "$udc" > "${gdir}/UDC"
  log_info "Virtual USB gadget '${mode}' bound to ${udc} (VID=${PL_VID} PID=${pid} product=${product})."
}

gadget_down_one() {
  gdir="$1"
  [ -d "$gdir" ] || return 0
  if [ -f "${gdir}/UDC" ]; then
    printf '\n' > "${gdir}/UDC" 2>/dev/null || true
  fi
  uses_ffs=0
  for fn in "${gdir}"/functions/ffs.*; do
    if [ -e "$fn" ]; then
      uses_ffs=1
      break
    fi
  done
  if [ "$uses_ffs" -eq 1 ] && mountpoint -q "$FFS_MOUNT" 2>/dev/null; then
    umount "$FFS_MOUNT" 2>/dev/null || true
  fi
  for link in "${gdir}"/configs/c.1/*; do
    if [ -L "$link" ]; then
      rm -f "$link"
    fi
  done
  rmdir "${gdir}/configs/c.1/strings/0x409" 2>/dev/null || true
  rmdir "${gdir}/configs/c.1" 2>/dev/null || true
  for fn in "${gdir}"/functions/*; do
    [ -d "$fn" ] && rmdir "$fn" 2>/dev/null || true
  done
  rmdir "${gdir}/strings/0x409" 2>/dev/null || true
  rmdir "$gdir" 2>/dev/null || true
  log_info "Torn down gadget '${gdir}'."
}

gadget_down() {
  mode="${1:-all}"
  require_root "gadget-down"
  ensure_configfs
  if [ "$mode" = "all" ]; then
    for gdir in "${GADGET_ROOT}/${GADGET_PREFIX}_"*; do
      [ -d "$gdir" ] && gadget_down_one "$gdir"
    done
  else
    gadget_down_one "${GADGET_ROOT}/${GADGET_PREFIX}_${mode}"
  fi
}

usbip_check() {
  require_root "usbip-check"
  ensure_module_loaded "usbip-core"
  ensure_module_loaded "vhci-hcd"
  if ! command -v usbip >/dev/null 2>&1; then
    log_err "'usbip' CLI binary not installed (install linux-tools / usbip package)."
    exit 1
  fi
  if ! command -v usbipd >/dev/null 2>&1; then
    log_err "'usbipd' daemon binary not installed."
    exit 1
  fi
  log_info "USB/IP kernel modules (usbip-core, vhci-hcd) and CLI tools are ready."
  usbip port || true
}

usbip_attach() {
  host="${1:-127.0.0.1}"
  busid="${2:-}"
  if [ -z "$busid" ]; then
    log_err "Usage: $0 usbip-attach <host> <busid> (e.g. 127.0.0.1 1-1)"
    exit 2
  fi
  usbip_check
  usbip attach -r "$host" -b "$busid"
  log_info "Attached USB/IP virtual device ${busid} from ${host}."
}

usbip_detach() {
  port="${1:-}"
  if [ -z "$port" ]; then
    log_err "Usage: $0 usbip-detach <port_number>"
    exit 2
  fi
  usbip_check
  usbip detach -p "$port"
  log_info "Detached USB/IP virtual port ${port}."
}

uhid_check() {
  log_info "Note: UHID (/dev/uhid) provides Fidelity V3 virtual HID under hid-generic/hidraw."
  log_info "UHID is NOT V4 USB host controller emulation (use dummy_hcd or USB/IP for V4)."
  if [ ! -c "/dev/uhid" ]; then
    if [ "$(id -u)" -eq 0 ] && check_module_available "uhid"; then
      ensure_module_loaded "uhid"
    fi
  fi
  if [ ! -c "/dev/uhid" ]; then
    log_err "/dev/uhid is not present (CONFIG_UHID unavailable or module not loaded)."
    exit 1
  fi
  if [ ! -r "/dev/uhid" ] || [ ! -w "/dev/uhid" ]; then
    log_err "/dev/uhid exists but lacks read/write permissions for UID=$(id -u)."
    exit 1
  fi
  log_info "UHID ready: /dev/uhid is present and accessible."
}

usage() {
  cat <<'EOF'
Usage: pl_usb_virt.sh <command> [args...]

Commands:
  preflight                          Check root privilege, kernel modules (dummy_hcd,
                                     libcomposite, usb_f_printer, ...), ConfigFS, USB/IP, UHID
  gadget-up <printer|acm|hid|ffs|composite|sslb>
                                     Create and bind a virtual ConfigFS USB gadget (pid.codes private test VID 0x1209)
  gadget-down [mode|all]             Unbind and cleanly tear down ConfigFS gadget(s)
  usbip-check                        Verify vhci-hcd + usbip/usbipd prerequisites
  usbip-attach <host> <busid>        Attach a virtual USB/IP device (e.g. 127.0.0.1 1-1)
  usbip-detach <port>                Detach a USB/IP virtual port
  uhid-check                         Verify /dev/uhid availability (Fidelity V3 HID)
EOF
}

ACTION="${1:-help}"
case "$ACTION" in
  preflight)
    preflight_check
    ;;
  gadget-up)
    gadget_up "${2:-printer}"
    ;;
  gadget-down)
    gadget_down "${2:-all}"
    ;;
  usbip-check)
    usbip_check
    ;;
  usbip-attach)
    usbip_attach "${2:-127.0.0.1}" "${3:-}"
    ;;
  usbip-detach)
    usbip_detach "${2:-}"
    ;;
  uhid-check)
    uhid_check
    ;;
  help|-h|--help)
    usage
    ;;
  *)
    log_err "Unknown command '${ACTION}'."
    usage >&2
    exit 2
    ;;
esac
