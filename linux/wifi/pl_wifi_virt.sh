#!/bin/sh
# PeripheralLink-Virtualization — Linux Isolated Virtual Wi-Fi Orchestrator (V4).
#
# Uses mainline Linux `mac80211_hwsim` + `hostapd` + `wpa_supplicant` inside
# completely isolated Linux network namespaces (`pl-wifi-ap` and `pl-wifi-sta`)
# with RFC 5737 TEST-NET-1 addressing (192.0.2.1/24 <-> 192.0.2.2/24) and
# RFC 7042 Documentation Unicast MACs (00:00:5E:00:53:40 / 00:00:5E:00:53:41).
#
# Safety invariants:
#   - NEVER touches, reconfigures, disconnects, or queries host physical Wi-Fi profiles,
#     NetworkManager, iwd, or host routing tables.
#   - Moves ONLY newly created mac80211_hwsim virtual PHYs into private namespaces.
#   - Uses synthetic test SSID `PL-Virtual-AP` (never a real network or vendor name).
#   - NEVER hardcodes credentials: WPA2/WPA3 modes generate an ephemeral per-run
#     random test passphrase at runtime (mode 0600 inside ephemeral state dir)
#     and wipe it on cleanup.
#
# Exit codes:
#   0  Success
#   1  Runtime operation failure
#   2  Invalid CLI usage / arguments
#   3  Environment blocker (missing root, mac80211_hwsim, hostapd, wpa_supplicant, ip, or iw)

set -eu

STATE_DIR="${PL_WIFI_STATE_DIR:-/tmp/peripherallink-wifi-virt}"
NS_AP="${PL_WIFI_NS_AP:-pl-wifi-ap}"
NS_STA="${PL_WIFI_NS_STA:-pl-wifi-sta}"
SSID="${PL_WIFI_SSID:-PL-Virtual-AP}"
AP_MAC="00:00:5e:00:53:40"
STA_MAC="00:00:5e:00:53:41"
AP_CIDR="192.0.2.1/24"
STA_CIDR="192.0.2.2/24"
ACTION="${1:-preflight}"

log_info() {
    printf '[pl_wifi_virt] INFO: %s\n' "$*"
}

log_warn() {
    printf '[pl_wifi_virt] WARN: %s\n' "$*" >&2
}

log_err() {
    printf '[pl_wifi_virt] ERROR: %s\n' "$*" >&2
}

is_wsl_kernel() {
    if [ -r /proc/version ] && grep -qiE 'microsoft|wsl' /proc/version 2>/dev/null; then
        return 0
    fi
    return 1
}

validate_ssid() {
    val="$1"
    len="$(printf '%s' "$val" | wc -c | tr -d ' ')"
    if [ "$len" -lt 1 ] || [ "$len" -gt 32 ]; then
        log_err "SSID length must be 1..32 bytes."
        return 2
    fi
    # Reject control characters, newlines, or quotes that could inject hostapd/wpa_supplicant lines.
    clean_len="$(printf '%s' "$val" | LC_ALL=C tr -d '\000-\037\177"'\''\\' | wc -c | tr -d ' ')"
    if [ "$clean_len" -ne "$len" ]; then
        log_err "SSID contains disallowed control, newline, or quote characters."
        return 2
    fi
    return 0
}

validate_psk() {
    val="$1"
    len="$(printf '%s' "$val" | wc -c | tr -d ' ')"
    if [ "$len" -lt 8 ] || [ "$len" -gt 63 ]; then
        log_err "PL_WIFI_TEST_PSK length must be 8..63 bytes."
        return 2
    fi
    # Reject control characters, newlines, or quotes before writing hostapd/wpa_supplicant configs.
    clean_len="$(printf '%s' "$val" | LC_ALL=C tr -d '\000-\037\177"'\''\\' | wc -c | tr -d ' ')"
    if [ "$clean_len" -ne "$len" ]; then
        log_err "PL_WIFI_TEST_PSK contains disallowed control, newline, or quote characters."
        return 2
    fi
    return 0
}

generate_ephemeral_psk() {
    # Generate a 24-hex-character ephemeral test passphrase strictly at runtime.
    if [ -r /dev/urandom ]; then
        od -An -tx1 -N12 /dev/urandom | tr -d ' \n'
        return 0
    fi
    log_err "/dev/urandom unavailable for ephemeral test PSK generation."
    return 1
}

list_hwsim_phys() {
    if [ -d /sys/class/ieee80211 ]; then
        for phy in /sys/class/ieee80211/phy*; do
            if [ -e "$phy" ]; then
                dev_path="$(readlink -f "$phy/device" 2>/dev/null || echo '')"
                case "$dev_path" in
                    *mac80211_hwsim*)
                        basename "$phy"
                        ;;
                esac
            fi
        done
    fi
}

first_iface_for_phy() {
    phy="$1"
    if [ -d "/sys/class/ieee80211/$phy/device/net" ]; then
        for nif in "/sys/class/ieee80211/$phy/device/net"/*; do
            if [ -e "$nif" ]; then
                basename "$nif"
                return 0
            fi
        done
    fi
    return 1
}

preflight_check() {
    quiet="${1:-0}"
    blockers=0
    uname_s="$(uname -s 2>/dev/null || echo unknown)"
    uname_r="$(uname -r 2>/dev/null || echo unknown)"

    if [ "$quiet" -eq 0 ]; then
        printf 'PL_WIFI_VIRT_OS=%s\n' "$uname_s"
        printf 'PL_WIFI_VIRT_KERNEL=%s\n' "$uname_r"
    fi

    if [ "$uname_s" != "Linux" ]; then
        log_err "Linux kernel required for mac80211_hwsim virtualization (detected: $uname_s)."
        return 3
    fi

    wsl_flag=0
    if is_wsl_kernel; then
        wsl_flag=1
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_WSL=1\n'
    else
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_WSL=0\n'
    fi

    # 1. Root privilege check (required for netns + modprobe mac80211_hwsim + iw phy set netns)
    if [ "$(id -u)" -eq 0 ]; then
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_ROOT=ok\n'
    else
        blockers=$((blockers + 1))
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_ROOT=denied\n'
        log_warn "BLOCKER: Root privileges (uid=0) are required to manage isolated namespaces and mac80211_hwsim."
    fi

    # 2. Check mac80211_hwsim kernel module availability
    hwsim_avail=0
    if [ -d /sys/module/mac80211_hwsim ]; then
        hwsim_avail=1
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_HWSIM=loaded\n'
    elif command -v modinfo >/dev/null 2>&1 && modinfo mac80211_hwsim >/dev/null 2>&1; then
        hwsim_avail=1
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_HWSIM=available\n'
    else
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_HWSIM=absent\n'
    fi

    if [ "$hwsim_avail" -eq 0 ]; then
        blockers=$((blockers + 1))
        if [ "$wsl_flag" -eq 1 ]; then
            log_warn "BLOCKER: mac80211_hwsim kernel module is absent on this WSL2 kernel ($uname_r)."
            log_warn "         Default WSL2 kernels omit CONFIG_MAC80211_HWSIM."
            log_warn "         Use a full Linux VM / QEMU guest (qemu/scripts/build_guest_image.sh) for V4,"
            log_warn "         or PeripheralLink's user-mode V2 Wi-Fi simulation on this host."
        else
            log_warn "BLOCKER: mac80211_hwsim kernel module is not available (enable CONFIG_MAC80211_HWSIM)."
        fi
    fi

    # 3. Check required user-space tools: modprobe, ip, iw, hostapd, wpa_supplicant
    for tool in modprobe ip iw hostapd wpa_supplicant; do
        if command -v "$tool" >/dev/null 2>&1; then
            [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_TOOL_%s=%s\n' "$tool" "$(command -v "$tool")"
        else
            blockers=$((blockers + 1))
            [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_TOOL_%s=absent\n' "$tool"
            log_warn "BLOCKER: Required tool '$tool' not found in PATH."
        fi
    done

    # Optional helpers
    for opt_tool in wpa_cli hwsim_mgmt; do
        if command -v "$opt_tool" >/dev/null 2>&1; then
            [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_OPT_%s=%s\n' "$opt_tool" "$(command -v "$opt_tool")"
        else
            [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_OPT_%s=absent\n' "$opt_tool"
        fi
    done

    if [ "$blockers" -gt 0 ]; then
        [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_STATUS=BLOCKED\n'
        return 3
    fi

    [ "$quiet" -eq 0 ] && printf 'PL_WIFI_VIRT_STATUS=READY\n'
    return 0
}

cmd_create() {
    security="${1:-wpa2}"
    case "$security" in
        open|wpa2|wpa3)
            ;;
        *)
            log_err "Unsupported security mode '$security'. Expected: open, wpa2, or wpa3."
            return 2
            ;;
    esac

    validate_ssid "$SSID" || return $?
    if [ "$security" = "wpa2" ] || [ "$security" = "wpa3" ]; then
        if [ -n "${PL_WIFI_TEST_PSK:-}" ]; then
            validate_psk "$PL_WIFI_TEST_PSK" || return $?
        fi
    fi
    preflight_check 0 || return $?

    if [ -d "$STATE_DIR" ] && [ -f "$STATE_DIR/active" ]; then
        log_err "An isolated virtual Wi-Fi lab already exists under $STATE_DIR. Run '$0 remove' first."
        return 1
    fi

    mkdir -p "$STATE_DIR"
    chmod 0700 "$STATE_DIR"

    # Snapshot existing hwsim PHYs before adding our dedicated pair.
    list_hwsim_phys | sort > "$STATE_DIR/phys_before.txt"

    loaded_by_us=0
    if [ ! -d /sys/module/mac80211_hwsim ]; then
        if command -v hwsim_mgmt >/dev/null 2>&1; then
            modprobe mac80211_hwsim radios=0
        else
            modprobe mac80211_hwsim radios=2
        fi
        loaded_by_us=1
    fi
    printf '%s\n' "$loaded_by_us" > "$STATE_DIR/loaded_module"

    if command -v hwsim_mgmt >/dev/null 2>&1; then
        hwsim_mgmt -c -n pl-ap-radio >/dev/null
        hwsim_mgmt -c -n pl-sta-radio >/dev/null
        printf '1\n' > "$STATE_DIR/used_hwsim_mgmt"
    else
        printf '0\n' > "$STATE_DIR/used_hwsim_mgmt"
    fi

    list_hwsim_phys | sort > "$STATE_DIR/phys_after.txt"
    new_phys="$(comm -13 "$STATE_DIR/phys_before.txt" "$STATE_DIR/phys_after.txt")"
    ap_phy="$(printf '%s\n' "$new_phys" | sed -n '1p')"
    sta_phy="$(printf '%s\n' "$new_phys" | sed -n '2p')"

    if [ -z "$ap_phy" ] || [ -z "$sta_phy" ]; then
        log_err "Failed to allocate 2 dedicated mac80211_hwsim virtual radios."
        log_err "If mac80211_hwsim was already loaded without hwsim_mgmt, install hwsim_mgmt or reload cleanly."
        cmd_remove || true
        return 1
    fi

    ap_if="$(first_iface_for_phy "$ap_phy" || true)"
    sta_if="$(first_iface_for_phy "$sta_phy" || true)"
    if [ -z "$ap_if" ] || [ -z "$sta_if" ]; then
        log_err "Could not resolve netdev names for virtual PHYs ($ap_phy, $sta_phy)."
        cmd_remove || true
        return 1
    fi

    printf '%s\n' "$ap_phy" > "$STATE_DIR/ap_phy"
    printf '%s\n' "$sta_phy" > "$STATE_DIR/sta_phy"
    printf '%s\n' "$ap_if" > "$STATE_DIR/ap_if"
    printf '%s\n' "$sta_if" > "$STATE_DIR/sta_if"
    printf '%s\n' "$security" > "$STATE_DIR/security"
    printf '%s\n' "$SSID" > "$STATE_DIR/ssid"

    # Create completely isolated network namespaces (never touching host Wi-Fi or routes).
    ip netns add "$NS_AP"
    ip netns add "$NS_STA"

    # Move ONLY our two newly created virtual PHYs into the private namespaces.
    iw phy "$ap_phy" set netns name "$NS_AP"
    iw phy "$sta_phy" set netns name "$NS_STA"

    # Configure isolated AP interface with synthetic LAA MAC and RFC 5737 IP.
    ip netns exec "$NS_AP" ip link set lo up
    ip netns exec "$NS_AP" ip link set "$ap_if" down
    ip netns exec "$NS_AP" ip link set "$ap_if" address "$AP_MAC"
    ip netns exec "$NS_AP" ip addr add "$AP_CIDR" dev "$ap_if"
    ip netns exec "$NS_AP" ip link set "$ap_if" up

    # Configure isolated STA interface with synthetic LAA MAC and RFC 5737 IP.
    ip netns exec "$NS_STA" ip link set lo up
    ip netns exec "$NS_STA" ip link set "$sta_if" down
    ip netns exec "$NS_STA" ip link set "$sta_if" address "$STA_MAC"
    ip netns exec "$NS_STA" ip addr add "$STA_CIDR" dev "$sta_if"
    ip netns exec "$NS_STA" ip link set "$sta_if" up

    # Prepare ephemeral runtime passphrase for encrypted modes (never hardcoded in repo).
    ephemeral_psk=""
    if [ "$security" = "wpa2" ] || [ "$security" = "wpa3" ]; then
        if [ -n "${PL_WIFI_TEST_PSK:-}" ]; then
            validate_psk "$PL_WIFI_TEST_PSK" || return $?
            ephemeral_psk="$PL_WIFI_TEST_PSK"
        else
            ephemeral_psk="$(generate_ephemeral_psk)"
        fi
    fi

    # Write isolated hostapd.conf (mode 0600)
    hostapd_conf="$STATE_DIR/hostapd.conf"
    umask 077
    cat > "$hostapd_conf" <<EOF
interface=$ap_if
driver=nl80211
ctrl_interface=$STATE_DIR/hostapd_ctrl
ssid=$SSID
hw_mode=g
channel=6
ieee80211n=1
wmm_enabled=1
ignore_broadcast_ssid=0
EOF

    case "$security" in
        open)
            printf 'auth_algs=1\n' >> "$hostapd_conf"
            ;;
        wpa2)
            cat >> "$hostapd_conf" <<EOF
auth_algs=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=$ephemeral_psk
EOF
            ;;
        wpa3)
            cat >> "$hostapd_conf" <<EOF
auth_algs=1
wpa=2
wpa_key_mgmt=SAE
rsn_pairwise=CCMP
ieee80211w=2
sae_pwe=2
wpa_passphrase=$ephemeral_psk
EOF
            ;;
    esac

    # Write isolated wpa_supplicant.conf (mode 0600)
    wpa_conf="$STATE_DIR/wpa_supplicant.conf"
    cat > "$wpa_conf" <<EOF
ctrl_interface=$STATE_DIR/wpa_ctrl
update_config=0
network={
    ssid="$SSID"
EOF
    case "$security" in
        open)
            printf '    key_mgmt=NONE\n}\n' >> "$wpa_conf"
            ;;
        wpa2)
            cat >> "$wpa_conf" <<EOF
    key_mgmt=WPA-PSK
    proto=RSN
    pairwise=CCMP
    psk="$ephemeral_psk"
}
EOF
            ;;
        wpa3)
            cat >> "$wpa_conf" <<EOF
    key_mgmt=SAE
    ieee80211w=2
    psk="$ephemeral_psk"
}
EOF
            ;;
    esac

    # Start hostapd inside isolated AP namespace.
    ip netns exec "$NS_AP" hostapd -B -P "$STATE_DIR/hostapd.pid" -f "$STATE_DIR/hostapd.log" "$hostapd_conf"

    # Wait briefly for hostapd control socket.
    sleep 0.5

    # Start wpa_supplicant inside isolated STA namespace.
    ip netns exec "$NS_STA" wpa_supplicant -B -D nl80211 -i "$sta_if" \
        -c "$wpa_conf" -P "$STATE_DIR/wpa_supplicant.pid" -f "$STATE_DIR/wpa_supplicant.log"

    printf '1\n' > "$STATE_DIR/active"

    # Poll up to 15 seconds (60 * 0.25s) for hostapd + wpa_supplicant association to complete.
    associated=0
    tries=0
    while [ "$tries" -lt 60 ]; do
        hapd_pid="$(cat "$STATE_DIR/hostapd.pid" 2>/dev/null || echo '')"
        wpa_pid="$(cat "$STATE_DIR/wpa_supplicant.pid" 2>/dev/null || echo '')"
        if [ -n "$hapd_pid" ] && ! kill -0 "$hapd_pid" 2>/dev/null; then
            log_err "hostapd exited prematurely during startup."
            break
        fi
        if [ -n "$wpa_pid" ] && ! kill -0 "$wpa_pid" 2>/dev/null; then
            log_err "wpa_supplicant exited prematurely during startup."
            break
        fi
        if command -v wpa_cli >/dev/null 2>&1; then
            if ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" status 2>/dev/null | grep -q '^wpa_state=COMPLETED$'; then
                associated=1
                break
            fi
        else
            if ip netns exec "$NS_STA" iw dev "$sta_if" link 2>/dev/null | grep -q 'Connected to'; then
                associated=1
                break
            fi
        fi
        sleep 0.25
        tries=$((tries + 1))
    done

    if [ "$associated" -ne 1 ]; then
        log_err "Timed out waiting for virtual STA ($sta_if) to associate with AP ($ap_if, SSID='$SSID')."
        [ -f "$STATE_DIR/hostapd.log" ] && cat "$STATE_DIR/hostapd.log" >&2 || true
        [ -f "$STATE_DIR/wpa_supplicant.log" ] && cat "$STATE_DIR/wpa_supplicant.log" >&2 || true
        cmd_remove || true
        return 1
    fi

    log_info "Isolated virtual Wi-Fi topology active (SSID='$SSID', security=$security)."
    printf 'PL_WIFI_AP_NS=%s\n' "$NS_AP"
    printf 'PL_WIFI_AP_IF=%s\n' "$ap_if"
    printf 'PL_WIFI_AP_IP=%s\n' "$AP_CIDR"
    printf 'PL_WIFI_STA_NS=%s\n' "$NS_STA"
    printf 'PL_WIFI_STA_IF=%s\n' "$sta_if"
    printf 'PL_WIFI_STA_IP=%s\n' "$STA_CIDR"
    printf 'PL_WIFI_SSID=%s\n' "$SSID"
    printf 'PL_WIFI_SECURITY=%s\n' "$security"
    return 0
}

cmd_status() {
    if [ ! -f "$STATE_DIR/active" ]; then
        printf 'PL_WIFI_LAB_STATE=INACTIVE\n'
        return 0
    fi
    ap_if="$(cat "$STATE_DIR/ap_if" 2>/dev/null || echo '')"
    sta_if="$(cat "$STATE_DIR/sta_if" 2>/dev/null || echo '')"
    sec="$(cat "$STATE_DIR/security" 2>/dev/null || echo 'unknown')"
    ssid="$(cat "$STATE_DIR/ssid" 2>/dev/null || echo 'unknown')"
    printf 'PL_WIFI_LAB_STATE=ACTIVE\n'
    printf 'PL_WIFI_SSID=%s\n' "$ssid"
    printf 'PL_WIFI_SECURITY=%s\n' "$sec"
    printf 'PL_WIFI_AP=%s/%s\n' "$NS_AP" "$ap_if"
    printf 'PL_WIFI_STA=%s/%s\n' "$NS_STA" "$sta_if"

    if command -v wpa_cli >/dev/null 2>&1 && [ -d "$STATE_DIR/wpa_ctrl" ]; then
        printf '=== STA wpa_cli status ===\n'
        ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" status 2>/dev/null || true
    fi
    return 0
}

cmd_scan() {
    if [ ! -f "$STATE_DIR/active" ]; then
        log_err "Virtual Wi-Fi lab is not active. Run '$0 create' first."
        return 1
    fi
    if ! command -v wpa_cli >/dev/null 2>&1; then
        log_warn "BLOCKER: 'wpa_cli' not installed."
        return 3
    fi
    sta_if="$(cat "$STATE_DIR/sta_if")"
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" scan >/dev/null
    sleep 1
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" scan_results
    return 0
}

cmd_reject_test() {
    # Negative authentication test inside isolated STA namespace using a mismatched
    # ephemeral random PSK so callers can observe real 802.11 auth rejection (Section 7.6).
    if [ ! -f "$STATE_DIR/active" ]; then
        log_err "Virtual Wi-Fi lab is not active. Run '$0 create wpa2' first."
        return 1
    fi
    sec="$(cat "$STATE_DIR/security")"
    if [ "$sec" = "open" ]; then
        log_err "Auth rejection test requires wpa2 or wpa3 security mode (current: open)."
        return 2
    fi
    if ! command -v wpa_cli >/dev/null 2>&1; then
        log_warn "BLOCKER: 'wpa_cli' not installed."
        return 3
    fi
    sta_if="$(cat "$STATE_DIR/sta_if")"
    bad_psk="$(generate_ephemeral_psk)"
    net_id="$(ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" add_network | tail -n 1)"
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" set_network "$net_id" ssid "\"$SSID\"" >/dev/null
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" set_network "$net_id" psk "\"$bad_psk\"" >/dev/null
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" select_network "$net_id" >/dev/null
    sleep 2
    state_out="$(ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" status)"
    printf '%s\n' "$state_out"
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" remove_network "$net_id" >/dev/null || true
    ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" select_network 0 >/dev/null 2>&1 || true
    if printf '%s\n' "$state_out" | grep -q 'wpa_state=COMPLETED'; then
        log_err "Unexpected association with mismatched ephemeral PSK!"
        return 1
    fi
    log_info "Auth rejection verified: STA did not reach COMPLETED state with mismatched PSK."
    return 0
}

stop_pid_file() {
    pid_file="$1"
    if [ -f "$pid_file" ]; then
        pid="$(cat "$pid_file" 2>/dev/null || echo '')"
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
            wait_tries=0
            while kill -0 "$pid" 2>/dev/null && [ "$wait_tries" -lt 30 ]; do
                sleep 0.1
                wait_tries=$((wait_tries + 1))
            done
            if kill -0 "$pid" 2>/dev/null; then
                kill -9 "$pid" 2>/dev/null || true
                sleep 0.1
            fi
        fi
    fi
}

cmd_remove() {
    sta_if=""
    ap_if=""
    if [ -d "$STATE_DIR" ]; then
        sta_if="$(cat "$STATE_DIR/sta_if" 2>/dev/null || echo '')"
        ap_if="$(cat "$STATE_DIR/ap_if" 2>/dev/null || echo '')"
        if command -v wpa_cli >/dev/null 2>&1 && [ -d "$STATE_DIR/wpa_ctrl" ] && [ -n "$sta_if" ]; then
            ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" disconnect >/dev/null 2>&1 || true
            ip netns exec "$NS_STA" wpa_cli -p "$STATE_DIR/wpa_ctrl" -i "$sta_if" terminate >/dev/null 2>&1 || true
        fi
        stop_pid_file "$STATE_DIR/wpa_supplicant.pid"
        stop_pid_file "$STATE_DIR/hostapd.pid"
    fi

    if command -v ip >/dev/null 2>&1; then
        if [ -n "$sta_if" ]; then
            ip netns exec "$NS_STA" ip link set "$sta_if" down 2>/dev/null || true
        fi
        if [ -n "$ap_if" ]; then
            ip netns exec "$NS_AP" ip link set "$ap_if" down 2>/dev/null || true
        fi
        ip netns del "$NS_STA" 2>/dev/null || true
        ip netns del "$NS_AP" 2>/dev/null || true
    fi

    if [ -d "$STATE_DIR" ]; then
        used_mgmt="$(cat "$STATE_DIR/used_hwsim_mgmt" 2>/dev/null || echo 0)"
        if [ "$used_mgmt" = "1" ] && command -v hwsim_mgmt >/dev/null 2>&1; then
            hwsim_mgmt -d pl-ap-radio >/dev/null 2>&1 || true
            hwsim_mgmt -d pl-sta-radio >/dev/null 2>&1 || true
        fi

        loaded_by_us="$(cat "$STATE_DIR/loaded_module" 2>/dev/null || echo 0)"
        if [ "$loaded_by_us" = "1" ] && command -v modprobe >/dev/null 2>&1; then
            rm_tries=0
            while [ -d /sys/module/mac80211_hwsim ] && [ "$rm_tries" -lt 15 ]; do
                modprobe -r mac80211_hwsim 2>/dev/null && break
                sleep 0.2
                rm_tries=$((rm_tries + 1))
            done
        fi

        rm -rf "$STATE_DIR"
    fi

    log_info "Cleaned up isolated virtual Wi-Fi namespaces, daemons, and ephemeral configs."
    return 0
}

usage() {
    cat >&2 <<EOF
Usage: $0 <command> [args...]

Commands:
  preflight                     Check root, mac80211_hwsim, hostapd, wpa_supplicant, ip, iw
  create [open|wpa2|wpa3]       Create isolated AP + STA namespaces with SSID '$SSID'
  status                        Inspect active virtual Wi-Fi namespaces and STA link state
  scan                          Trigger nl80211 scan from isolated STA namespace
  reject-test                   Verify WPA2/WPA3 auth rejection with mismatched ephemeral PSK
  remove                        Stop daemons, delete private namespaces, wipe ephemeral state
EOF
}

case "$ACTION" in
    preflight)
        preflight_check 0
        ;;
    create)
        shift
        cmd_create "${1:-wpa2}"
        ;;
    status|list)
        cmd_status
        ;;
    scan)
        cmd_scan
        ;;
    reject-test)
        cmd_reject_test
        ;;
    remove|cleanup)
        cmd_remove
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
