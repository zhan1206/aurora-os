#!/usr/bin/env python3
"""normalize_eol.py — rewrite every tracked text file with LF line endings.

FIXED (v4.7.3): Windows checkouts and zip round-trips keep reintroducing
CRLF (the 2026-10-30 audit counted 88 such files), which breaks shell
scripts on Linux and leaks '\\r' into Makefile command lines.  This is the
one-shot fixer; scripts/check_eol.sh is the gate that keeps it fixed.
"""
import os
import subprocess
import sys

EXTS = {".c", ".h", ".S", ".s", ".ld", ".lds", ".md", ".sh", ".py",
        ".cfg", ".json", ".yml", ".yaml", ".txt"}
NAMES = {"Makefile", "Dockerfile", ".gitattributes", ".gitignore"}


def tracked_files():
    try:
        out = subprocess.run(["git", "ls-files"], capture_output=True,
                             text=True, check=True).stdout
        return [f for f in out.splitlines() if f]
    except Exception:
        files = []
        for dp, dns, fns in os.walk("."):
            dns[:] = [d for d in dns if d not in (".git", "build", "iso")]
            files += [os.path.join(dp, f)[2:] for f in fns]
        return files


def main():
    changed = 0
    for f in tracked_files():
        if os.path.splitext(f)[1] not in EXTS and os.path.basename(f) not in NAMES:
            continue
        if not os.path.isfile(f):
            continue
        data = open(f, "rb").read()
        if b"\r\n" in data:
            open(f, "wb").write(data.replace(b"\r\n", b"\n"))
            changed += 1
            print("normalized:", f)
    print("normalize_eol: %d file(s) rewritten" % changed)
    return 0


if __name__ == "__main__":
    sys.exit(main())
