#!/bin/bash
# End-to-end echo test: start QEMU with hostfwd, then probe TCP/UDP from the host.
set -u
# FIXED (v4.6.0): RPT-§16.2 — derive the root from the script location.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true
T="${1:-60}"

rm -f "$LOG/net_e2e.log" "$LOG/net.pcap"
qemu-system-x86_64 -m 256M -display none -no-reboot -smp 1 \
  -cdrom os.iso -serial "file:$LOG/net_e2e.log" \
  -device virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56 \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:5555-:7,hostfwd=udp:127.0.0.1:5556-:7 \
  -object filter-dump,id=f1,netdev=n0,file="$LOG/net.pcap" &
QPID=$!
trap 'kill $QPID 2>/dev/null' EXIT

# wait for the guest to reach the echo server banner or readiness
for i in $(seq 1 $((T*2))); do
  grep -q "echo: server starting" "$LOG/net_e2e.log" 2>/dev/null && break
  sleep 0.5
done
echo "guest-ready after ${i} half-seconds"
sleep 3

echo "=== TCP 5555 ==="
out=$(timeout 8 python3 - <<'PY'
import socket, sys
try:
    s = socket.create_connection(("127.0.0.1", 5555), timeout=8)
    s.settimeout(8)
    s.sendall(b"AURORA-TCP-ECHO-TEST\n")
    data = s.recv(4096)
    print("TCP_RECV:", data)
except Exception as e:
    print("TCP_FAIL:", type(e).__name__, e)
PY
)
echo "$out"

echo "=== UDP 5556 ==="
out=$(timeout 8 python3 - <<'PY'
import socket
try:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(8)
    s.sendto(b"AURORA-UDP-ECHO-TEST\n", ("127.0.0.1", 5556))
    data, addr = s.recvfrom(4096)
    print("UDP_RECV:", data)
except Exception as e:
    print("UDP_FAIL:", type(e).__name__, e)
PY
)
echo "$out"

echo "=== guest log (net) ==="
grep -E 'tx timeout|buffer leaked|dhcp:|echo:|tcp:|TCP|SYN|accept' "$LOG/net_e2e.log" | tail -30
echo "=== pcap size: $(stat -c%s "$LOG/net.pcap" 2>/dev/null || echo 0)"
kill $QPID 2>/dev/null
wait $QPID 2>/dev/null
exit 0
