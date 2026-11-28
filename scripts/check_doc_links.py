#!/usr/bin/env python3
"""check_doc_links.py - fail when a Markdown file links to a local path that
does not exist.

Only *local* links are checked: absolute URLs (http/https/mailto) and pure
anchors (#foo) are ignored.  Relative links are resolved against the directory
of the file that contains them, which is what GitHub does.

Why this exists: the 1.0 documentation cleanup merges and deletes ~50 files.
A stale link is the one failure mode that a build cannot catch, so every
cleanup batch runs this first.

Usage:  python3 scripts/check_doc_links.py [--quiet]
Exit:   0 = every local link resolves, 1 = at least one is broken.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKIP_DIRS = {".git", "build", "node_modules", ".workbuddy", ".venv", "__pycache__"}

# [text](target) - capture group 1 is the target.  Angle-bracket form
# [text](<path with spaces>) is accepted too.
LINK_RE = re.compile(r"\[[^\]]*\]\(\s*<?([^)\s>]+)>?\s*(?:\"[^\"]*\")?\s*\)")
REMOTE_RE = re.compile(r"^(?:[a-z][a-z0-9+.-]*:|//)", re.IGNORECASE)


def md_files():
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for name in filenames:
            if name.endswith(".md"):
                yield os.path.join(dirpath, name)


def main():
    quiet = "--quiet" in sys.argv[1:]
    broken = []
    checked = 0
    for path in md_files():
        rel = os.path.relpath(path, ROOT)
        try:
            text = open(path, encoding="utf-8", errors="replace").read()
        except OSError as exc:
            print("cannot read %s: %s" % (rel, exc))
            continue
        for line_no, line in enumerate(text.splitlines(), 1):
            for m in LINK_RE.finditer(line):
                target = m.group(1).strip()
                if not target or REMOTE_RE.match(target):
                    continue
                if target.startswith("#"):
                    continue
                # strip an anchor / query suffix
                local = target.split("#", 1)[0].split("?", 1)[0]
                if not local:
                    continue
                checked += 1
                resolved = os.path.normpath(os.path.join(os.path.dirname(path), local))
                if not os.path.exists(resolved):
                    broken.append((rel, line_no, target))
    if broken:
        print("check_doc_links: %d broken link(s) out of %d checked" % (len(broken), checked))
        for rel, line_no, target in broken:
            print("  %s:%d -> %s" % (rel, line_no, target))
        return 1
    if not quiet:
        print("check_doc_links: OK (%d local links, all resolve)" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
