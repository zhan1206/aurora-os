#!/usr/bin/env python3
"""展示 M 跑段的上下文，判断 console_write 收到的字符串内容"""
import re, sys
from pathlib import Path

# FIXED (v4.6.0): RPT-§16.3 — derive the default log path from the repo.
ROOT = Path(__file__).resolve().parent.parent
path = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "dbg_run.log")
data = open(path, "rb").read().decode("utf-8", "replace")
print(f"size={len(data)}")

runs = [(m.start(), m.end() - m.start(), data[m.start():m.end()]) for m in re.finditer(r"M{15,}", data)]
print(f"M-runs>=15: {len(runs)}")
for i, (o, l, txt) in enumerate(runs[:8]):
    # 统计跑段中出现过的非 M 字符
    others = sorted(set(ch for ch in txt if ch != 'M'))
    print(f"--- run{i} off={o} len={l} others={others!r}")
    print(f"    before: {data[max(0,o-140):o][-140:]!r}")

# 也统计整个文件里 M 的占比与相邻字符分布
from collections import Counter
c = Counter(data)
top = c.most_common(8)
print("top chars:", [(repr(k), v) for k, v in top])