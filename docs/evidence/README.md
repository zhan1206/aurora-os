# docs/evidence — 审核入口

> 审核一个结论时，按"**结论 → 机制 → 证据 → 复现命令**"四步走。
> 本文按用途给每个文件定位。

## 建议的阅读顺序

| 顺序 | 文件 | 为什么先读它 |
|---|---|---|
| 1 | **[M-SERIES-CLOSEOUT.md](M-SERIES-CLOSEOUT.md)** | M1–M10 的最终结论表、六个根因、未完成项、40 分钟复现清单。**只读这一份也能完成审核** |
| 2 | [M-SERIES.md](M-SERIES.md) | 逐项展开：每项的断言原文与串口输出 |
| 3 | [PERF-syscall-latency.md](PERF-syscall-latency.md) | 系统调用 10 ms 的根因、修复与四个陷阱（含失败尝试，说明为什么最终方案是现在这样） |
| 4 | [LIMITATIONS.md](../LIMITATIONS.md) | 五条 v4.9.0 已知限制（V49-1…V49-5），每条给了影响与复现方式 |
| 5 | [ACCEPTANCE-v4.9.0.md](ACCEPTANCE-v4.9.0.md) | 独立验收记录：17 项检查的命令与结果 |
| 6 | [L8-pthread.md](L8-pthread.md) | 线程层能力边界：能做到什么、四条缺口为什么做不到、要动哪里 |
| 7 | [WIP-M-SERIES-REPORT.md](WIP-M-SERIES-REPORT.md) | 过程档案：二分过程、失败尝试、被证伪的假设。**审核"结论是否被过度包装"时读这份** |

## 按用途分类

| 用途 | 文件 |
|---|---|
| 结论与验收 | `M-SERIES-CLOSEOUT.md`、`ACCEPTANCE-v4.9.0.md` |
| 单项细节 | `M-SERIES.md`（M1–M10）、`L8-pthread.md`（L8）、`L3-*.png`/`S1-*.png`（GUI 证据） |
| 性能与根因 | `PERF-syscall-latency.md` |
| 限制与边界 | `../LIMITATIONS.md`、`L6-*.md`（网络基线）、`L6-network-baseline.json` |
| 过程与教训 | `WIP-M-SERIES-REPORT.md`、`HANDOFF-PROMPT.md` |
| 视觉证据 | `M8-24bpp-console.png`（24bpp 真实扫描输出）、`L3-edit-window.png`、`S1-gui-2windows-a-raised.png` |

## 复核时的三个陷阱

1. **构建必须 `make -j1`**：并行构建产出的内核启动即 panic（已有记录，未定位到具体目标）。
2. **`MTEST=` 会改变 `os.iso`**：做完 `MTEST=bench` 性能复核后，必须重新 `make -j1 && make iso`（不带 `MTEST`）再做功能回归，否则 `mstress` 会固定在 bench 模式，`verify_m1_m5.sh` 出现 7 项假 FAIL。
3. **`stress` 参数有下限**：`selftest_stress_count()` 里 `if (v < 16) v = 16;`，所以 `stress=1` 实际跑 16 轮，不等于"完全跳过"。

## 已知的"文档自证"限制

- `docs/self_development_audit.md` 是 **2026-07 的历史快照**，不构成"当前全部源文件已审计"的证明；
  该文档开头已声明范围，审核时请按那里的口径读。
- 串口日志中的 `phys_mem: kernel image pfn … fully reserved` 每次启动的 PFN 不同（KASLR slide 不同），
  属预期行为，不是不稳定证据。
