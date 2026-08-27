#!/bin/bash
# Interactive userspace-shell verification over a serial terminal.
# Drives QEMU stdin through a FIFO after the boot marker appears.
# FIXED (v4.5.1): P2-17 — derive the root from the script location
# instead of the hardcoded /mnt/d/自制操作系统.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

LOG=build/qemu_shell_test.log
rm -f "$LOG" /tmp/aurora_in
mkfifo /tmp/aurora_in

timeout 240 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
    < /tmp/aurora_in > "$LOG" 2>&1 &
QEMU_PID=$!

(
  exec 3> /tmp/aurora_in     # keep the fifo open for writing
  # Wait for the selftest completion marker
  for i in $(seq 1 240); do
    grep -q "All Tests Passed" "$LOG" 2>/dev/null && break
    sleep 1
  done
  sleep 10                    # let the kernel shell task reach its prompt
  send() { printf '%s\n' "$1" >&3; sleep 3; }

  send "guest"          # kernel shell login (accepts guest/root)
  send "exec /shell"
  send "help"
  send "hello"
  send "pwd"
  send "ls /"
  send "uname"
  send "date"
  send "sysinfo"
  send "mem"
  send "cat /hello.txt"
  send "wc /hello.txt"
  send "touch /tmp/xyz"
  send "ls /tmp"
  send "rm /tmp/xyz"
  send "ls /tmp"
  send "mkdir /tmp/newdir"
  send "cd /tmp"
  send "pwd"
  send "cd /"
  send "fork"
  send "getpgid"
  send "exit"
  sleep 5
  send "ls /"
  # P0-6: dynamic linking — exec /dynhello exercises PT_INTERP: the
  # kernel loads /ld.so, ld.so maps /libdyn.so, relocates both and
  # lazily binds dyn_greet through the PLT.
  send "exec /dynhello"
  sleep 3
  # P3-22: end-to-end syscall test from ring 3.
  send "exec /syscall_test"
  sleep 3
  exec 3>&-
) &
WRITER_PID=$!

wait $QEMU_PID
kill $WRITER_PID 2>/dev/null
rm -f /tmp/aurora_in

echo "=== 用户态 shell 验证标记 ==="
grep -E "AuroraOS Userspace Shell|Hello from userspace shell|AuroraOS |20[0-9][0-9]-|totalram|MemTotal|This is a ramfs file|lines  .*words|touch: created|Exiting with code|PID=.*PPID|dynhello: dynamic link|linked against|SYSCALL-TEST" "$LOG" | head -60
echo "=== 故障检查 ==="
grep -cE "Page fault|panic|PANIC" "$LOG" || true
