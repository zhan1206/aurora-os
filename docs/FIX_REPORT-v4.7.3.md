# AuroraOS v4.7.3 验证报告修复记录

**来源**：`AuroraOS_v4.7.2_全面真实验证报告`（2026-10-30，QEMU 10.0.13 + OVMF，全流程
实测：3 条固件路径、40 条 shell 命令、用户态程序、网络端到端、安全机制）+ 随附
`nvme_panic日志.txt`。

**验证环境**：WSL2 Ubuntu 24.04、QEMU 8.2.2（TCG）、OVMF_CODE_4M、GRUB 2.12、mtools、
gcc 13.3。结论均来自本地串口/固件日志。

---

## 一、P0（2/2）

### S-01 新 exec 的用户任务饥饿 25~60 秒

**根因**（`kernel/sched.c` 的 min_vruntime 推进块）：被选中任务的 vruntime ≤ 全局下限时，
代码执行 `min_vruntime + 1`。而被选中的任务通常就是树内最小值，于是**每次调度**都把下限
抬 1；系统 ~300 次调度/秒，下限迅速膨胀（审计实测 18420 vs 树内最小值 9467）。新任务在
`create_task()` 里初始化为该下限，因此比运行中的任务"落后"近 9000 个 vruntime 单位，只能
等对方以每时间片 +1 的速度爬完差距 —— 正好 25~60 秒。

**修复**：`min_vruntime` 改为**双向**跟踪树最小键（next 即 rb 最左节点），删除等值时的
`+1` 复利项；idle 仍然跳过（UINT64_MAX 会毒化下限）。

**实测**（串口驱动探针，8 次 `exec /hello`）：

```
EXEC_LATENCY: 0.05s, 0.05s, 0.05s, 0.05s, 0.05s, 0.05s, 0.05s, 0.05s
EXEC_MAX: 0.05s  EXEC_FAST(<2s): 8/8
```

（报告基线：12 次里只有 4 次 < 5 秒。）

### B-04 挂载 NVMe 导致内核恐慌

**根因链（两层）**：

1. `nvme.c` 把 BAR0 的**物理地址**直接赋给 `ctrl->bar_addr` 并解引用。QEMU 的 NVMe BAR
   在 0xfebf0000，不在内核 1 GiB 恒等映射内 → 第一次读 CAP 就 `CR2=0xfebf0014` 缺页 panic
   （与随附日志完全一致，`dbg` 里 RBP=0xfebf0000 也印证了这一点）。
2. 修好映射后暴露第二层：ASQ/ACQ 用 `kmalloc` 分配，是 slab 块，ACQ 落在 0xffc0800
   （2 KiB 对齐，非 4 KiB）。NVMe 基地址寄存器是页粒度的，QEMU 因此回 `CSTS.CFS`
   （controller fatal status）而不是 `RDY`，驱动报 "controller enable timeout"，设备仍不可用。

**修复**：
- 新增通用 `pci_map_bar_mmio()`（`kernel/pci.c`）：用标准 write-all-ones 探测 BAR 大小，
  映射进内核高半区 0xFFFF8000E8000000 起的 64 MiB 场地；NVMe 改用它。
- 队列改用 `alloc_pages()`（页对齐 + 物理连续），结构体记录 order 以便 `free_pages`。
- `panic_scan_stack()` 在解引用前查页表，避免"panic 处理器自己再 panic"（随附日志里的
  第二次缺页 `CR2=0xffc8000`）。

**实测**：

```
nvme: BAR0 mapper ready (size=0x4000)
nvme: controller enabled (bus=00, dev=04, func=0)
nvme: controller VID=0x1b36, model=QEMU NVMe Ctrl, fw=8.2.2
nvme: namespace 1: 131072 blocks, block_size=512
nvme: I/O queues created (qid=1, size=256)
nvme: block device 'nvme0' registered
======== All Tests Passed (206 executed, 206 recorded, 0 failed) ========
```

即：不只是"不再崩"，NVMe 命名空间已真实枚举并注册为块设备。

---

## 二、P1（6 项）

| 编号 | 根因 | 修复 | 实测 |
|---|---|---|---|
| B-01 | `userspace.sha` 规则未进依赖图，永不执行（我上一轮引入的缺陷） | `$(USER_BINS): \| $(BUILDDIR)/userspace.sha`（order-only，避免污染 `$^` 导致 ld 把戳当输入） | 源码哈希变化时打印 `USR ... rebuilding` 并删除旧二进制 |
| B-02 | 88 个文件 CRLF，与 .gitattributes 矛盾；Linux 下脚本报 `set -u\r` | 全库归一化 LF；新增 `scripts/check_eol.sh`、`make check-eol`、`make normalize-eol` | `check_eol: OK (no CR in tracked sources)` |
| B-03 | `run.sh` 注释仍写 `-bios OVMF_CODE_4M.fd`（3.5 MB 非 2 的幂，QEMU 必拒） | 代码本就是 pflash 双文件，改正注释并写明为什么不能用 `-bios` | 静态 |
| B-05 | head/tail 只认 `-n N`，`head -5 f` 把 `-5` 当文件名（拼成 `/-5`） | 新增 `sh_parse_count_opt()`，支持 `-N` / `-nN` / `-n N` | `head -1`、`tail -n 1` 均正确 |
| B-07 | `/proc/interrupts` 空（per-vector 计数器无人调用）；`/proc/mounts` 两条硬编码；`/proc/filesystems` 缺 5 项 | PIT(32)/键盘(33) 补 `perf_irq_inc`；VFS 新增挂载登记表 + `vfs_list_mounts()`；filesystems 补全并删除 shell 里的三行硬编码 | `cat /proc/interrupts` 出现 `timer`；mounts 含 `/dev`、`/tmp` 等 |
| B-08 | mkdir 成功却报错 | **未复现**：`vfs_mkdir` 返回 0，`do_mkdir` 只在非 0 时报错；实测 `mkdir newdir` 无错误输出、目录创建成功 | 见 §四 |

---

## 三、P2（5 项）

- **B-06 测试资产**：`interactive_shell_test.py` 的正则改为 `guest@aurora:[^\r\n]*\$`，
  `smoke_test.py`/`regression_test.py` 的 PROMPT 改为真实 cwd（`guest@aurora:/$`）；
  `regression_test.py` 的 cat 错误文案断言补 `open failed`；
  `uefi_loader_test.sh` 增加真实判定（此前无论日志内容都 exit 0）。
- **D-01 loader 矛盾文案**：README 第 558 行与 completion_status 的"从未在固件下启动"
  更新为"OVMF + ESP 实测启动，第三方验证独立复现 206/206"。
- **D-02 syscall 数量**：README/docs 的 182 统一为 183（实测唯一编号数）。
- **D-03 README 命令表**：补 `ping`、`gui`、`autotest`，并标注 head/tail 的 `-N` 支持。
- **D-04 sysinfo 日期**：硬编码 `2026-06-20` 改为 `BUILD_DATE`（与 `uname -a` 同源）。
- **D-05 Shell 口径**：LIMITATIONS 的"27 条分派"改为"约 25 条分派（help 列 22 项）"。

---

## 四、验证记录

| 项目 | 结果 |
|---|---|
| BIOS/GRUB 单核 | 通过（2 次） |
| SMP 4 核 / 8 核 | 各 2 次通过 |
| OVMF + GRUB（ISO） | 待本轮收尾 |
| 自研 EFI loader | 待本轮收尾 |
| **NVMe（-device nvme + 64 MB 盘）** | **控制器使能、命名空间 131072×512 B、nvme0 注册、206/206** |
| `exec /hello` × 8 | 0.05 s 全部出结果（此前 4/12 < 5 s） |
| head/tail `-N`/`-n N` | 通过 |
| `/proc/interrupts` | 出现 `timer` 行 |
| `/proc/mounts` | 含 `/proc`、`/dev`、`/sys`、`/tmp` |
| `/proc/filesystems` | 含 devtmpfs/fat32/squashfs |
| 源码行尾 | `make check-eol` 通过 |

---

## 五、未修复

| 项 | 原因 |
|---|---|
| B-08 mkdir 假报错 | 当前树不复现（`vfs_mkdir` 返 0，实测无错误输出）；若在旧快照上出现，属该快照的旧代码 |
| P3 分页器（help 输出过长）、用户态 shell 的 `;`/`&&` | 交互体验项，需要语法扩展与文档同步 |
| `/proc/cpuinfo` 不反映 SMP 拓扑 | 与"AP 不执行任务"的诚实声明一致，属展示层后续项 |
| per-CPU 运行队列 / AP 任务调度 | 既定的较大改造，本轮不动 |
