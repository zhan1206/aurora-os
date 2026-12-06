#!/usr/bin/env python3
"""
check_syscall_abi.py - keep the two syscall-number headers honest.

AuroraOS has two names for the same ABI surface:

  kernel/syscall.h              SYS_READ = 0   (uppercase enum, the dispatch
                                               table compiles against these)
  kernel/include/syscall_numbers.h
                                SYS_read 0     (lowercase macros, userspace)

They are the same numbers by contract, but nothing enforced that contract.
In v4.9.3 the lowercase header still declared SYS_pause(34), SYS_sendmsg(46)
and SYS_recvmsg(47) while the kernel dispatched nice(34), send(46) and
recv(47) at those numbers: a userspace call compiled cleanly and silently
executed a different syscall.

This checker fails when:
  1. the same logical name has different values in the two headers;
  2. one number is claimed by two unrelated logical names, except for the
     aliases listed in ALLOWED_ALIASES (same semantics, Linux vs Aurora
     spelling).

Exit code 0 = consistent, 1 = drift.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KERNEL_H = ROOT / "kernel" / "syscall.h"
USER_H = ROOT / "kernel" / "include" / "syscall_numbers.h"

# Pairs that legitimately share a number: the kernel implements one behaviour
# and both spellings (Linux's rt_* / wait4 names, Aurora's plain names) refer
# to it.
ALLOWED_ALIASES = {
    13: {"SIGACTION", "RT_SIGACTION"},
    14: {"SIGPROCMASK", "RT_SIGPROCMASK"},
    15: {"SIGRETURN", "RT_SIGRETURN"},
    61: {"WAITPID", "WAIT4"},
}


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def parse_enum(text: str) -> dict:
    out = {}
    for m in re.finditer(r"\bSYS_([A-Za-z0-9_]+)\s*=\s*([0-9]+)", text):
        out[m.group(1).upper()] = int(m.group(2))
    return out


def parse_defines(text: str) -> dict:
    out = {}
    for m in re.finditer(r"#define\s+SYS_([A-Za-z0-9_]+)\s+([0-9]+)", text):
        out[m.group(1).upper()] = int(m.group(2))
    return out


def main() -> int:
    if not KERNEL_H.exists() or not USER_H.exists():
        print("check_syscall_abi: missing header(s)", file=sys.stderr)
        return 1

    kernel = parse_enum(strip_comments(KERNEL_H.read_text(encoding="utf-8", errors="replace")))
    user = parse_defines(strip_comments(USER_H.read_text(encoding="utf-8", errors="replace")))

    problems = []

    # Rule 1: same name must mean the same number.
    for name in sorted(set(kernel) & set(user)):
        if kernel[name] != user[name]:
            problems.append(
                f"name SYS_{name.lower()}: kernel={kernel[name]} numbers.h={user[name]}"
            )

    # Rule 2: one number, one meaning.
    by_number = {}
    for name, num in kernel.items():
        by_number.setdefault(num, set()).add(name)
    for name, num in user.items():
        by_number.setdefault(num, set()).add(name)
    for num, names in sorted(by_number.items()):
        uniq = {n.upper() for n in names}
        if len(uniq) < 2:
            continue
        if num in ALLOWED_ALIASES and uniq <= ALLOWED_ALIASES[num]:
            continue
        problems.append(f"number {num}: claimed by unrelated names {sorted(uniq)}")

    if problems:
        print(f"check_syscall_abi: {len(problems)} problem(s)", file=sys.stderr)
        for p in problems:
            print(f"  {p}", file=sys.stderr)
        return 1

    print(
        f"check_syscall_abi: OK "
        f"({len(set(kernel) & set(user))} shared names, {len(by_number)} numbers)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
