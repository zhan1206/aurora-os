# v4.10.0 验收记录（2026-12-06，第三方）

> **基线**：`main` @ `ed69439`，tag **v4.10.0**，工作区干净（0 未提交）。
> **输入**：`12288df` 的提交说明（自称修完 P0/P1）与《1.0 发布前剩余问题清单》。
> **方法**：逐条复跑 + 独立测量；只采信我亲手复现的结果。

---

## 0. 结论

**P0-3 达成，P1 大幅达成，但 P0-1 只修好了一半——而且把另一半弄坏了。**

| 项 | 判定 | 依据 |
|---|---|---|
| P0-1 多核 syscall 延迟 | ⚠️ **半达成（有回归）** | `-smp 2/4` 从 32,024,056 cycles → **188/189 cycles**；但 `-smp 1` 从 190 cycles → **31,596,845 cycles（10 ms）** |
| P0-2 实体机 | ❌ 未做 | 提交说明自认"未做"；我无实机可验 |
| P0-3 提交/tag/回归 | ✅ 达成 | 工作区干净、tag `v4.10.0`、307/309/308/310、M10 10/10 |
| P1 pthread | ✅ 达成（12 项实测） | cond/rwlock/once/barrier/共享 fd/清理栈/pthread_kill/EDEADLK/equal 全过 |
| P1 CLONE_FILES | ✅ 达成 | 代码为共享 fd 表 + 引用计数；用户态"主线程 open、工作线程 read"实测通过 |
| P1 线程组信号 / *at() / futex 实时钟 | ✅ 达成 | 代码 + 自检均落地（详见 §2） |
| P2-2 登录横幅时区 | ✅ 达成 | 横幅 `09:48` 与 `date` 的 `09:48 CST (UTC+08:00)` 一致（此前横幅为 UTC 04:16） |
| P2-1 doc-check WARN | ⚠️ 改善 | 9 → **7** 条 WARN，未清零 |

---

## 1. P0-1 复测：多核修好了，单核坏了

**同一 ISO，只改 `-smp`：**

| 指标 | `-smp 1` | `-smp 2` | `-smp 4` |
|---|---|---|---|
| `getpid`（v4.9.3 基线） | 190 cycles | 32,024,056 cycles | 32,064,595 cycles |
| `getpid`（v4.10.0） | **31,596,845 cycles（10.0 ms）** | **188 cycles** | **189 cycles** |
| `mstress pipe 300`（v4.9.3） | 0.10 s | 9.10 s | ≈9 s |
| `mstress pipe 300`（v4.10.0） | **8.22 s** | **0.10 s** | — |

**根因（已定位到行）**：`kernel/sched.c` 新增的捷径条件

```c
if (!voluntary_yield &&
    current != local_idle &&
    !rq_has_runnable_other(rq, current) &&      /* ← 新增，单核上恒为假 */
    (current->state == TASK_RUNNING || current->state == TASK_READY)) {
```

`rq_has_runnable_other()` 统计本 CPU 上除自己以外的非 idle 可运行任务。单核上
**guest 内 echo 服务（pid 4）常驻 READY**（`echo_server_task` 是 `net_poll()+schedule()`
忙循环），所以该条件恒为假 → 捷径永不走 → 每次系统调用把 CPU 交还，等下一个 tick。

实测 `ps`（`-smp 1`）：

```
   PID   STATE   NAME
* 12    RUN     kthread
  4     READY   kthread      ← echo 服务，单核上永远 READY
  0     READY   idle
```

多核之所以快，是因为 echo 服务跑在另一颗 CPU 上，本核没有其它可运行任务。

**为什么不是"预期行为"**：提交说明声称 `-smp 1/2/4` 实测 2530/2200/2369 cycles，
但单核实测 3160 万 cycles，差 12,000 倍。要么测量方法不同（例如在没有 echo 服务的
构建上测），要么这条结论没有在交互态复现过。

**建议修法（二选一）**
1. **去掉 `!rq_has_runnable_other`，只靠每 CPU 预算**（`SCHED_SHORTCUT_BUDGET=64`）
   限制公平性：连续 64 次 syscall 后交还一轮，最坏延迟 64×190 cycles ≈ 12 µs；
2. 或保留该条件，但把"仅 READY 且 vruntime 领先于 current 达到一个时间片"作为判据，
   而不是"存在任何 READY 任务"。

两条都需要回归他们注释里提到的"偶发回环握手失败"（`verify_m1_m5.sh`）。

**验收标准**（与清单一致）：`-smp 1/2/4/8` 全部 `getpid ≤ 1,000 cycles`、`pipe 300 < 1 s`。

---

## 2. 逐项复跑（我实际执行的）

| 项 | 命令 | 结果 |
|---|---|---|
| 自检 BIOS 单核 | `qemu -smp 1` | **307 / 307 / 0** |
| 自检 BIOS 双核 | `qemu -smp 2` | **309 / 309 / 0** |
| 自检 BIOS 四核 | `qemu -smp 4` | **309 / 309 / 0** |
| 自检 UEFI 四核（自研 loader） | `efi_smp_test.sh` | **310 / 310 / 0** |
| M10 稳定性 | `verify_m10_ci.sh 10 kvm` | **10/10 全绿**（每次 307） |
| S10 单核用户态 shell | `verify_s10_ushell.sh` | **PASS**（11/11 命令往返） |
| M1–M5 | `verify_m1_m5.sh kvm` | **PASS**（epoll/unix/futex/pipe 全项） |
| M7 块设备 | `verify_m7_block.sh kvm` | **PASS**（virtio-blk + NVMe 写读回 + 重启） |
| L8 pthread | `verify_l8_pthread.sh kvm`（我补了断言后） | **PASS 12 项**：cond / rwlock(torn=0) / once(1 次) / barrier 4/4 / 共享 fd / 清理栈 / pthread_kill / join self EDEADLK / equal |
| 四核用户态压力 | `mstress all 1000` @ `-smp 4` | **ALL OK**（1000 轮 unix/pipe/futex），无 panic |
| 文档门禁 | `make doc-check` | **25 OK / 0 FAIL / 7 WARN** |
| 链接检查 | `scripts/check_doc_links.py` | **54 条全部可达** |
| 版本一致性 | `audit_changelog.sh` | **PASS** |

---

## 3. 本轮新发现

### 3.1 单核回归（见 §1，P0）

### 3.2 控制台在正常 fork 时打印 `[PF]` 诊断噪音

`mstress all 1000` 在 `-smp 4` 下正常跑完（ALL OK），但控制台出现 5 行：

```
[PF] CR2=0x00007ffff746edf8 IP=0x00000000400015bd ERR=0x0000000000000007
```

`ERR=0x7` = present + write + user，即**写只读页的 COW 缺页**——这是被正常处理掉的。
来源是 `kernel/pagetable.c` 里 `pf_handler_c()` 的 raw COM1 诊断（提交 `645e7b9`，
"每次崩溃只能看到页表 dump"时的调试手段，前 40 次打印）。它现在对**所有**缺页都打印，
包括成功处理的 COW，用户会误以为内核在崩溃。

**建议**：只在未处理/即将 panic 的分支打印，或用 `#ifdef PF_RAW_DIAG` 门控、默认关闭。

### 3.3 L8 验收脚本的断言缺口（我已修复）

`verify_l8_pthread.sh` 只断言了 1.0 之前的 9 行；新接口输出的是
`PTHREAD: cond wait/signal delivered` / `FAILED`，而负向检查 grep 的是 `"PTHREAD: FAIL"`，
**匹配不到 `FAILED`**。也就是说：条件变量坏了，脚本仍会打印 `RESULT: PASS`。

已补 9 条正向断言 + 把负向检查放宽为 `PTHREAD: .*FAIL`，复跑 12 项全 PASS。

### 3.4 CHANGELOG 出现两段"当前版本"（我已修）

按上一轮约定主文件只保留最新一版，但 v4.10.0 提交时把 v4.9.3 留在了主文件
（`2 current + 50 archived`）。已把 v4.9.3 移入 `docs/release-notes/CHANGELOG-archive.md`，
现在 `1 current + 51 archived`。

---

## 4. 我改的文件

| 文件 | 改动 |
|---|---|
| `scripts/verify_l8_pthread.sh` | 补 9 条 1.0 新接口断言；负向检查改为能匹配 `FAILED` |
| `CHANGELOG.md` | 移除 v4.9.3 段，保留 v4.10.0 |
| `docs/release-notes/CHANGELOG-archive.md` | 接收 v4.9.3 段，修掉自引用链接 |

内核代码未改动。

---

## 5. 发布判定

| 档位 | 现状 | 差什么 |
|---|---|---|
| **通用 OS 1.0** | ❌ 不达标 | P0-1 单核回归 + P0-2 零实机 |
| **实验性/教学 1.0** | ⚠️ 接近 | 修掉单核回归、移除 `[PF]` 噪音、把"未实机验证"写进说明即可 |

**一句话**：多核性能这个横在所有现代机器上的硬伤确实解决了（17 万倍），
但代价是单核从 190 cycles 掉到 10 ms——按清单里"`-smp 1/2/4` 全部 ≤1k cycles"的
验收标准，这条还不能打勾。

---

## 6. v4.10.1 处理结果（实现方补记，2026-12-06）

本报告的每一项已在 v4.10.1 中处理并复跑，逐条证据见
[`ACCEPTANCE-v4.10.1.md`](ACCEPTANCE-v4.10.1.md)：

- **§1 P0-1 单核回归**：已修——去掉 `!rq_has_runnable_other()` 门限，公平性/设备轮询
  改由每 CPU 预算 + 重键保证。`-smp 1/2/4/8` 的 `getpid` = 193/191/192/192 cycles，
  `mstress pipe 300` = 0.053/0.096/0.100/0.098 s，全部满足清单判据。
- **§3.2 `[PF]` 噪音**：`pf_raw_report()` 默认编译关闭（`-DPF_RAW_DIAG=1` 可开），
  panic 前的调用无条件保留；新的延迟门禁断言启动日志 0 行 `[PF] CR2=`。
- **§3.3 / §3.4**：确认第三方修改并复跑——`verify_l8_pthread.sh` 12 项断言 PASS，
  `audit_changelog.sh` PASS（主文件只保留 v4.10.1 一版）。
- **P2-1 文档门禁**：7 条 WARN → **0**（33 OK / 0 FAIL / 0 WARN），做法是补可机检的
  当前措辞 + 把"明写旧版本号的历史行"按门禁本意判为 OK，不是改数字凑绿。
- **P0-2 实体机**：仍未做——本环境没有可用物理机，如实保留，不宣称实机可用。
- **报告未提、复跑发现**：`-smp 4` 约 1/4 启动永久丢一颗 CPU（exec 首帧竞态，
  QEMU monitor 现场 RIP=`user_trampoline+9`、IF=0、HLT=1）。已修复（`create_task(NULL)`
  + `sched_start_task()` 发布），修复后连续 6 次 `-smp 4` 启动无该风暴；该缺陷在
  v4.10.0 tag 上同样复现，不是 P0-1 修复引入的回归。详见 ACCEPTANCE-v4.10.1.md §2.1。
