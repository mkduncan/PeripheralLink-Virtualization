#!/bin/sh
# PeripheralLink-Virtualization — Isolated Linux Network Topology Helper (V3).
# Creates a completely isolated network namespace + veth pair using RFC 5737
# TEST-NET-2 addresses (198.51.100.1/24 <-> 198.51.100.2/24) and optional tc netem
# impairment. NEVER modifies host routes or bridges onto physical networks (Section 7.5 & 14).
set -eu

ACTION="${1:-demo}"
DELAY_MS="${2:-0}"
LOSS_PCT="${3:-0}"

case "$ACTION" in
  demo)
    exec unshare -Urn sh -c '
      set -eu
      ip link set lo up
      ip link add pl-veth0 type veth peer name pl-veth1
      ip addr add 198.51.100.1/24 dev pl-veth0
      ip addr add 198.51.100.2/24 dev pl-veth1
      ip link set pl-veth0 up
      ip link set pl-veth1 up
      echo "ISOLATED_VETH_READY: pl-veth0=198.51.100.1 pl-veth1=198.51.100.2"
      ip -br addr
    '
    ;;
  netem)
    case "$DELAY_MS" in
      ''|*[!0-9]*)
        echo "Invalid delay_ms: expected non-negative integer" >&2
        exit 2
        ;;
    esac
    case "$LOSS_PCT" in
      ''|*[!0-9.]*|.*|*.|*.*.*)
        echo "Invalid loss_pct: expected non-negative decimal percentage" >&2
        exit 2
        ;;
    esac
    exec unshare -Urn sh -c '
      set -eu
      delay_ms="$1"
      loss_pct="$2"
      ip link set lo up
      ip link add pl-veth0 type veth peer name pl-veth1
      ip addr add 198.51.100.1/24 dev pl-veth0
      ip addr add 198.51.100.2/24 dev pl-veth1
      ip link set pl-veth0 up
      ip link set pl-veth1 up
      tc qdisc add dev pl-veth0 root netem delay "${delay_ms}ms" loss "${loss_pct}%"
      tc qdisc show dev pl-veth0
    ' -- "$DELAY_MS" "$LOSS_PCT"
    ;;
  *)
    echo "Usage: $0 <demo|netem [delay_ms] [loss_pct]>" >&2
    exit 2
    ;;
esac
