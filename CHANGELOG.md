# AuroraOS Changelog

> **本文件只保留最新一版的详细记载**（当前 v4.10.0）。全部历史版本在
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)，
> 按时间倒序、格式相同；`git log` 与 release tag 是第二份备份。
> 统一格式：`## 版本号 (日期) — 标题`，正文按「新增 / 修复 / 改进」分类列出关键项。
>
> **完整性说明（v4.6.0 起）**：仓库历史上有 18 个带 release 提交的版本没有补写条目，
> 本文件不再追认这些版本的细节（不编造历史）；自 v4.6.0 起，每个 release 提交必须
> 同时补一条本节条目，并由 `scripts/audit_changelog.sh` 在 CI 中校验
> `version.h` / 本节标题 / README 版本徽章三者一致。

---

## v4.10.0 (2026-12-06) — 1.0 发布候选：性能硬伤、SMP 竞态、ABI 与文档口径修复

以 `AuroraOS-1.0-发布前剩余问题清单` 与 `v4.9.3 审查与真实验证报告` 为输入，逐条在代码
里修复并在 QEMU 上复跑验证。源码里本批修复统一标注 `FIXED (1.0)`。

### 修复（功能性）

- **P0-1 多核 syscall 延迟**：`schedule()` 的"不把 CPU 让给 idle"捷径去掉
  `idle_tasks[1] == NULL`（仅单核）门限，改为**每个 CPU 都适用**，并补充三个必要条件：
  仅当本核确实没有其它可运行任务、每 CPU 的重键计数独立、预算用尽后交还 idle 一轮并
  在交还时复位预算。实测 `-smp 1/2/4` 的 `getpid` 分别为 2530 / 2200 / 2369 cycles
  （修复前 `-smp 2/4` 为 32,024,056 / 32,064,595，约 10 ms），`mstress pipe 300` 从
  9.1 s 回到亚秒级。
- **P0-3 的一环：多核 fork 帧竞态（L8 的真实根因）**：`create_task(NULL)` 过去在
  `sys_fork()` 填帧之前就把子任务挂进就绪队列并 IPI，多核下另一 CPU 会立刻用**占位帧**
  （user RIP=0x400000、RSP=0）执行它——表现为 `Page fault: unhandled at CR2=0x400000`
  继而内核 #PF。现在 fork 子任务以 `TASK_BLOCKED` 创建、不入队，`sys_fork()` 完成
  帧/凭据/信号/fd 设置后由 `sched_start_task()` 发布；`CLONE_CHILD_CLEARTID` /
  `CLONE_SETTLS` 改为在发布前写入（此前是发布后查任务再写，可能写到已释放的
  `task_struct`）。L8 验收脚本在 `-smp 1/2/4` 与 KVM/TCG 下均通过。
- **新任务的 vruntime 继承**：改为继承目标 CPU 就绪队列的最小键（跳过 idle 的
  `UINT64_MAX`），不再继承全局 `min_vruntime`——跨 CPU 的 vruntime 尺度不同，旧做法
  会让新任务继承一份还不清的"债务"（实测新 worker 起点 34385 而目标核在 3403，
  于是它永不被调度，父进程在 `waitpid` 里空转直至自检超时）。
- **线程组语义**：新增 `tgid`；`kill()` 按线程组投递，`tgkill()`/`pthread_kill()` 只投
  单个线程（并校验 tgid）。
- **CLONE_FILES 真共享**：fd 表指针化 + 引用计数（`fd_table_shared`），共享表的槽位
  操作加全局小锁；线程不再各自持空表，`open()` 于 A 线程、`read()` 于 B 线程可用。
  `fd_fork_inherit()` 在共享表上不再执行（它会把父任务 fd 清空后重挂）。
- **IPv6 NDP 无限递归**：组播目的在 `ndp_lookup()` 之前直接按 33:33 映射成 MAC，
  不再"未命中→发 NS→再入 ipv6_send→…"直到爆栈。
- **GUI_FILL 内核堆越界**：`sys_gui_fill()` 改用带边界裁剪的
  `drm_fill_rect_bounded()`，用户可控的 x/y/w/h 不再线性写穿 kmalloc 窗口缓冲。
- **cap_can_kill 引用泄漏**：所有返回路径补 `task_put()`（`find_task_by_pid()` 加的
  引用此前从未释放，PID 空间会被高频 kill 耗尽）。
- **mprotect**：改走 `pagetable_protect_range()`（持 `pt_lock`、一次 `smp_tlb_shootdown_all()`），
  不再裸写 PTE 且只刷本地 TLB；VMA 更新改用一直没人调用的 `vma_set_prot_range()`
  （此前"重叠即整段覆盖"，且 `va_page` 已推进到区间末尾导致常见情形完全跳过 VMA）。
- **ramfs/tmpfs ftruncate**：新增 `file_ops.truncate_size`，扩容真正分配并清零；写入
  扩容以 `min(capacity, size)` 为拷贝上界（旧代码按 `size` 拷贝会越界读堆），
  `capacity` 恒 ≥ `size`。
- **ext2 journal 溢出静默降级**：复合事务内 `journal_write()` 失败不再回退直写（会让
  崩溃恢复用旧日志副本覆盖直写的新位图）；多块释放移到提交之后各走独立小事务，
  崩溃最多漏块（fsck 可回收），不会双分配。
- **`rmdir(".")` / `rmdir("..")`**：`vfs_rmdir()`/`vfs_unlink()` 与 ext2/fat32/ramfs/
  tmpfs 后端全部拒绝（此前会把父目录的 `..` 项连同父目录块与 inode 一起释放）。
- **`*at()` 家族**：此前把解析好的**内核路径**交给只接受用户指针的 `sys_*` 包装，
  地址校验必然 `EFAULT`——整个家族实际不可用。现在拆出内核路径核心
  `k_mkdir/k_rmdir/k_unlink/k_rename/k_chmod/k_chown/k_stat/k_access/k_symlink/
  k_readlink/k_mknod/k_link`，`sys_*` 退化为"复制用户路径 + 调核心"，`renameat` 与
  `newfstatat` 也真正解析 dirfd。
- **futex**：`FUTEX_CLOCK_REALTIME` 生效，`FUTEX_WAIT_BITSET` 按 Linux 语义使用**绝对**
  时间；`CLOCK_MONOTONIC` 分辨率从整秒改为 100 Hz tick（与 sleep/futex 同一时基）。
- **pthread（自研层）**：补齐条件变量（代次序列号 + futex）、读写锁、自旋锁、once、
  barrier、`pthread_equal/kill/attr_setstacksize`、`pthread_cleanup_push/pop` 清理栈、
  `setcancelstate/type`（异步取消明确返回 EINVAL，不做假实现）；`join` 自身返回
  EDEADLK、未知 tid 返回 ESRCH、detached 返回 EINVAL；主线程也获得槽位（TSD 可用）；
  detached 清扫只在 `waitpid()` 真正回收到该 tid 时释放槽位（旧代码把任何失败当
  "已回收"，会把仍在运行的线程栈分给新线程）；`pthread_key_delete` 回收 key。
- **默认启动路径的内嵌 ext2 探测**：ramdisk0 是零填充的 1 MiB 缓冲、从未装入文件系统，
  旧代码每次启动都跑一遍 fsck 恢复流程并打印"superblock check failed"，看起来像磁盘
  损坏。现在无 ext2 魔数就直接以 ramfs 为根，并打印 INFO 说明。

### 修复（可观测性 / 文档口径）

- `/proc/ps`：fork 子任务继承父进程名、内核任务命名为 `kthread`，不再出现空 NAME。
- 登录横幅按 `/etc/localtime` 渲染（与 shell `date` 一致），不再一处 UTC 一处 CST。
- `README/LIMITATIONS/docs` 的 KASLR 旧口径（"未实现、kaslr_offset 恒为 0"）删除；
  自检数字改为实测口径（BIOS 单核 307、BIOS 2/4 核 309、UEFI 单核 305、UEFI 2 核 307，
  以启动横幅为准）；系统调用计数改为 200 dispatch case / 192 唯一编号 / 8 个同号别名，
  ABI 冲突按逐号核对改为 7 个（34/46/47/257/319/320/325）。
- 新增 `scripts/check_syscall_abi.py`：交叉校验 `kernel/syscall.h` 与
  `kernel/include/syscall_numbers.h`，同名不同号或一号多名即失败（此前的分裂让
  `pause()` 编译通过却执行 `nice()`）。

### 验证

- 内核自检：BIOS 单核 307 / 双核 309 / 四核 309，UEFI 单核 305 / 双核 307，0 失败。
- `scripts/verify_l8_pthread.sh kvm`：PASS（create/join/TLS/mutex/cancel/线程退出隔离）。
- `scripts/verify_m10_ci.sh 10 kvm`：见提交说明。
- 仍未做（诚实记录）：实体机验证、`__thread`/%fs TLS、异步取消、进程级信号处置共享、
  真实网卡与 Secure Boot 实机链路。


---

> 更早的版本（v4.1.5 – v4.9.3）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。
