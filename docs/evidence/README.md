# docs/evidence — 审核入口

> 审核一个结论时，按「**结论 → 机制 → 证据 → 复现命令**」四步走。
> 本目录只保留"唯一来源"的文件；同一件事的多次记录已合并，历史版本在 git 里。

## 文件清单

| 文件 | 内容 | 什么时候读 |
|---|---|---|
| [ACCEPTANCE-LOG.md](ACCEPTANCE-LOG.md) | **全部六份验收记录**（v4.8.0 → v4.9.2），按时间倒序，含第三方与实现方两方结论 | 想知道"某一版到底验过什么、谁验的、结论是什么" |
| [ACCEPTANCE-v4.10.0.md](ACCEPTANCE-v4.10.0.md) | 第三方 2026-12-06 对 v4.10.0 的验收报告（P0-1 单核回归、#PF 噪音、L8 脚本缺口、CHANGELOG 双当前版） | 看 v4.10.1 到底在修什么 |
| [ACCEPTANCE-v4.10.1.md](ACCEPTANCE-v4.10.1.md) | 实现方对上述报告的逐条修复与复跑（P0-1 1/2/4/8 核、#PF 门控、doc-check WARN 清零、全量回归） | 核验 v4.10.1 每一句声明 |
| [ACCEPTANCE-v4.15.1.md](ACCEPTANCE-v4.15.1.md) | 第三方 2026-12-26 对 v4.15.1 的复跑（自检 324/326/325/327、延迟 347–929 cycles、doc-check 32/0/0/0、代表性验收脚本 11 项） | 看 v4.15.1 是否可发 |

> **v0.0.1（首个正式版，2026-12-26）的代码就是 v4.15.1 这棵树**，只是版本号重置并补齐发布文档；
> 因此 v4.15.1 的全部验收证据（含 `v4.15.1/` 下的 7 份日志，现已随仓库跟踪）对 v0.0.1 同样有效。
| [PERF-syscall-latency.md](PERF-syscall-latency.md) | 系统调用 10 ms 的根因、单核修复、多核推广与 v4.10.1 单核回归修复；复跑门禁 `scripts/verify_p01_latency.py` | 关心单核/多核延迟差异 |
| [S-SERIES.md](S-SERIES.md) | S1–S10 十项差距的逐项证据（完成标准、实测输出、复现命令） | 核对某个 S 项是不是真做了 |
| [M-SERIES.md](M-SERIES.md) | M1–M10 的结论、逐项细节、过程档案（含失败尝试与二分记录） | 核对性能/并发项；怀疑"结论被包装"时读 §3 |
| [L8-pthread.md](L8-pthread.md) | 线程层能力边界：做到什么、四条缺口为什么做不到 | 判断"能不能跑真实 pthread 程序" |
| [L6-notes.md](L6-notes.md) | 网络基线的方法与解读；`L6-network-baseline.{md,json}` 是实测数据 | 看吞吐/RTT 数字时 |
| `*.png` | 视觉证据：`M8-24bpp-console.png`（24bpp 真实扫描）、`L3-edit-window.png`、`S1-gui-2windows-*.png` | 需要"亲眼看到"时 |

## 相关文档

- 已知限制：[../LIMITATIONS.md](../../LIMITATIONS.md)（V49-x 系列，每条给了影响与复现方式）
- 路线与 1.0 阻塞项：[../ROADMAP.md](../ROADMAP.md)
- 文档口径门禁：`make doc-check`（从构建产物反查 README/LIMITATIONS 的数字）

## 复核时的三个陷阱

1. **构建必须 `make -j1`**：并行构建产出的内核启动即 panic（已有记录，未定位到具体目标）。
2. **`MTEST=` 会改变 `os.iso`**：做完性能复核后必须重新 `make -j1 && make iso`（不带 `MTEST`），
   否则 `mstress` 固定在 bench 模式，`verify_m1_m5.sh` 会出现 7 项假 FAIL。
3. **`stress` 参数有下限**：`selftest_stress_count()` 里 `if (v < 16) v = 16;`，
   所以 `stress=1` 实际跑 16 轮，不等于"完全跳过"。

## 两个"文档自证"的限制

- `docs/archive/self_development_audit.md` 是 **2026-07 的历史快照**，不构成"当前全部源文件已审计"
  的证明；范围以该文件开头声明为准。
- 串口日志里的 `phys_mem: kernel image pfn … fully reserved` 每次启动 PFN 不同（KASLR slide 不同），
  属预期行为，不是不稳定证据。
