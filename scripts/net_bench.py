#!/usr/bin/env python3
"""
net_bench.py - reproducible throughput / latency / loss baseline (L6)

The guest runs the kernel's own echo service (TCP+UDP port 7, virtio-net).
The host reaches it through QEMU user-mode networking with hostfwd, so the
measurement goes through the real driver path end to end:

    python socket -> slirp -> virtio-net -> kernel net stack -> echo -> back

Measured stages:
    tcp_throughput   push N MiB in fixed chunks, read the echo back; MB/s
    tcp_latency      M round trips of a 64-byte message; p50/p95/p99/max
    tcp_concurrency  4 parallel sessions (the server's accept limit); aggregate
    udp_loss         K datagrams of 512 B; loss %, RTT p50/p95

Everything is repeated on the same boot, so a run is directly comparable to
the next one.  Numbers are TCG-bound (no KVM in CI), which the baseline file
states explicitly: the point is a *repeatable* floor, not peak hardware speed.

Usage:
    python3 scripts/net_bench.py [--out docs/evidence/L6-network-baseline.json]
Exit codes: 0 when every stage completed and met its floor, 1 otherwise.
"""

import argparse
import json
import os
import select
import socket
import statistics
import subprocess
import sys
import threading
import time

CHUNK = 32 * 1024
THROUGHPUT_MIB = 4
LATENCY_ROUNDS = 120
CONCURRENCY = 4
CONC_ROUNDS = 60
UDP_COUNT = 400
UDP_SIZE = 512

# Floors are deliberately low: this is a TCG emulation baseline.  A stage that
# cannot even reach these is a regression in the stack, not a slow machine.
FLOOR_MBPS = 0.05
FLOOR_RTT_P95_MS = 400.0
FLOOR_UDP_DELIVERED = 0.50        # fraction


class Session:
    """One TCP connection to the guest echo service."""

    def __init__(self, host, port, timeout=20.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.settimeout(timeout)

    def roundtrip(self, payload):
        self.sock.sendall(payload)
        got = 0
        want = len(payload)
        buf = b""
        while got < want:
            chunk = self.sock.recv(want - got)
            if not chunk:
                raise RuntimeError("echo closed after %d/%d bytes" % (got, want))
            got += len(chunk)
            buf += chunk
        return buf

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def wait_for_echo(log_path, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(log_path, "r", errors="replace") as f:
                text = f.read()
        except OSError:
            text = ""
        if "echo: server starting" in text:
            # the listen socket exists once the banner is printed; give slirp a
            # moment to wire up the port forward
            time.sleep(2.0)
            return True
        time.sleep(0.5)
    return False


def bench_throughput(host, port):
    """
    Sustained bidirectional throughput.

    A request/response loop measures latency, not throughput: with a small
    receive window the sender stalls every round trip.  Here the sender runs in
    its own thread and the reader drains the echo continuously, so the number is
    the stack's sustained rate for the configured chunk size.
    """
    s = Session(host, port, timeout=60.0)
    total = THROUGHPUT_MIB * 1024 * 1024
    payload = b"a" * CHUNK

    sent_box = {"sent": 0, "error": None}

    def sender():
        try:
            sent = 0
            while sent < total:
                n = min(CHUNK, total - sent)
                s.sock.sendall(payload[:n])
                sent += n
            sent_box["sent"] = sent
        except Exception as exc:                     # noqa: BLE001
            sent_box["error"] = str(exc)
            sent_box["sent"] = 0

    thread = threading.Thread(target=sender, daemon=True)
    start = time.time()
    thread.start()

    got = 0
    while got < total:
        try:
            chunk = s.sock.recv(65536)
        except socket.timeout:
            break
        if not chunk:
            break
        got += len(chunk)
    elapsed = time.time() - start
    thread.join(timeout=5)
    s.close()
    mbps = (got / (1024.0 * 1024.0)) / elapsed if elapsed > 0 else 0.0
    out = {"bytes": got, "seconds": round(elapsed, 3),
           "mib_per_s": round(mbps, 3), "chunk": CHUNK}
    if sent_box["error"]:
        out["sender_error"] = sent_box["error"]
    if got < total:
        out["short_read"] = total - got
    return out


def bench_latency(host, port, rounds=LATENCY_ROUNDS):
    s = Session(host, port)
    msg = b"L" * 64
    samples = []
    for _ in range(rounds):
        t0 = time.perf_counter()
        s.roundtrip(msg)
        samples.append((time.perf_counter() - t0) * 1000.0)
    s.close()
    samples.sort()
    def pct(p):
        idx = min(len(samples) - 1, int(round(p * (len(samples) - 1))))
        return round(samples[idx], 2)
    return {"rounds": rounds, "p50_ms": pct(0.50), "p95_ms": pct(0.95),
            "p99_ms": pct(0.99), "max_ms": round(samples[-1], 2),
            "mean_ms": round(statistics.fmean(samples), 2)}


def bench_concurrency(host, port, n=CONCURRENCY, rounds=CONC_ROUNDS):
    sessions = [Session(host, port) for _ in range(n)]
    msg = b"C" * 512
    start = time.time()
    for _ in range(rounds):
        for s in sessions:
            s.roundtrip(msg)
    elapsed = time.time() - start
    for s in sessions:
        s.close()
    total_rt = n * rounds
    return {"connections": n, "roundtrips": total_rt,
            "seconds": round(elapsed, 3),
            "rtt_per_s": round(total_rt / elapsed, 2) if elapsed > 0 else 0.0}


def bench_udp(host, port, count=UDP_COUNT, size=UDP_SIZE):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(1.0)
    payload = b"U" * size
    delivered = 0
    rtts = []
    for i in range(count):
        try:
            sock.sendto(payload, (host, port))
            t0 = time.perf_counter()
            data, _ = sock.recvfrom(2048)
            if data:
                delivered += 1
                rtts.append((time.perf_counter() - t0) * 1000.0)
        except socket.timeout:
            continue
    sock.close()
    rtts.sort()
    def pct(p):
        if not rtts:
            return None
        idx = min(len(rtts) - 1, int(round(p * (len(rtts) - 1))))
        return round(rtts[idx], 2)
    return {"sent": count, "delivered": delivered,
            "loss_pct": round(100.0 * (count - delivered) / count, 2),
            "p50_ms": pct(0.50), "p95_ms": pct(0.95)}


def write_markdown(result, path):
    st = result["stages"]
    thr = st.get("tcp_throughput", {})
    lat = st.get("tcp_latency", {})
    con = st.get("tcp_concurrency", {})
    udp = st.get("udp_loss", {})
    env = result.get("environment", {})
    lines = [
        "# L6 network baseline",
        "",
        "Generated by `scripts/net_bench.py` on a TCG (no KVM) QEMU guest.",
        "The path under test is: host socket -> slirp -> virtio-net -> kernel",
        "TCP/UDP stack -> kernel echo server -> back.",
        "",
        "| stage | metric | value |",
        "|---|---|---|",
        "| TCP throughput | %d MiB echoed | %.3f MiB/s (%.2f s) |"
        % (env.get("mib", 0), thr.get("mib_per_s", 0), thr.get("seconds", 0)),
        "| TCP latency (64 B) | p50 / p95 / p99 | %.1f / %.1f / %.1f ms |"
        % (lat.get("p50_ms", 0), lat.get("p95_ms", 0), lat.get("p99_ms", 0)),
        "| TCP latency | max | %.1f ms |" % lat.get("max_ms", 0),
        "| TCP concurrency | %d sessions | %.1f roundtrips/s |"
        % (con.get("connections", 0), con.get("rtt_per_s", 0)),
        "| UDP | %d x %d B | %d delivered, %.1f%% loss, p95 %s ms |"
        % (udp.get("sent", 0), UDP_SIZE, udp.get("delivered", 0),
           udp.get("loss_pct", 0), udp.get("p95_ms")),
        "",
        "Environment: accel=%s, smp=%s, chunk=%d B."
        % (env.get("accel"), env.get("smp"), env.get("chunk", 0)),
        "",
        "Verdict: **%s**%s" % ("PASS" if result.get("ok") else "FAIL",
                               "" if result.get("ok")
                               else " - " + "; ".join(result.get("failures", []))),
        "",
    ]
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))


def main():
    global THROUGHPUT_MIB

    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", default="os.iso")
    ap.add_argument("--log", default="build/net_bench.log")
    ap.add_argument("--out", default="docs/evidence/L6-network-baseline.json")
    ap.add_argument("--boot-timeout", type=float, default=900.0)
    ap.add_argument("--tcp-port", type=int, default=5555)
    ap.add_argument("--udp-port", type=int, default=5556)
    ap.add_argument("--mib", type=int, default=THROUGHPUT_MIB)
    ap.add_argument("--md", default="", help="also write a Markdown summary")
    args = ap.parse_args()

    THROUGHPUT_MIB = args.mib

    os.makedirs(os.path.dirname(args.log) or ".", exist_ok=True)
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    if os.path.exists(args.log):
        os.unlink(args.log)

    cmd = [
        "qemu-system-x86_64", "-m", "512M", "-display", "none", "-no-reboot",
        "-smp", "1", "-cdrom", args.iso,
        "-serial", "file:%s" % args.log,
        "-device", "virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56",
        "-netdev", "user,id=n0,hostfwd=tcp:127.0.0.1:%d-:7,hostfwd=udp:127.0.0.1:%d-:7"
                   % (args.tcp_port, args.udp_port),
        "-accel", "tcg,thread=multi",
    ]
    print("QEMU:", " ".join(cmd))
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    result = {"environment": {"accel": "tcg", "smp": 1, "mib": args.mib,
                              "chunk": CHUNK},
              "stages": {}, "ok": False}
    try:
        if not wait_for_echo(args.log, args.boot_timeout):
            print("FAIL: the guest never started the echo service")
            result["error"] = "no echo banner"
            return 1

        print("guest echo service is up; measuring")
        for name, fn in (("tcp_throughput", lambda: bench_throughput("127.0.0.1", args.tcp_port)),
                         ("tcp_latency", lambda: bench_latency("127.0.0.1", args.tcp_port)),
                         ("tcp_concurrency", lambda: bench_concurrency("127.0.0.1", args.tcp_port)),
                         ("udp_loss", lambda: bench_udp("127.0.0.1", args.udp_port))):
            t0 = time.time()
            try:
                value = fn()
                value["wall_s"] = round(time.time() - t0, 2)
                result["stages"][name] = value
                print("  %-16s %s" % (name, json.dumps(value, sort_keys=True)))
            except Exception as exc:                     # noqa: BLE001
                result["stages"][name] = {"error": str(exc)}
                print("  %-16s ERROR %s" % (name, exc))

        # ---- verdict
        fails = []
        thr = result["stages"].get("tcp_throughput", {})
        if thr.get("mib_per_s", 0) < FLOOR_MBPS:
            fails.append("throughput %.3f MiB/s < floor %.3f" %
                         (thr.get("mib_per_s", 0), FLOOR_MBPS))
        lat = result["stages"].get("tcp_latency", {})
        if lat.get("p95_ms", 1e9) > FLOOR_RTT_P95_MS:
            fails.append("RTT p95 %.1f ms > ceiling %.1f" %
                         (lat.get("p95_ms", 1e9), FLOOR_RTT_P95_MS))
        conc = result["stages"].get("tcp_concurrency", {})
        if conc.get("connections") != CONCURRENCY:
            fails.append("concurrency stage did not complete")
        udp = result["stages"].get("udp_loss", {})
        delivered = udp.get("delivered", 0)
        if udp.get("sent", 0) and delivered / udp["sent"] < FLOOR_UDP_DELIVERED:
            fails.append("UDP delivered %d/%d < %.0f%%" %
                         (delivered, udp["sent"], FLOOR_UDP_DELIVERED * 100))

        result["ok"] = not fails
        result["failures"] = fails
        with open(args.out, "w", encoding="utf-8") as f:
            json.dump(result, f, indent=2, sort_keys=True)
            f.write("\n")
        if args.md:
            write_markdown(result, args.md)
            print("summary written to %s" % args.md)
        print("baseline written to %s" % args.out)
        if fails:
            print("RESULT: FAIL")
            for f_ in fails:
                print("  - %s" % f_)
            return 1
        print("RESULT: PASS")
        return 0
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:                              # noqa: BLE001
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
