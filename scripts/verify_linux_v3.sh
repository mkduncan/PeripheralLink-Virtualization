#!/bin/sh
# Live Linux V3 Verification (PTY serial + two-namespace veth pair).
# 1. Compiles PeripheralLink-Contract, PeripheralLink (pl-cli), and pl_pty_bridge.
# 2. Verifies OS-VISIBLE V3 SERIAL via Linux kernel PTY (/dev/pts/N) using THREE clients:
#    (a) OS utility `stty -F /dev/pts/N`
#    (b) Independent Python POSIX termios client (zero PeripheralLink code)
#    (c) PeripheralLink `pl-cli` native POSIX serial client (`serial:/dev/pts/N@115200,8N1,none`)
# 3. Verifies OS-VISIBLE V3 NETWORK across TWO isolated Linux network namespaces connected
#    ONLY by a veth pair (ns_server: pl-veth0 198.51.100.1/24 <-> ns_client: pl-veth1 198.51.100.2/24),
#    proving packets genuinely cross the veth pair (never 127.0.0.1 loopback) and failing loudly
#    if namespace creation is unavailable.
set -eu

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TMP="/tmp/pl_linux_v3"
rm -rf "$TMP"
mkdir -p "$TMP"

echo "=== Host kernel ==="
uname -a

echo "=== [1/4] Compile Contract + PeripheralLink + Linux PTY Bridge ==="
gcc -std=c11 -ffreestanding -Wall -Wextra -Werror -I"$ROOT/PeripheralLink-Contract/include" \
    -c "$ROOT/PeripheralLink-Contract/src/pl_contract_wire.c" -o "$TMP/pl_contract_wire.o"
gcc -std=c11 -O2 -Wall -Wextra -I"$ROOT/PeripheralLink-Contract/include" \
    -I"$ROOT/PeripheralLink-Contract/vectors" \
    "$ROOT/PeripheralLink-Contract/tests/test_contract.c" "$TMP/pl_contract_wire.o" -o "$TMP/test_contract"
"$TMP/test_contract"

SDK_SRCS="
src/core/json.cpp
src/core/diagnostics.cpp
src/core/capabilities.cpp
src/core/registry.cpp
src/core/profile.cpp
src/core/connection_policy.cpp
src/core/session.cpp
src/core/recorder.cpp
src/core/c_api.cpp
src/sim/simulator.cpp
src/sim/reference_printer.cpp
src/sim/tcp_server.cpp
src/protocols/protocols.cpp
src/protocols/protocols_tier2.cpp
src/protocols/ble_wifi_provisioning.cpp
src/testing/conformance_kit.cpp
src/testing/scenario_runner.cpp
src/providers/serial/serial_provider.cpp
src/providers/ethernet/ethernet_provider.cpp
src/providers/usb/usb_provider.cpp
src/providers/parallel/parallel_provider.cpp
src/providers/bluetooth/bluetooth_provider.cpp
src/providers/wifi/wifi_provider.cpp
src/cli/main.cpp
"
PL_DEFS="-DPL_ENABLE_SERIAL=1 -DPL_ENABLE_ETHERNET=1 -DPL_ENABLE_USB=1 -DPL_ENABLE_PARALLEL=1 -DPL_ENABLE_BLUETOOTH=1 -DPL_ENABLE_WIFI=1"
OBJS="$TMP/pl_contract_wire.o"
for s in $SDK_SRCS; do
    base="$(echo "$s" | tr '/.' '__')"
    g++ -std=c++23 -O2 -Wall -Wextra $PL_DEFS \
        -I"$ROOT/PeripheralLink/include" -I"$ROOT/PeripheralLink-Contract/include" \
        -c "$ROOT/PeripheralLink/$s" -o "$TMP/$base.o"
    OBJS="$OBJS $TMP/$base.o"
done
g++ -std=c++23 -O2 $OBJS -lpthread -ldl -o "$TMP/pl-cli"

g++ -std=c++23 -O2 -Wall -Wextra \
    "$ROOT/PeripheralLink-Virtualization/linux/serial/pl_pty_bridge.cpp" -o "$TMP/pl_pty_bridge"

echo "=== [2/4] Linux V3 Serial PTY Verification (stty + Python termios + pl-cli) ==="
"$TMP/pl_pty_bridge" 6000 > "$TMP/pty.out" &
BRIDGE_PID=$!
sleep 0.3
SLAVE=$(grep '^PTY_SLAVE=' "$TMP/pty.out" | head -n1 | cut -d= -f2)
echo "Allocated kernel PTY slave: $SLAVE"
test -c "$SLAVE"

stty -F "$SLAVE" -a | head -n 2

python3 - "$SLAVE" <<'PY'
import os, sys, termios, select
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
try:
    attrs = termios.tcgetattr(fd)
    attrs[3] &= ~(termios.ECHO | termios.ICANON | termios.ISIG)
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    os.write(fd, b"@SET media.darkness=29\r\n")
    r, _, _ = select.select([fd], [], [], 1.0)
    assert r, "Timeout reading from PTY"
    reply = os.read(fd, 256).decode("utf-8", errors="replace")
    assert "OK media.darkness=29" in reply, f"Bad reply: {reply!r}"
    print("PYTHON_TERMIOS_ORACLE_OK:", reply.strip())
finally:
    os.close(fd)
PY

SDK_OUT=$("$TMP/pl-cli" --json send "serial:${SLAVE}@115200,8N1,none" "@GET media.darkness")
echo "PL_CLI_POSIX_SERIAL_OUT: $SDK_OUT"
echo "$SDK_OUT" | grep -q "media.darkness=29"

kill "$BRIDGE_PID" 2>/dev/null || true
wait "$BRIDGE_PID" 2>/dev/null || true

echo "=== [3/4] Linux V3 Two-Namespace veth Verification (198.51.100.1 <-> 198.51.100.2) ==="
# Outer unshare creates ns_server + userns; child unshare -n creates ns_client in the same userns.
# pl-veth0 stays in ns_server (198.51.100.1/24), pl-veth1 is moved into ns_client (198.51.100.2/24).
if ! unshare -Urn sh -c '
  set -eu
  TMP="$1"
  ip link set lo up
  ip link add pl-veth0 type veth peer name pl-veth1
  ip addr add 198.51.100.1/24 dev pl-veth0
  ip link set pl-veth0 up

  # Spawn isolated client netns and wait until pl-veth1 arrives
  unshare -n sh -c '\''
    set -eu
    TMP="$1"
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
    # Wait briefly for server socket on peer 198.51.100.1:19100
    python3 - <<'\''PY'\''
import socket, time
deadline = time.monotonic() + 3.0
while True:
    try:
        s = socket.create_connection(("198.51.100.1", 19100), 1.0)
        break
    except OSError:
        if time.monotonic() > deadline:
            raise
        time.sleep(0.05)
s.sendall(b"@ID?\r\n")
r = s.recv(256).decode("utf-8", errors="replace")
assert "PL-REF-LP1" in r, f"Unexpected reply over veth: {r!r}"
print("VETH_PYTHON_ORACLE_OK:", r.strip())
s.close()
PY
    CLI_RES=$("$TMP/pl-cli" --json send tcp:198.51.100.1:19100 "@STAT?")
    echo "VETH_PL_CLI_OUT: $CLI_RES"
    echo "$CLI_RES" | grep -q "STATE=READY"
    VETH_STATS=$(ip -s -o link show dev pl-veth1)
    echo "VETH_STATS: $VETH_STATS"
    python3 - "$VETH_STATS" <<'\''PY2'\''
import re, sys
s = sys.argv[1]
rx_m = re.search(r"RX:.*?\\n?\s*(\d+)\s+(\d+)", s)
tx_m = re.search(r"TX:.*?\\n?\s*(\d+)\s+(\d+)", s)
# ip -s -o link puts RX bytes packets ... TX bytes packets after backslash-n markers
nums = re.findall(r"(?:RX|TX):[^0-9]+(\d+)\s+(\d+)", s)
assert len(nums) >= 2, f"Could not parse RX/TX counters from: {s!r}"
rx_bytes, rx_pkts = int(nums[0][0]), int(nums[0][1])
tx_bytes, tx_pkts = int(nums[1][0]), int(nums[1][1])
print(f"VETH_COUNTERS pl-veth1: rx_bytes={rx_bytes} rx_packets={rx_pkts} tx_bytes={tx_bytes} tx_packets={tx_pkts}")
assert rx_pkts > 0 and tx_pkts > 0, "Expected non-zero veth RX/TX packets"
PY2
    echo "VETH_TWO_NS_PASS"
  '\'' _ "$TMP" &
  CLIENT_PID=$!

  sleep 0.15
  ip link set pl-veth1 netns "$CLIENT_PID"
  echo "--- ns_server interfaces ---"
  ip -br addr

  # Start Reference TCP server bound strictly to ns_server pl-veth0 IP 198.51.100.1
  "$TMP/pl-cli" simulate 19100 5000 198.51.100.1 >/dev/null &
  SPID=$!

  wait "$CLIENT_PID"
  kill "$SPID" 2>/dev/null || true
  wait "$SPID" 2>/dev/null || true
' _ "$TMP"; then
    echo "ERROR: Two-namespace veth V3 verification FAILED or unprivileged userns is restricted." >&2
    exit 3
fi

echo "=== [4/4] Linux PeripheralLink Conformance Verify ==="
"$TMP/pl-cli" --json verify | grep -q '"ok": true'
echo "LINUX_V3_VERIFICATION_COMPLETE"
