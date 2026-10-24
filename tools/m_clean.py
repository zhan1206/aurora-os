#!/usr/bin/env python3
"""去掉 M 刷屏后，展示日志的其余内容，判断是否在 panic 循环"""
import re, sys
from pathlib import Path

# FIXED (v4.6.0): RPT-§16.3 — no hardcoded author path; default to the log
# in this repository and allow an explicit path argument.
ROOT = Path(__file__).resolve().parent.parent
path = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "dbg_run.log")
data = open(path, "rb").read().decode("utf-8", "replace")

print("=== PANIC 出现次数 ===")
for kw in ["PANIC", "KERNEL PANIC", "=== Register Dump ===", "Stack Backtrace",
           "System halted", "Assertion", "BUG", "Deadlock"]:
    print(f"  {kw!r}: {data.count(kw)}")

# 统计 marker 出现次数（说明 M 的单字符调用次数）
print("=== M-CALLER marker 次数 ===", data.count("M-CALLER"))

# 去掉所有 M-run 与我的 marker，展示剩余可读文本的前 4000 字符
clean = re.sub(r"<</?M-CALLER[^>]*>>", "", data)
clean = re.sub(r"M{6,}", "<Mrun>", clean)
print("=== 清洗后内容（前 4000 字符）===")
print(clean[:4000])