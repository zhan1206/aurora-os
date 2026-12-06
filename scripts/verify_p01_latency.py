#!/usr/bin/env python3
"""verify_p01_latency.py - P0-1 系统调用延迟的端到端验收（自研，仅标准库）

背景
----
1.0 差距清单的 P0-1 是"每次系统调用固定损耗一个时钟节拍（约 10 ms）"：
`schedule()` 的兜底分支在"只有当前任务可运行"时把 CPU 交给 idle，idle 在
`sti; hlt` 上等下一个 tick 才切回来。v4.9.x 只在单核上修好；v4.10.0 把捷径
推广到所有 CPU，却加了 `!rq_has_runnable_other()` 门限——单核上 guest 内的
echo 服务常驻 READY，该门限恒为假，于是单核又退化成每个 syscall 等一个 tick
（第三方验收实测 -smp 1 从 190 cycles 涨到 31,596,845 cycles）。v4.10.1 去掉
该门限，改由"每 CPU 预算 + 每 16 次重键"保证公平与设备轮询。

这个脚本把那条验收标准变成本机可复跑的门禁：
  - 同一 ISO，分别以 -smp 1/2/4/8 启动；
  - 从串口登录 guest，跑 `exec /mstress bench 1000` 与 `exec /mstress pipe 300`；
  - 断言 `getpid` <= 1000 cycles/op（清单标准）、`pipe 300` 墙钟 < 1 s；
  - 断言启动横幅 `All Tests Passed (N executed, N recorded, 0 failed)`；
  - 断言正常启动/运行期间没有 `[PF] CR2=` 原始诊断噪音（P0-1 同批修复项）
    以及 panic / MCS LOCK PANIC。

用法（在仓库根目录，WSL + KVM 环境）：
    python3 scripts/verify_p01_latency.py                 # kvm, -smp 1,2,4,8
    python3 scripts/verify_p01_latency.py --accel tcg     # 无 KVM 时（慢）
    python3 scripts/verify_p01_latency.py --smp 1,2       # 只跑指定配置

关于已知的 TLB 抖动的处理（诚实记录）：
本仓库的 TLB shootdown 协议在 `-smp 4` 偶发命中 LIMITATIONS.md 记载的既有缺陷
（某个 AP 长时间不应答，发送方把 flush 重试 3 次、累计数秒）。它会让 `pipe 300`
的墙钟测量混入重试自旋时间，因此本脚本检测 "never acknowledged" 数量：
少量（1-2 次，随后恢复）记为 NOTE；达到风暴阈值时**重跑该配置**并在结果里
显式记一条 `known TLB wedge` NOTE，而不是把它当作 P0-1 失败或悄悄吞掉。
该抖动在 v4.10.0 基线与 v4.10.1 上都能复现（同为偶发），不是 P0-1 回归。

输出：`build/verify_p01/` 下的每配置原始串口日志 + summary.json；
退出码 0 仅当所有配置的所有断言通过（打印 RESULT: PASS/FAIL）。
"""
import argparse
import json
import os
import re
import select
import socket
import subprocess
import sys
import tempfile
import time

ANSI = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b[()][A-Za-z0-9]|\x1b[=>]|\r")
VERDICT = re.compile(r"All Tests Passed \((\d+) executed, (\d+) recorded, 0 failed\)")
BENCH_GETPID = re.compile(r"MSTRESS: bench getpid:.*?(\d+) cycles/op")
PROMPT = re.compile(r"guest@aurora:[^\r\n]*\$")
BAD_PATTERNS = (
    ("KERNEL PANIC", re.compile(r"KERNEL PANIC")),
    ("MCS LOCK PANIC", re.compile(r"MCS LOCK PANIC")),
    ("selftest failure", re.compile(r"Selftest FAILED|\[FAIL\]")),
    # v4.10.0 的 #PF 原始 COM1 诊断（正常 COW 缺页也会打印）必须被门控掉。
    ("raw #PF diagnostic noise", re.compile(r"\[PF\] CR2=")),
)

GETPID_MAX_CYCLES = 1000          # 清单标准：-smp 1/2/4/8 全部 <= 1,000 cycles
PIPE300_MAX_SECONDS = 1.0         # 清单标准：mstress pipe 300 < 1 s


def strip_ansi(data):
    text = ANSI.sub(b"", data).decode("utf-8", "replace")
    return text.replace("\r\n", "\n").replace("\r", "\n")


class SerialGuest:
    """QEMU + 串口 socket + 自动登录的最小驱动（不依赖 pty/expect）。"""

    def __init__(self, qemu, args, sock_path, log_path, boot_timeout,
                 cmd_timeout, accel):
        self.qemu = qemu
        self.args = args
        self.sock_path = sock_path
        self.log_path = log_path
        self.boot_timeout = boot_timeout
        self.cmd_timeout = cmd_timeout
        self.accel = accel
        self.proc = None
        self.sock = None
        self.buf = b""
        self.text = ""
        self.timed_out = False
        self._log = open(log_path, "w", encoding="utf-8", errors="replace")

    # -- lifecycle -----------------------------------------------------
    def start(self):
        if os.path.exists(self.sock_path):
            os.unlink(self.sock_path)
        argv = [self.qemu, "-m", "256M", "-no-reboot", "-display", "none",
                "-accel", self.accel, "-cpu", "max"] + list(self.args) + [
                    "-chardev", "socket,id=ser,path=%s,server=on,wait=off"
                    % self.sock_path,
                    "-serial", "chardev:ser"]
        self.proc = subprocess.Popen(argv, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.STDOUT)
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.sock_path)
                s.setblocking(False)
                self.sock = s
                return True
            except OSError:
                if self.proc.poll() is not None:
                    return False
                time.sleep(0.05)
        return False

    def stop(self):
        try:
            if self.proc and self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
        finally:
            try:
                if self.sock:
                    self.sock.close()
            except OSError:
                pass
            self._log.flush()
            self._log.close()

    # -- I/O -----------------------------------------------------------
    def _pump(self):
        if not self.sock:
            return
        while True:
            try:
                r, _, _ = select.select([self.sock], [], [], 0)
            except (OSError, ValueError):
                return
            if not r:
                return
            try:
                chunk = self.sock.recv(65536)
            except BlockingIOError:
                return
            if not chunk:
                return
            self.buf += chunk
            fresh = strip_ansi(chunk)
            self.text += fresh
            self._log.write(fresh)
            self._log.flush()

    def wait_for(self, pattern, timeout, label, start=0):
        """Wait for @pattern in text[start:]; return the match end offset or
        None.  The start offset matters: the shell prompt that finished the
        PREVIOUS command is already in the buffer, so matching it again would
        make the harness believe a command finished before it started."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            self._pump()
            m = pattern.search(self.text, start)
            if m:
                return m.end()
            if self.proc.poll() is not None:
                self.timed_out = True
                return None
            time.sleep(0.05)
        self.timed_out = True
        print("  [FAIL] %s: no match within %.0fs (%s)"
              % (label, timeout, pattern.pattern))
        return None

    def send_line(self, line):
        # 16550 FIFO 只有 16 字节，逐字符发送 + 小间隔是最稳的驱动方式。
        for ch in line + "\n":
            self.sock.sendall(ch.encode())
            time.sleep(0.0015)

    # -- harness steps --------------------------------------------------
    def login(self):
        end = self.wait_for(re.compile(r"Username:"), self.boot_timeout,
                            "login prompt")
        if end is None:
            return False
        self.send_line("guest")
        if self.wait_for(re.compile(r"Welcome,|guest@aurora"), 60.0,
                         "welcome banner", start=end) is None:
            return False
        return self.wait_for(PROMPT, 60.0, "shell prompt",
                             start=end) is not None

    def run_command(self, cmd, timeout):
        """Send one shell command, return (elapsed_seconds, chunk_text)."""
        started = time.time()
        offset = len(self.text)
        self.send_line(cmd)
        end = self.wait_for(re.compile(re.escape(cmd)), timeout,
                            "echo of %r" % cmd, start=offset)
        if end is None:
            return None, self.text[offset:]
        if self.wait_for(PROMPT, timeout, "prompt after %r" % cmd,
                         start=end) is None:
            return None, self.text[offset:]
        return time.time() - started, self.text[offset:]

    def read_all(self):
        self._pump()
        return self.text


def check_boot_text(name, text, expected_floor):
    """Validate the self-test verdict and the absence of fatal/diagnostic noise."""
    rows = []
    verdict = VERDICT.search(text)
    if not verdict:
        rows.append((name, "self-test verdict", "FAIL",
                     "no 'All Tests Passed' line"))
    else:
        executed = int(verdict.group(1))
        recorded = int(verdict.group(2))
        status = "OK" if executed >= expected_floor and recorded >= executed \
            else "FAIL"
        rows.append((name, "self-test verdict", status,
                     "%d executed / %d recorded (floor %d)"
                     % (executed, recorded, expected_floor)))
    for label, pattern in BAD_PATTERNS:
        hits = len(pattern.findall(text))
        rows.append((name, "no %s" % label, "OK" if hits == 0 else "FAIL",
                     "%d hit(s)" % hits))
    return rows


WEDGE_MIN_ACK_FAILURES = 3   # signature of the documented pre-existing TLB wedge


def run_config(args, smp, attempt):
    """Boot one configuration and run the two measured commands.

    Returns (rows, info).  info["ack_failures"] counts the boot log's
    "never acknowledged a full flush" lines: a few are the known transient
    TLB-shootdown timeouts documented in LIMITATIONS.md, but a storm of them
    means the pre-existing AP/TLB wedge hit this boot and the wall-clock pipe
    measurement includes seconds of flush retry spins (the kernel still runs
    correctly and the getpid number stays valid).  The caller retries the
    whole configuration when the storm signature appears, and records that
    retry instead of hiding it.
    """
    floor = 307 if smp == 1 else 309
    tag = "bios_smp%d" % smp
    suffix = "" if attempt == 1 else "_attempt%d" % attempt
    log_path = os.path.join(args.log_dir, "bench_%s%s.log" % (tag, suffix))
    sock_path = os.path.join(tempfile.gettempdir(),
                             "aurora_p01_%d_%d_%d.sock"
                             % (os.getpid(), smp, attempt))
    print("\n--- %s (attempt %d) ---" % (tag, attempt))
    guest = SerialGuest(args.qemu, ["-smp", str(smp), "-cdrom", args.iso],
                        sock_path, log_path, args.boot_timeout,
                        args.cmd_timeout, args.accel)
    rows = []
    started = time.time()
    bench_ok = False
    getpid = pipe300 = None
    boot_text = ""
    try:
        if not guest.start():
            rows.append((tag, "boot", "FAIL", "QEMU did not start"))
            return rows, {"tag": tag, "smp": smp, "accel": args.accel,
                          "ack_failures": 0, "boot_log": log_path}
        if not guest.login():
            rows.append((tag, "login", "FAIL",
                         "could not reach the guest shell"))
            return rows, {"tag": tag, "smp": smp, "accel": args.accel,
                          "ack_failures": 0, "boot_log": log_path}
        # 1) latency micro-benchmark in user space.  The guest console is a
        # polled 16550: under SMP load a burst of user output can be dropped
        # on the wire, so retry the (idempotent) benchmark when the
        # measurement line is missing and report the attempt count.
        for bench_try in range(1, 4):
            elapsed, chunk = guest.run_command("exec /mstress bench 1000",
                                               args.cmd_timeout)
            m = BENCH_GETPID.search(chunk)
            if m is not None:
                getpid = int(m.group(1))
                break
            print("  [note] bench output incomplete (attempt %d), retrying"
                  % bench_try)
        if getpid is None:
            rows.append((tag, "mstress bench", "FAIL",
                         "no getpid measurement printed in 3 attempts"))
        else:
            ok = getpid <= GETPID_MAX_CYCLES
            rows.append((tag, "getpid cycles/op", "OK" if ok else "FAIL",
                         "%d (<= %d)" % (getpid, GETPID_MAX_CYCLES)))
        # 2) the exact command from the 1.0 checklist, timed on the harness
        for pipe_try in range(1, 4):
            elapsed, chunk = guest.run_command("exec /mstress pipe 300",
                                               args.cmd_timeout)
            if elapsed is not None and "MSTRESS: pipe OK (300/300" in chunk:
                pipe300 = elapsed
                break
            print("  [note] pipe output incomplete (attempt %d), retrying"
                  % pipe_try)
        if pipe300 is None:
            rows.append((tag, "mstress pipe 300", "FAIL",
                         "program did not report 300/300 (or no prompt)"))
        else:
            ok = pipe300 < PIPE300_MAX_SECONDS
            rows.append((tag, "pipe 300 wall time",
                         "OK" if ok else "FAIL",
                         "%.3f s (< %.1f s)"
                         % (pipe300, PIPE300_MAX_SECONDS)))
        bench_ok = (getpid is not None and pipe300 is not None
                    and getpid <= GETPID_MAX_CYCLES
                    and pipe300 < PIPE300_MAX_SECONDS)
    finally:
        boot_text = guest.read_all()
        guest.stop()

    rows.extend(check_boot_text(tag, boot_text, floor))
    rows.append((tag, "boot wall time", "OK" if bench_ok else "FAIL",
                 "%.1f s" % (time.time() - started)))
    ack_failures = boot_text.count("never acknowledged")
    if 0 < ack_failures < WEDGE_MIN_ACK_FAILURES:
        # One transient timeout is the documented normal case in this tree;
        # the boot recovered (later shootdowns acked), so it is a note only.
        rows.append((tag, "TLB transient timeout", "NOTE",
                     "%d shootdown(s) recovered after the full-flush retry"
                     % ack_failures))
    info = {
        "tag": tag,
        "smp": smp,
        "accel": args.accel,
        "getpid_cycles_per_op": getpid,
        "getpid_limit": GETPID_MAX_CYCLES,
        "pipe300_seconds": None if pipe300 is None else round(pipe300, 4),
        "pipe300_limit_seconds": PIPE300_MAX_SECONDS,
        "ack_failures": ack_failures,
        "boot_log": log_path,
    }
    return rows, info


def main():
    ap = argparse.ArgumentParser(
        description="P0-1 syscall latency acceptance (self-built harness)",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--smp", default="1,2,4,8",
                    help="comma separated QEMU -smp values (default 1,2,4,8)")
    ap.add_argument("--accel", default=os.environ.get("AURORA_ACCEL", "kvm"),
                    help="QEMU accelerator (default kvm; use tcg without KVM)")
    ap.add_argument("--iso", default="os.iso", help="ISO image (default os.iso)")
    ap.add_argument("--qemu", default="qemu-system-x86_64")
    ap.add_argument("--boot-timeout", type=float, default=300.0)
    ap.add_argument("--cmd-timeout", type=float, default=180.0)
    ap.add_argument("--config-retries", type=int, default=2,
                    help="retries per configuration when the documented "
                         "pre-existing TLB wedge invalidates the wall clock")
    ap.add_argument("--log-dir", default="build/verify_p01")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    os.chdir(root)
    if not os.path.isfile(args.iso):
        print("ERROR: %s not found - run `make iso` first" % args.iso)
        return 2
    os.makedirs(args.log_dir, exist_ok=True)

    smps = [int(x) for x in args.smp.split(",") if x.strip()]
    print("=== P0-1 syscall latency acceptance (accel=%s, iso=%s) ==="
          % (args.accel, args.iso))
    print("    thresholds: getpid <= %d cycles/op, pipe 300 < %.1f s, "
          "-smp %s" % (GETPID_MAX_CYCLES, PIPE300_MAX_SECONDS,
                       "/".join(str(s) for s in smps)))

    rows = []
    per_config = {}
    max_attempts = args.config_retries + 1
    for smp in smps:
        attempts = 0
        info = {}
        result_rows = []
        while attempts < max_attempts:
            attempts += 1
            result_rows, info = run_config(args, smp, attempts)
            if info.get("ack_failures", 0) >= WEDGE_MIN_ACK_FAILURES:
                if attempts < max_attempts:
                    print("  [note] pre-existing TLB wedge signature (%d "
                          "unacked full flush(es)) invalidates the wall "
                          "clock; retrying this configuration (%d/%d)"
                          % (info["ack_failures"], attempts, max_attempts))
                    rows.append((info["tag"], "known TLB wedge", "NOTE",
                                 "%d unacked full flush(es) - configuration "
                                 "retried; see LIMITATIONS.md (TLB shootdown)"
                                 % info["ack_failures"]))
                    continue
                rows.append((info["tag"], "known TLB wedge", "FAIL",
                             "%d unacked full flush(es) in every attempt; "
                             "cannot time this configuration on this host"
                             % info["ack_failures"]))
            break
        info["attempts"] = attempts
        rows.extend(result_rows)
        per_config[info["tag"]] = info

    failed = [r for r in rows if r[2] == "FAIL"]
    print("\n%-14s %-24s %-6s %s" % ("CONFIG", "CHECK", "STATUS", "DETAIL"))
    for name, check, status, detail in rows:
        print("%-14s %-24s %-6s %s" % (name, check, status, detail))

    summary = {
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "accel": args.accel,
        "configs": per_config,
        "checks": [{"config": n, "check": c, "status": s, "detail": d}
                   for n, c, s, d in rows],
        "result": "PASS" if not failed else "FAIL",
    }
    out = os.path.join(args.log_dir, "summary.json")
    with open(out, "w", encoding="utf-8") as fh:
        json.dump(summary, fh, ensure_ascii=False, indent=2)
    print("\nsummary: %s" % out)

    if failed:
        print("\nRESULT: FAIL (%d check(s) failed)" % len(failed))
        return 1
    print("\nRESULT: PASS (P0-1: -smp %s all within the 1.0 thresholds)"
          % "/".join(str(s) for s in smps))
    return 0


if __name__ == "__main__":
    sys.exit(main())
