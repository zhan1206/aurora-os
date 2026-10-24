#!/usr/bin/env python3
"""打印真正长 M 跑段的原始上下文（含 marker 去除后的可读文本）"""
import re, sys
from pathlib import Path

# FIXED (v4.6.0): RPT-§16.3 — derive the default log path from the repo.
ROOT = Path(__file__).resolve().parent.parent
path = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "dbg_run.log")
data = open(path, "rb").read().decode("utf-8", "replace")

runs = [(m.start(), m.end() - m.start()) for m in re.finditer(r"M{15,}", data)]
print(f"size={len(data)} runs>=15: {len(runs)}")

# 清洗：去掉 marker
clean = re.sub(r"\n?<</?M-CALLER[^>]*>>\n?", "\n", data)

for i, (o, l) in enumerate(runs[:4]):
    print(f"\n########## run{i} off={o} len={l}")
    print("--- raw window (±200) ---")
    print(repr(data[max(0,o-200):o+l+200]))

print("\n\n=========== 清洗后文本（4000..14000）===========")
print(clean[4000:14000])