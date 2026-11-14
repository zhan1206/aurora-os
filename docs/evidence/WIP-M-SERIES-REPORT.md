# M3/M4 与「系统调用 10 ms」修复：成果与回退说明

> **状态**：功能已实现并有实测数据，但**没有合并到主线**。
> 主线停在 `1d851cd`（可构建、可启动、300 项全过）。
> 成果在分支 **`wip-m-series`**（6 个提交），待稳定性问题解决后合并。

## 1. 为什么回退

修复本身是成立的，四次独立验证：

| 证据 | 内容 |
|---|---|
| `build/bz.log` | `getpid` 32,045,016 → **186 cycles**；`pipe+close×2` 96,165,914 → 3,832；`socketpair` 96,153,442 → 2,623 / 20,283 |
| `build/m3f.log` | `MSTRESS: unix OK (100000/100000 socketpair+close cycles, dgram)` + 300 轮 stream + 50 轮两进程并发关闭 |
| `build/m4f.log` | `MSTRESS: futex-threads OK (20000 round-trips, 0 timeout fallbacks, peer_done=1, turn=40000)` |
| `build/z2.log` | 300 项自检全过 |

问题是**同一份源码重新构建后，约 2/3 的产物会在自检中途崩**（崩点分散：M3 之后、M5 之后各有一次；同一镜像连跑 3 次只有 1 次通过）。在解决之前，主线不能带着它。

## 2. 分支里有什么

```
682ea25 debug(strcmp): refuse to dereference non-kernel pointers and name the bug
8358ef0 fix(panic): bound the UART busy-wait so a panic cannot deadlock before it prints
53365c8 docs(perf): record the fix's verified results AND the remaining build-determinism risk
ee0a889 perf(sched): stop handing the CPU to idle on every syscall (single core)
80f39bc feat(M4): minimal CLONE_VM threads + fix three build/runtime landmines
53f98bf docs(M3/M4): record the 10ms syscall latency root cause, promote M4 to done, add L8
```

- **M4 达成**：`sys_clone()` 最小 `CLONE_VM|CLONE_THREAD`（共享 cr3、clone 传入新栈、不复制 VMA），
  用户态 pthread 形态封装，双线程 futex 20000 轮 **0 次丢失唤醒**。
- **M3 达成**：用户态 10 万次 `socketpair+close` 跑满。
- **调度修复**：`schedule()` 兜底分支不再把 CPU 让给 idle（单核），
  `getpid` 从 10 ms 降到 70 ns。
- **panic 可观测**：串口忙等加超时，panic 不会再在第一行自锁。
- **L8 已记录**（完整 pthread 语义：TLS / 取消 / join / CLONE_FILES）。

## 3. 崩溃的根因链（已定位部分）

1. 自检 `test_sysv_ipc()` 里 `strcmp((char *)va, "hello shared memory")`，
   `va = 0x70000000000`（`sys_shmat` 返回的用户 mmap 地址，本身合法）。
2. 该页内字符串若缺少 NUL 终止符，`strcmp` 会一路读到页尾、跨进未映射的下一页 ——
   `#PF`，`CR2 = 0x70000001000`（= `va + 0x1000`）。
3. panic 之后又因为 `panic_raw_banner()` 的串口忙等**无超时**（且依赖 `.rodata` 可读）
   而一个字都发不出来，串口只剩页表 dump。

已修（在分支里）：`strncmp` 有界比较、`strcmp` 指针区间检查（用户空间 + 高位窗口都放行）、
panic 串口超时。

**仍未定位**：为什么同一份源码两次构建的产物行为不同（1/3 vs 2/3）。已排除：
`exec_elf` 的 1.5 KiB 栈数组、`task_struct` 中间插字段、`make -j8`（`-j1` 同样出现）、
`get_cpu_count()` 早调用（改用 `idle_tasks[1]`）。剩余嫌疑是 KASLR 重定位
（`relocs=0x1d2` / `.bootstub` 搬移）与构建产物布局的交互。

## 4. 怎么继续

```bash
git checkout wip-m-series          # 回到成果分支
git checkout 1d851cd -- .          # 或：回到主线可用版本
```

建议顺序：
1. `grep -n "strcmp\|strcpy" kernel/selftest.c`，把所有对「用户页」的字符串操作改成
   有界版本（`strncmp`/`memcmp`）——这是已知会 #PF 的地方，可能还有同类；
2. 在 `#PF` 入口用**立即数**字符把 `CR2/RIP` 打到 COM1（不碰 `.rodata`），
   这样即使内存全坏也能拿到现场；
3. 对同一份 `kernel.elf` 连跑 10 次，区分「产物坏」与「运行偶发」；
   若确认产物坏，对比两次构建的 `objdump -d` 与 `.rela.dyn`，
   重点看 KASLR 重定位表与 `.bootstub` 的搬移。

## 5. 主线当前能力（回退版本）

- 300 项自检全过（`build/back2.log`），可正常启动、进 shell；
- **没有**本轮调度修复：每次系统调用仍损耗一个 timer tick
  （`getpid` ≈ 10 ms），M3 的用户态 10 万次需要约 50 分钟；
- 因此"用户态 10 万次 socketpair+close"这一条在主线**尚未达成**。

---

## 附：2026-11-14 17:20–18:20 的续查结果（仍然未达标）

在分支上又做了一轮，新增了 `#PF` 的**原始串口现场输出**
（`pf_raw_report()`：只用字符常量与局部变量，不碰 console 与 `.rodata`，
所以内存被破坏时也能打出 `CR2 / IP / ERR`）。随后得到的硬事实：

```
======== Selftest FAILED: 279 executed, 277 passed, 2 failed ========
  [FAIL] shm: write/read roundtrip
  [FAIL] swap: page-in restores content
```

1. **自检其实跑完了**，但比正常少 21 项（某段测试提前返回），且带 2 项真实失败。
2. `shm: write/read roundtrip` 失败 —— 同一次写入后读回不一致，
   与之前 `CR2 = va + 0x1000` 的页错误指向同一个方向：
   **当前 CR3 与 `current->cr3` 可能不一致**（写入落在 A 套页表，读回走 B 套）。
   这一点**尚未证实**——诊断代码还没跑到打印两个 CR3 的那一步。
3. 同一镜像连跑 3 次只过 1 次，崩点分散（M3 之后、M5 之后各一次）。

因此仍然**不合并**。主线保持 `1d851cd`（300/300，`build/back2.log`）。

下一步的第一件事应是把 2 与 3 分开：
在 `schedule()` 的切换路径之后加断言 `read_cr3() == current->cr3`，
一旦不等立刻用 `pf_raw_report()` 的通道打出两个值 —— 这能一次性确认
CR3 同步假设，也能解释为什么"同一份源码有时能跑完 300 项"。
