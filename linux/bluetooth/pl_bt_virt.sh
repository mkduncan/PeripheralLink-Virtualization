#!/bin/sh
# PeripheralLink-Virtualization — Linux Virtual Bluetooth HCI Orchestrator (V4).
#
# Integrates mainline Linux `hci_vhci` (/dev/vhci) with BlueZ virtual controller
# tooling (`btvirt`, `btmgmt`, `bluetoothctl`, `btmon`) to instantiate OS-visible
# virtual Classic + Low Energy Bluetooth controllers without writing a custom
# kernel module.
#
# Safety invariants:
#   - NEVER modifies, powers down, resets, or detaches host physical Bluetooth adapters.
#   - NEVER stops or restarts the host `bluetoothd` daemon.
#   - NEVER captures or records traffic from physical Bluetooth devices.
#   - Uses synthetic test identity names (`PL-Virtual-BT-*`) and isolated state under
#     `${PL_BT_STATE_DIR:-/tmp/peripherallink-bt-virt}` (mode 0700).
#
# Exit codes:
#   0  Success
#   1  Runtime operation failure
#   2  Invalid CLI usage / arguments
#   3  Environment blocker (missing /dev/vhci, hci_vhci module, btvirt, or privileges)

set -eu

STATE_DIR="${PL_BT_STATE_DIR:-/tmp/peripherallink-bt-virt}"
ACTION="${1:-preflight}"

log_info() {
    printf '[pl_bt_virt] INFO: %s\n' "$*"
}

log_warn() {
    printf '[pl_bt_virt] WARN: %s\n' "$*" >&2
}

log_err() {
    printf '[pl_bt_virt] ERROR: %s\n' "$*" >&2
}

is_wsl_kernel() {
    if [ -r /proc/version ]; then
        if grep -qiE 'microsoft|wsl' /proc/version 2>/dev/null; then
            return 0
        fi
    fi
    return 1
}

find_btvirt() {
    if command -v btvirt >/dev/null 2>&1; then
        command -v btvirt
        return 0
    fi
    for candidate in /usr/libexec/bluetooth/btvirt /usr/lib/bluetooth/btvirt /usr/local/bin/btvirt; do
        if [ -x "$candidate" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

list_sysfs_hci() {
    if [ -d /sys/class/bluetooth ]; then
        for entry in /sys/class/bluetooth/hci*; do
            if [ -e "$entry" ]; then
                basename "$entry"
            fi
        done
    fi
}

preflight_check() {
    quiet="${1:-0}"
    blockers=0
    uname_s="$(uname -s 2>/dev/null || echo unknown)"
    uname_r="$(uname -r 2>/dev/null || echo unknown)"

    if [ "$quiet" -eq 0 ]; then
        printf 'PL_BT_VIRT_OS=%s\n' "$uname_s"
        printf 'PL_BT_VIRT_KERNEL=%s\n' "$uname_r"
    fi

    if [ "$uname_s" != "Linux" ]; then
        log_err "Linux kernel required for hci_vhci virtualization (detected: $uname_s)."
        return 3
    fi

    wsl_flag=0
    if is_wsl_kernel; then
        wsl_flag=1
        if [ "$quiet" -eq 0 ]; then
            printf 'PL_BT_VIRT_WSL=1\n'
        fi
    else
        if [ "$quiet" -eq 0 ]; then
            printf 'PL_BT_VIRT_WSL=0\n'
        fi
    fi

    # 1. Check /dev/vhci or loadable hci_vhci kernel module
    vhci_ready=0
    if [ -c /dev/vhci ]; then
        vhci_ready=1
        if [ "$quiet" -eq 0 ]; then
            printf 'PL_BT_VIRT_DEV_VHCI=present\n'
        fi
    else
        mod_avail=0
        if command -v modinfo >/dev/null 2>&1 && modinfo hci_vhci >/dev/null 2>&1; then
            mod_avail=1
        fi
        if [ "$mod_avail" -eq 1 ]; then
            if [ "$quiet" -eq 0 ]; then
                printf 'PL_BT_VIRT_DEV_VHCI=module_not_loaded\n'
            fi
            if [ "$(id -u)" -eq 0 ]; then
                if modprobe hci_vhci >/dev/null 2>&1 && [ -c /dev/vhci ]; then
                    vhci_ready=1
                    if [ "$quiet" -eq 0 ]; then
                        printf 'PL_BT_VIRT_DEV_VHCI=loaded\n'
                    fi
                fi
            fi
        else
            if [ "$quiet" -eq 0 ]; then
                printf 'PL_BT_VIRT_DEV_VHCI=absent\n'
            fi
        fi
    fi

    if [ "$vhci_ready" -eq 0 ]; then
        blockers=$((blockers + 1))
        if [ "$wsl_flag" -eq 1 ]; then
            log_warn "BLOCKER: /dev/vhci and hci_vhci kernel module are unavailable on this WSL2 kernel ($uname_r)."
            log_warn "         Default WSL2 kernels do not enable CONFIG_BT_HCIVHCI."
            log_warn "         Use a full Linux VM / QEMU guest (qemu/scripts/build_guest_image.sh) for V4,"
            log_warn "         or PeripheralLink's user-mode V2 Bluetooth/GATT simulator on this host."
        else
            log_warn "BLOCKER: /dev/vhci is missing and hci_vhci kernel module could not be loaded."
            log_warn "         Ensure CONFIG_BT_HCIVHCI=m|y is enabled and run 'modprobe hci_vhci' as root."
        fi
    fi

    # 2. Check privileges to open /dev/vhci read-write
    if [ "$vhci_ready" -eq 1 ]; then
        if [ -r /dev/vhci ] && [ -w /dev/vhci ]; then
            if [ "$quiet" -eq 0 ]; then
                printf 'PL_BT_VIRT_VHCI_ACCESS=ok\n'
            fi
        else
            blockers=$((blockers + 1))
            if [ "$quiet" -eq 0 ]; then
                printf 'PL_BT_VIRT_VHCI_ACCESS=denied\n'
            fi
            log_warn "BLOCKER: Current user (uid=$(id -u)) lacks read/write access to /dev/vhci."
            log_warn "         Run as root (sudo) inside a disposable Linux VM or configure udev group permissions."
        fi
    fi

    # 3. Check BlueZ btvirt binary
    if btvirt_path="$(find_btvirt)"; then
        if [ "$quiet" -eq 0 ]; then
            printf 'PL_BT_VIRT_BTVIRT=%s\n' "$btvirt_path"
        fi
    else
        blockers=$((blockers + 1))
        if [ "$quiet" -eq 0 ]; then
            printf 'PL_BT_VIRT_BTVIRT=absent\n'
        fi
        log_warn "BLOCKER: BlueZ 'btvirt' virtual HCI emulator was not found in PATH or /usr/libexec/bluetooth."
        log_warn "         Install BlueZ test/emulator tools (e.g. bluez / bluez-test-scripts or build bluez tools/btvirt)."
    fi

    # 4. Check auxiliary BlueZ CLI tools (informational, helpful for inspection)
    btctl_status="absent"
    if command -v bluetoothctl >/dev/null 2>&1; then
        btctl_status="$(command -v bluetoothctl)"
    fi
    btmgmt_status="absent"
    if command -v btmgmt >/dev/null 2>&1; then
        btmgmt_status="$(command -v btmgmt)"
    fi
    btmon_status="absent"
    if command -v btmon >/dev/null 2>&1; then
        btmon_status="$(command -v btmon)"
    fi
    if [ "$quiet" -eq 0 ]; then
        printf 'PL_BT_VIRT_BLUETOOTHCTL=%s\n' "$btctl_status"
        printf 'PL_BT_VIRT_BTMGMT=%s\n' "$btmgmt_status"
        printf 'PL_BT_VIRT_BTMON=%s\n' "$btmon_status"
    fi

    if [ "$blockers" -gt 0 ]; then
        if [ "$quiet" -eq 0 ]; then
            printf 'PL_BT_VIRT_STATUS=BLOCKED\n'
        fi
        return 3
    fi

    if [ "$quiet" -eq 0 ]; then
        printf 'PL_BT_VIRT_STATUS=READY\n'
    fi
    return 0
}

ensure_state_dir() {
    mkdir -p "$STATE_DIR"
    chmod 0700 "$STATE_DIR" 2>/dev/null || true
}

cmd_create() {
    count="${1:-1}"
    mode="${2:-dual}"

    case "$count" in
        ''|*[!0-9]*)
            log_err "Controller count must be a positive integer between 1 and 8 (got: '$count')."
            return 2
            ;;
    esac
    if [ "$count" -lt 1 ] || [ "$count" -gt 8 ]; then
        log_err "Controller count out of bounded range 1..8 (got: $count)."
        return 2
    fi

    mode_flag=""
    case "$mode" in
        dual)
            mode_flag=""
            ;;
        le)
            mode_flag="-L"
            ;;
        bredr|classic)
            mode_flag="-B"
            ;;
        *)
            log_err "Unsupported controller mode '$mode'. Expected: dual, le, or bredr."
            return 2
            ;;
    esac

    preflight_check 0 || return $?

    btvirt_bin="$(find_btvirt)"
    ensure_state_dir

    inst_id="bt-$(date +%s)-$$"
    inst_dir="$STATE_DIR/$inst_id"
    mkdir -p "$inst_dir"
    chmod 0700 "$inst_dir" 2>/dev/null || true

    # Snapshot existing HCI interfaces before launching btvirt so we only identify new ones.
    before_file="$inst_dir/hci_before.txt"
    after_file="$inst_dir/hci_after.txt"
    list_sysfs_hci | sort > "$before_file"

    log_file="$inst_dir/btvirt.log"
    if [ -n "$mode_flag" ]; then
        "$btvirt_bin" "$mode_flag" "-l${count}" >"$log_file" 2>&1 &
    else
        "$btvirt_bin" "-l${count}" >"$log_file" 2>&1 &
    fi
    pid=$!
    printf '%s\n' "$pid" > "$inst_dir/pid"
    printf '%s\n' "$mode" > "$inst_dir/mode"
    printf '%s\n' "$count" > "$inst_dir/count"

    # Bounded wait for kernel hci_vhci registration (up to 5 seconds).
    tries=0
    new_hcis=""
    while [ "$tries" -lt 50 ]; do
        if ! kill -0 "$pid" 2>/dev/null; then
            log_err "btvirt exited unexpectedly during startup. Log:"
            cat "$log_file" >&2 || true
            rm -rf "$inst_dir"
            return 1
        fi
        list_sysfs_hci | sort > "$after_file"
        new_hcis="$(comm -13 "$before_file" "$after_file" 2>/dev/null || true)"
        new_count="$(printf '%s\n' "$new_hcis" | sed '/^$/d' | wc -l | tr -d ' ')"
        if [ "$new_count" -ge "$count" ]; then
            break
        fi
        sleep 0.1
        tries=$((tries + 1))
    done

    new_count="$(printf '%s\n' "$new_hcis" | sed '/^$/d' | wc -l | tr -d ' ')"
    if [ "$new_count" -lt "$count" ]; then
        log_err "Timed out waiting for $count new hciN virtual controller(s) under /sys/class/bluetooth (got $new_count)."
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
        rm -rf "$inst_dir"
        return 1
    fi

    printf '%s\n' "$new_hcis" > "$inst_dir/interfaces"

    # Assign RFC 9542 documentation BD_ADDRs and synthetic local names to new virtual HCIs.
    if command -v btmgmt >/dev/null 2>&1; then
        slot=0
        for hci_dev in $new_hcis; do
            idx_num="${hci_dev#hci}"
            addr_hex="00:00:5E:00:53:$(printf '%02X' $((0x20 + slot)))"
            btmgmt --index "$idx_num" power off >/dev/null 2>&1 || true
            btmgmt --index "$idx_num" public-addr "$addr_hex" >/dev/null 2>&1 || true
            btmgmt --index "$idx_num" name "PL-Virtual-BT-$hci_dev" >/dev/null 2>&1 || true
            btmgmt --index "$idx_num" power on >/dev/null 2>&1 || true
            slot=$((slot + 1))
        done
    fi

    log_info "Created virtual Bluetooth controller instance '$inst_id' (mode=$mode, count=$count, pid=$pid)."
    printf 'PL_BT_INSTANCE=%s\n' "$inst_id"
    printf 'PL_BT_PID=%s\n' "$pid"
    printf 'PL_BT_MODE=%s\n' "$mode"
    for hci_dev in $new_hcis; do
        printf 'PL_BT_HCI=%s\n' "$hci_dev"
    done
    return 0
}

cmd_list() {
    printf '=== Managed PeripheralLink Virtual Bluetooth Instances ===\n'
    found=0
    if [ -d "$STATE_DIR" ]; then
        for inst_dir in "$STATE_DIR"/bt-*; do
            if [ ! -d "$inst_dir" ]; then
                continue
            fi
            inst_id="$(basename "$inst_dir")"
            pid="$(cat "$inst_dir/pid" 2>/dev/null || echo '')"
            mode="$(cat "$inst_dir/mode" 2>/dev/null || echo 'unknown')"
            ifaces="$(tr '\n' ' ' < "$inst_dir/interfaces" 2>/dev/null || echo '')"
            state="stopped"
            if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
                state="running"
            fi
            printf '  id=%s state=%s pid=%s mode=%s hci=[%s]\n' "$inst_id" "$state" "${pid:-none}" "$mode" "${ifaces% }"
            found=$((found + 1))
        done
    fi
    if [ "$found" -eq 0 ]; then
        printf '  (none)\n'
    fi

    printf '=== Kernel /sys/class/bluetooth Controllers ===\n'
    sys_hcis="$(list_sysfs_hci)"
    if [ -n "$sys_hcis" ]; then
        for hci_dev in $sys_hcis; do
            addr="$(cat "/sys/class/bluetooth/$hci_dev/address" 2>/dev/null || echo 'unknown')"
            btype="$(cat "/sys/class/bluetooth/$hci_dev/type" 2>/dev/null || echo 'unknown')"
            printf '  %s address=%s type=%s\n' "$hci_dev" "$addr" "$btype"
        done
    else
        printf '  (none)\n'
    fi

    if command -v bluetoothctl >/dev/null 2>&1; then
        printf '=== BlueZ bluetoothctl list ===\n'
        bluetoothctl list 2>/dev/null || printf '  (bluetoothd unavailable or no controllers)\n'
    fi
    return 0
}

remove_one_instance() {
    inst_dir="$1"
    inst_id="$(basename "$inst_dir")"
    pid="$(cat "$inst_dir/pid" 2>/dev/null || echo '')"
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        kill "$pid" 2>/dev/null || true
        tries=0
        while [ "$tries" -lt 20 ] && kill -0 "$pid" 2>/dev/null; do
            sleep 0.1
            tries=$((tries + 1))
        done
        if kill -0 "$pid" 2>/dev/null; then
            kill -9 "$pid" 2>/dev/null || true
        fi
        log_info "Stopped virtual controller instance '$inst_id' (pid=$pid)."
    else
        log_info "Cleaned stale metadata for instance '$inst_id'."
    fi
    rm -rf "$inst_dir"
}

cmd_remove() {
    target="${1:-all}"
    if [ ! -d "$STATE_DIR" ]; then
        log_info "No managed virtual Bluetooth instances to remove."
        return 0
    fi

    if [ "$target" = "all" ]; then
        removed=0
        for inst_dir in "$STATE_DIR"/bt-*; do
            if [ -d "$inst_dir" ]; then
                remove_one_instance "$inst_dir"
                removed=$((removed + 1))
            fi
        done
        log_info "Removed $removed virtual Bluetooth instance(s)."
        return 0
    fi

    case "$target" in
        ''|*..*|*[!A-Za-z0-9._-]*)
            log_err "Invalid instance identifier: '$target'."
            return 2
            ;;
    esac

    inst_dir="$STATE_DIR/$target"
    if [ ! -d "$inst_dir" ]; then
        log_err "Managed instance '$target' not found under $STATE_DIR."
        return 1
    fi
    remove_one_instance "$inst_dir"
    return 0
}

cmd_btsnoop() {
    hci_dev="${1:-}"
    out_file="${2:-}"
    if [ -z "$hci_dev" ] || [ -z "$out_file" ]; then
        log_err "Usage: $0 btsnoop <hciN> <output.btsnoop>"
        return 2
    fi
    if ! command -v btmon >/dev/null 2>&1; then
        log_warn "BLOCKER: 'btmon' not found; cannot capture native btsnoop v1 trace."
        return 3
    fi
    # Refuse capturing on controllers not created by this orchestrator.
    managed=0
    if [ -d "$STATE_DIR" ]; then
        for if_file in "$STATE_DIR"/bt-*/interfaces; do
            if [ -f "$if_file" ] && grep -Fxq -- "$hci_dev" "$if_file" 2>/dev/null; then
                managed=1
                break
            fi
        done
    fi
    if [ "$managed" -eq 0 ]; then
        log_err "Refusing btsnoop capture: '$hci_dev' is not a managed PeripheralLink virtual controller."
        return 1
    fi
    log_info "Capturing virtual HCI traffic on $hci_dev to $out_file (Ctrl-C to stop)..."
    exec btmon --index "$hci_dev" -w "$out_file"
}

usage() {
    cat >&2 <<EOF
Usage: $0 <command> [args...]

Commands:
  preflight                      Check /dev/vhci, hci_vhci module, btvirt, and privileges
  create [count=1] [mode=dual]   Create 1..8 virtual HCI controllers (mode: dual | le | bredr)
  list                           List managed virtual controllers and kernel hciN entries
  remove [id|all]                Stop and remove one or all managed virtual controllers
  btsnoop <hciN> <out.btsnoop>   Record native btsnoop v1 trace for a managed virtual controller
EOF
}

case "$ACTION" in
    preflight)
        preflight_check 0
        ;;
    create)
        shift
        cmd_create "${1:-1}" "${2:-dual}"
        ;;
    list)
        cmd_list
        ;;
    remove|cleanup)
        shift
        cmd_remove "${1:-all}"
        ;;
    btsnoop)
        shift
        cmd_btsnoop "${1:-}" "${2:-}"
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
