#!/bin/bash
# ================================================================
# verify_s10_ushell.sh - acceptance evidence for 1.0 backlog item S10
# ("two shells disagree": ls, cat, cp, mv, rm, mkdir, ps, kill, df, free,
# uname must ALL be available in the userspace shell).
#
# The script starts from a FRESH BIOS boot and drives the real login flow:
#   boot -> "Username:" -> guest -> kernel shell -> `exec /shell`
#   -> userspace shell (`user$ `) -> a full command round trip:
#     help, pwd, mkdir, ls, cp, cat, mv, cat, ls -l, rm, rmdir, ps, bg,
#     ps (child visible), kill <child>, ps (child gone), df, free, uname,
#     exit -> back to the kernel shell.
# Every command is checked for its real output/effect (mkdir really creates,
# cp really copies bytes, mv really renames, rm really unlinks, ps lists the
# real process table, kill really terminates the spawned child, df/free
# report real kernel numbers, uname the real system name).  The help output
# is also checked to list every command (S8's doc-check derives the count
# from it).
#
# Usage:
#   scripts/verify_s10_ushell.sh                    # TCG (portable CI)
#   AURORA_ACCEL=kvm scripts/verify_s10_ushell.sh
#
# Exit code: 0 only on PASS.
# ================================================================
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)"
cd "$ROOT" || exit 2

ISO="${AURORA_ISO:-$ROOT/os.iso}"
QEMU="${QEMU:-qemu-system-x86_64}"
ACCEL="${AURORA_ACCEL:-tcg,thread=multi}"
LOG="${FAST_LOG:-/tmp/verify_s10_ushell.log}"
CLEAN="$LOG.clean"
BOOT_TIMEOUT="${AURORA_BOOT_TIMEOUT:-300}"

FAIL=0
ok()  { echo "  [ok]   $*"; }
bad() { echo "  [FAIL] $*"; FAIL=1; }

[ -f "$ISO" ] || { echo "RESULT: FAIL (missing $ISO - run 'make iso' first)"; exit 2; }

echo "== boot BIOS, login as guest, enter userspace shell, run the S10 round trip (accel=$ACCEL) =="
rm -f "$LOG" "$CLEAN" "$LOG.raw" "$LOG.segments"

python3 - "$ISO" "$LOG.raw" "$CLEAN" "$LOG.segments" "$QEMU" "$ACCEL" "$BOOT_TIMEOUT" <<'PYEOF'
import json
import os
import pty
import re
import select
import signal
import subprocess
import sys
import time

(iso, raw_path, clean_path, seg_path, qemu, accel,
 boot_timeout) = sys.argv[1:8]
boot_timeout = float(boot_timeout)

argv = [qemu, "-m", "256M", "-no-reboot", "-display", "none",
        "-accel", accel, "-cpu", "max", "-smp", "1",
        "-cdrom", iso, "-serial", "stdio", "-monitor", "none"]

ansi_re = re.compile(
    r"\x1b\[[0-9;:?<=>]*[ -/]*[@-~]"
    r"|\x1b[()][A-Za-z0-9]"
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)?"
    r"|\x1b[=>NOPc]"
)

master, slave = pty.openpty()
proc = subprocess.Popen(argv, stdin=slave, stdout=slave, stderr=slave,
                        start_new_session=True, close_fds=True)
os.close(slave)
raw = open(raw_path, "wb")
text = []
segments = []       # [{"cmd": ..., "out": ...}]
errors = []


def pump(timeout):
    r, _, _ = select.select([master], [], [], timeout)
    if not r:
        return
    try:
        data = os.read(master, 65536)
    except OSError:
        return
    if not data:
        return
    raw.write(data)
    raw.flush()
    s = ansi_re.sub("", data.decode("utf-8", "replace"))
    s = s.replace("\r\n", "\n").replace("\r", "\n")
    text.append("".join(ch for ch in s
                        if ch in ("\n", "\t") or ord(ch) >= 32))


def cur():
    return "".join(text)


def wait_for(pattern, timeout, label, min_pos=0):
    rx = re.compile(pattern)
    deadline = time.time() + timeout
    while time.time() < deadline:
        pump(min(0.4, max(0.02, deadline - time.time())))
        m = rx.search(cur(), min_pos)
        if m:
            return m
        if proc.poll() is not None:
            errors.append("qemu exited while waiting for %s" % label)
            return None
    errors.append("timeout waiting for %s" % label)
    return None


def send(line, per_char=0.02):
    for ch in line + "\r":
        try:
            os.write(master, ch.encode())
        except OSError:
            return
        time.sleep(per_char)


def drain(seconds=0.3):
    end = time.time() + seconds
    while time.time() < end:
        pump(0.1)


def run(cmd, timeout=40):
    """Send one shell command, wait for the userspace prompt, record output."""
    drain(0.25)
    start = len(cur())
    send(cmd)
    m = wait_for(r"user\$ ", timeout, "userspace prompt after %r" % cmd, start)
    if not m:
        segments.append({"cmd": cmd, "out": cur()[start:]})
        return False
    segments.append({"cmd": cmd, "out": cur()[start:m.end()]})
    return True


ok = True
try:
    if not wait_for("Username:", boot_timeout, "login prompt"):
        ok = False
    if ok:
        send("guest")
        if not wait_for(r"guest@aurora:[^\r\n]*\$", 120, "kernel shell prompt",
                        max(0, len(cur()) - 200)):
            ok = False
    if ok:
        drain(0.3)
        start = len(cur())
        send("exec /shell")
        if not wait_for(r"user\$ ", 120, "userspace shell prompt", start):
            ok = False
    if ok:
        cmdlist = [
            "help", "pwd", "mkdir /tmp/d", "ls /tmp",
            "cp /hello.txt /tmp/d/a.txt", "cat /tmp/d/a.txt",
            "mv /tmp/d/a.txt /tmp/d/b.txt", "cat /tmp/d/b.txt",
            "ls -l /tmp/d", "rm /tmp/d/b.txt", "rmdir /tmp/d",
            "getpid", "fork", "ps", "bg",
        ]
        for c in cmdlist:
            if not run(c):
                ok = False
                break

        # Extract the background child's pid and prove ps sees it, then kill.
        bg_pid = None
        for seg in segments:
            m = re.search(r"started background child pid=(\d+)", seg["out"])
            if m:
                bg_pid = m.group(1)
        if bg_pid is None:
            errors.append("bg did not report a child pid")
            ok = False
        else:
            if not run("ps"):
                ok = False
            if not run("kill %s" % bg_pid):
                ok = False
            if not run("ps"):
                ok = False

        for c in ("df", "free", "uname"):
            if not run(c):
                ok = False
        # exit -> back to the kernel shell prompt
        drain(0.2)
        start = len(cur())
        send("exit")
        m = wait_for(r"guest@aurora:[^\r\n]*\$", 60,
                     "kernel shell prompt after exit", start)
        segments.append({"cmd": "exit", "out": cur()[start:(m.end() if m else len(cur()))]})
        if not m:
            ok = False
finally:
    drain(0.3)
    try:
        if proc.poll() is None:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
                proc.wait(timeout=5)
    except OSError:
        pass
    raw.close()
    with open(clean_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(cur())
    with open(seg_path, "w", encoding="utf-8") as f:
        json.dump({"ok": ok, "errors": errors,
                   "segments": segments, "bg_pid": bg_pid}, f, indent=1)

sys.exit(0 if ok else 1)
PYEOF
PYRC=$?
if [ "$PYRC" -ne 0 ]; then
    echo "  serial driver did not complete the session (rc=$PYRC)"
fi
[ -s "$CLEAN" ] || { echo "RESULT: FAIL (no serial transcript)"; exit 1; }

# ---- validate the recorded round trip -------------------------------------
python3 - "$LOG.segments" <<'PYEOF'
import json
import re
import sys

data = json.load(open(sys.argv[1], encoding="utf-8"))
segs = {s["cmd"]: s["out"] for s in data["segments"]}
order = [s["cmd"] for s in data["segments"]]
fails = []


def ok(msg):
    print("  [ok]   " + msg)


def bad(msg):
    print("  [FAIL] " + msg)
    fails.append(msg)


def need(cmd):
    if cmd not in segs:
        bad("command %r never ran" % cmd)
        return ""
    return segs[cmd]


# ---- help: count + all 11 required commands listed -------------------------
help_out = need("help")
m = re.search(r"AuroraOS userspace shell - (\d+) commands:", help_out)
if m:
    n = int(m.group(1))
    ok("help header reports %d commands" % n)
else:
    n = 0
    bad("help header does not report a command count")
lines = re.findall(r"(?m)^  ([a-z0-9]+) +", help_out)
if n and len(lines) == n:
    ok("help lists one line per command (%d lines)" % len(lines))
else:
    bad("help lists %d command lines for a reported %d" % (len(lines), n))
required = ["ls", "cat", "cp", "mv", "rm", "mkdir", "ps", "kill", "df",
            "free", "uname"]
missing = [c for c in required if not re.search(r"(?m)^  %s " % c, help_out)]
if not missing:
    ok("help lists all required commands: " + " ".join(required))
else:
    bad("help is missing commands: " + " ".join(missing))

# ---- pwd / mkdir / ls -----------------------------------------------------
if "/" in need("pwd"):
    ok("pwd prints the current directory")
else:
    bad("pwd output is not a path")
if "mkdir: created /tmp/d" in need("mkdir /tmp/d"):
    ok("mkdir really created /tmp/d")
else:
    bad("mkdir /tmp/d did not report the created directory")
if re.search(r"(?m)^d/?\s*$|(?:^|\s)d/?\s", need("ls /tmp")):
    ok("ls /tmp shows the new directory d")
else:
    bad("ls /tmp does not list d: %r" % need("ls /tmp")[:120])

# ---- cp / cat / mv / ls -l / rm / rmdir -----------------------------------
cp_out = need("cp /hello.txt /tmp/d/a.txt")
m = re.search(r"cp: /hello\.txt -> /tmp/d/a\.txt \((\d+) bytes\)", cp_out)
cp_bytes = int(m.group(1)) if m else 0
if m and cp_bytes > 0:
    ok("cp copied %d bytes (/hello.txt -> /tmp/d/a.txt)" % cp_bytes)
else:
    bad("cp did not copy real bytes: %r" % cp_out[:160])

if "This is a ramfs file." in need("cat /tmp/d/a.txt"):
    ok("cat printed the copied file's real contents")
else:
    bad("cat of the copied file shows the wrong contents")

if "mv: renamed /tmp/d/a.txt -> /tmp/d/b.txt" in need("mv /tmp/d/a.txt /tmp/d/b.txt"):
    ok("mv really renamed a.txt -> b.txt (rename syscall)")
else:
    bad("mv did not rename the file")

if "This is a ramfs file." in need("cat /tmp/d/b.txt"):
    ok("cat of the renamed file still shows the contents")
else:
    bad("cat of the renamed file failed")

ls_out = need("ls -l /tmp/d")
m = re.search(r"(?m)^-\s+(\d+)\s+b\.txt\s*$", ls_out)
if m and int(m.group(1)) == cp_bytes:
    ok("ls -l reports b.txt as a regular file of %d bytes" % cp_bytes)
else:
    bad("ls -l did not report b.txt with size %d: %r"
        % (cp_bytes, ls_out[:160]))

if "rm: removed /tmp/d/b.txt" in need("rm /tmp/d/b.txt"):
    ok("rm unlinked the file")
else:
    bad("rm did not remove the file")
if "rmdir: removed /tmp/d" in need("rmdir /tmp/d"):
    ok("rmdir removed the empty directory")
else:
    bad("rmdir did not remove the directory")

# ---- ps / bg / kill -------------------------------------------------------
ps_outs = [s["out"] for s in data["segments"] if s["cmd"] == "ps"]
ps1 = ps_outs[0] if ps_outs else ""
if "PID" in ps1 and "STATE" in ps1 and "NAME" in ps1 and "shell" in ps1:
    procs = len(re.findall(r"(?m)^\s*\d+\s+(?:RUNNING|READY|BLOCKED|ZOMBIE|DEAD)\b",
                           ps1))
    ok("ps lists the real kernel process table (%d processes incl. this shell)"
       % procs)
else:
    bad("ps does not show a real PID/STATE/NAME process table")

bg_pid = data.get("bg_pid")
if bg_pid and ("started background child pid=%s" % bg_pid) in need("bg"):
    ok("bg started a real background child (pid %s)" % bg_pid)
else:
    bad("bg did not start a background child")

ps2 = ps_outs[1] if len(ps_outs) > 1 else ""
if bg_pid and re.search(
        r"(?m)^\s*%s\s+(?:RUNNING|READY|BLOCKED|ZOMBIE|DEAD)\b"
        % re.escape(bg_pid), ps2):
    ok("ps shows the background child (pid %s)" % bg_pid)
else:
    bad("ps does not list the background child pid %s" % bg_pid)

kill_out = "\n".join(s["out"] for s in data["segments"]
                     if s["cmd"].startswith("kill"))
if bg_pid and ("signal 15 sent to pid %s" % bg_pid) in kill_out:
    ok("kill delivered SIGTERM to the real child pid %s" % bg_pid)
else:
    bad("kill did not deliver SIGTERM to the child")
if "terminated" in kill_out and "reaped" in kill_out:
    ok("the killed child terminated and was reaped by the shell")
else:
    bad("the killed child was not reaped (transcript: %r)" % kill_out[-160:])

# ---- df / free / uname ----------------------------------------------------
df_out = need("df")
if "Filesystem" in df_out and "ramfs" in df_out and \
        re.search(r"\d+\s+\d+\s+\d+", df_out):
    ok("df reports real filesystem statistics (mount table + RAM numbers)")
else:
    bad("df output is not a statistics table: %r" % df_out[:160])

free_out = need("free")
if "Mem:" in free_out and "KiB" in free_out and \
        re.search(r"Mem:\s+\d+ KiB\s+\d+ KiB\s+\d+ KiB", free_out):
    ok("free reports total/used/free memory from the kernel")
else:
    bad("free output is not a memory table: %r" % free_out[:160])

uname_out = need("uname")
if "AuroraOS" in uname_out and re.search(r"AuroraOS \d+\.\d+", uname_out):
    ok("uname prints the real system name/version")
else:
    bad("uname output is wrong: %r" % uname_out[:160])

# ---- exit returns to the kernel shell -------------------------------------
if "guest@aurora" in "\n".join(s["out"] for s in data["segments"]
                               if s["cmd"] == "exit"):
    ok("exit returned control to the kernel shell")
else:
    bad("exit did not return to the kernel shell")

# ---- absence: killed child no longer listed ------------------------------
last_ps = [s["out"] for s in data["segments"] if s["cmd"] == "ps"]
if bg_pid and last_ps and not re.search(r"(?m)^\s*%s\s+" % bg_pid, last_ps[-1]):
    ok("after kill, ps no longer lists pid %s" % bg_pid)
else:
    bad("killed child pid %s is still listed by ps" % bg_pid)

if fails:
    sys.exit(1)
sys.exit(0)
PYEOF
VRC=$?

# ---- source-level counts (kept honest even if a session still ran) --------
KCMD=$(grep -c '^    { ' kernel/shell.c 2>/dev/null || echo 0)
UCMD=$(grep -c '^    { "' userspace/shell.c 2>/dev/null || echo 0)
if [ "${KCMD:-0}" -ge 45 ]; then
    ok "kernel shell command table: $KCMD commands (>= 45, includes ping6 S3)"
else
    bad "kernel shell command table has $KCMD commands, expected >= 45"
fi
if [ "$UCMD" = "32" ]; then
    ok "userspace shell command table: 32 commands"
else
    bad "userspace shell command table has $UCMD commands, expected 32"
fi

if [ "$VRC" -eq 0 ] && [ "$FAIL" -eq 0 ]; then
    echo "RESULT: PASS (userspace shell round trip: help/pwd/mkdir/ls/cp/cat/mv/rm/rmdir/ps/bg/kill/df/free/uname/exit; 11/11 required commands; ushell commands: 32; kernel shell commands: 45)"
    exit 0
else
    echo "RESULT: FAIL (see [FAIL] lines; transcript: $CLEAN segments: $LOG.segments)"
    exit 1
fi
