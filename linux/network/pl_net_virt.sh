#!/bin/sh
# PeripheralLink-Virtualization — Isolated Two-Namespace Linux veth Helper (V3).
# Creates TWO isolated Linux network namespaces connected strictly by a veth pair:
#   ns_server: pl-veth0 (198.51.100.1/24)
#   ns_client: pl-veth1 (198.51.100.2/24)
# Uses RFC 5737 TEST-NET-2 addresses and optional tc netem impairment.
# NEVER modifies host routes or bridges onto physical networks.
set -eu

ACTION="${1:-demo}"
DELAY_MS="${2:-0}"
LOSS_PCT="${3:-0}"

if [ "$(id -u)" -eq 0 ]; then
  OUTER_UNSHARE="-n"
else
  OUTER_UNSHARE="-Urn"
fi

run_two_ns() {
  mode="$1"
  delay_ms="$2"
  loss_pct="$3"

  exec unshare "$OUTER_UNSHARE" sh -c '
    set -eu
    mode="$1"
    delay_ms="$2"
    loss_pct="$3"

    ip link set lo up
    ip link add pl-veth0 type veth peer name pl-veth1
    ip addr add 198.51.100.1/24 dev pl-veth0
    ip link set pl-veth0 up

    if [ "$mode" = "netem" ]; then
      tc qdisc add dev pl-veth0 root netem delay "${delay_ms}ms" loss "${loss_pct}%"
      echo "--- ns_server tc qdisc ---"
      tc qdisc show dev pl-veth0
    fi

    # Spawn a second isolated network namespace for pl-veth1
    unshare -n sh -c '\''
      set -eu
      ip link set lo up
      i=0
      while ! ip link show pl-veth1 >/dev/null 2>&1; do
        i=$((i + 1))
        [ "$i" -lt 100 ] || { echo "Timed out waiting for pl-veth1 in ns_client" >&2; exit 1; }
        sleep 0.05
      done
      ip addr add 198.51.100.2/24 dev pl-veth1
      ip link set pl-veth1 up
      echo "--- ns_client interfaces ---"
      ip -br addr
      python3 - <<'\''PY'\''
import socket, time
deadline = time.monotonic() + 3.0
while True:
    try:
        s = socket.create_connection(("198.51.100.1", 19199), 1.0)
        break
    except OSError:
        if time.monotonic() > deadline:
            raise
        time.sleep(0.05)
s.sendall(b"PL_VETH_PING\n")
reply = s.recv(64)
s.close()
assert reply == b"PL_VETH_PONG\n", f"Unexpected cross-namespace veth reply: {reply!r}"
print("CROSS_NS_VETH_ECHO_OK")
PY
      ip -s -o link show dev pl-veth1
    '\'' &
    CLIENT_PID=$!

    sleep 0.1
    ip link set pl-veth1 netns "$CLIENT_PID"
    echo "--- ns_server interfaces ---"
    ip -br addr

    python3 - <<'\''PY'\'' &
import socket
srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("198.51.100.1", 19199))
srv.listen(1)
srv.settimeout(5.0)
conn, _ = srv.accept()
data = conn.recv(64)
if data == b"PL_VETH_PING\n":
    conn.sendall(b"PL_VETH_PONG\n")
conn.close()
srv.close()
PY
    SRV_PID=$!

    wait "$CLIENT_PID"
    wait "$SRV_PID"
    echo "ISOLATED_TWO_NS_VETH_READY: ns_server(pl-veth0=198.51.100.1) <-> ns_client(pl-veth1=198.51.100.2)"
  ' _ "$mode" "$delay_ms" "$loss_pct"
}

case "$ACTION" in
  demo)
    run_two_ns "demo" "0" "0"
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
    run_two_ns "netem" "$DELAY_MS" "$LOSS_PCT"
    ;;
  *)
    echo "Usage: $0 <demo|netem [delay_ms] [loss_pct]>" >&2
    exit 2
    ;;
esac
