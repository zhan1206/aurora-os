#!/bin/bash
# ================================================================
# verify_l6_network.sh - acceptance for the network stress framework (L6)
#
# Runs scripts/net_bench.py against a real virtio NIC and checks that every
# stage produced a number that clears its floor:
#
#   TCP throughput   sustained echo rate over a 4 MiB stream
#   TCP latency      120 round trips of 64 B, p50/p95/p99/max
#   TCP concurrency  4 parallel sessions (the server's accept limit)
#   UDP loss         400 datagrams, delivered count and p95
#
# The result is written to docs/evidence/L6-network-baseline.{json,md} so a
# later run can be diffed against it; the JSON is the machine-readable baseline
# that LIM-005 asks for.
#
# Usage:  scripts/verify_l6_network.sh [mib]
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

MIB="${1:-4}"
OUT_JSON="docs/evidence/L6-network-baseline.json"
OUT_MD="docs/evidence/L6-network-baseline.md"
FAILS=0

pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }

echo "=== L6 network stress acceptance (virtio-net, ${MIB} MiB) ==="

[ -f os.iso ] || { echo "RESULT: FAIL (os.iso missing: run make iso)"; exit 2; }

for port in 5555 5556; do
    if (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null; then
        exec 3<&- 3>&-
        echo "RESULT: FAIL (host port $port is already in use)"; exit 2
    fi
done

mkdir -p docs/evidence
echo "  ....  booting the guest and measuring (this takes a few minutes)"
if python3 -u scripts/net_bench.py --mib "$MIB" \
        --out "$OUT_JSON" --md "$OUT_MD"; then
    pass "benchmark completed and every stage cleared its floor"
else
    fail "benchmark reported a failure"
fi

if [ -f "$OUT_JSON" ]; then
    pass "baseline JSON written ($OUT_JSON)"
    python3 - "$OUT_JSON" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
need = ("tcp_throughput", "tcp_latency", "tcp_concurrency", "udp_loss")
missing = [k for k in need if k not in data.get("stages", {})]
if missing:
    print("  [FAIL] stages missing from the baseline: %s" % ", ".join(missing))
    sys.exit(1)
thr = data["stages"]["tcp_throughput"]
lat = data["stages"]["tcp_latency"]
con = data["stages"]["tcp_concurrency"]
udp = data["stages"]["udp_loss"]
print("  [PASS] all four stages present")
print("         throughput %.3f MiB/s | rtt p95 %.1f ms | %d conn %.1f rt/s | udp %d/%d"
      % (thr.get("mib_per_s", 0), lat.get("p95_ms", 0), con.get("connections", 0),
         con.get("rtt_per_s", 0), udp.get("delivered", 0), udp.get("sent", 0)))
PY
    [ $? -eq 0 ] || FAILS=$((FAILS + 1))
else
    fail "no baseline JSON produced"
fi

if [ -f "$OUT_MD" ]; then
    pass "baseline summary written ($OUT_MD)"
else
    fail "no baseline summary produced"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
echo "RESULT: FAIL ($FAILS checks failed)"
exit 1
