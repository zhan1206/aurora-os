# AuroraOS Changelog

> **本文件只保留最新一版的详细记载**（当前 v4.15.1）。全部历史版本在
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)，
> 按时间倒序、格式相同；`git log` 与 release tag 是第二份备份。
> 统一格式：`## 版本号 (日期) — 标题`，正文按「新增 / 修复 / 改进」分类列出关键项。
>
> **完整性说明（v4.6.0 起）**：仓库历史上有 18 个带 release 提交的版本没有补写条目，
> 本文件不再追认这些版本的细节（不编造历史）；自 v4.6.0 起，每个 release 提交必须
> 同时补一条本节条目，并由 `scripts/audit_changelog.sh` 在 CI 中校验
> `version.h` / 本节标题 / README 版本徽章三者一致。

---

## v4.15.1 (2026-12-25) — v4.15.0 发布版深度审查全量修复（P0×2、P1×11、P2×12、P3×30）

输入是 2026-12-19 对 v4.15.0 首发快照独立复审的《终极审查报告（终审）》：
上轮 57 项确认真实修复，但新深查发现 2 个 P0、11 个 P1、12 个 P2、30 个 P3。
本批全部逐条真实修复（源码标注 `FIXED (v4.15.1)`），自检基线与计数不变
（BIOS 1C 324 / 4C 326 / UEFI loader 1C 325 / 4C 327；ring3 syscall_test 52）。

### P0
- **P0-A 线程组退出语义**（`kernel/sched.c`, `sched.h`）：新增 `sched_group_live_peers()`；
  `do_exit_current()` 仅在**最后一个存活组员**退出时拆进程级资源（fd 表、IPC、VMA、
  SIGCHLD）；`task_free()` 不再按 `cr3_owned` 判所有权，改为 `sched_vm_users(cr3)==0`
  才 `free_pagetable`，`fd_close_all` 只在无存活同组任务时执行。组长先于 worker 退出
  不再释放仍被线程使用的 PML4 / 共享 fd 表（原为内核 UAF）。
- **P0-B ext2 unlink-while-open**（`kernel/ext2.c`）：`ext2_inode_info` 增 `open_refs/
  unlinked/owner`；`ext2_file_open/close` 维护引用；`ext2_ops_unlink/rmdir` 对仍有
  打开文件的 inode 只把 `i_links_count` 清零并保留数据块与 inode 号，最后一次 close
  才回写清零、注销 live 注册并归还块/inode；`ext2_release_inode` 在 `ext2_lock` 下
  注销；`ext2_dir_lookup` 整体纳入 `ext2_lock`（P2-2 TOCTOU）。

### P1
- **P1-A** `sigprocmask` 惰性分配移入 `signal_lock`（新增 `signal_procmask_apply()`）。
- **P1-B** FAT32 unlink-while-open：live inode 注册表 + `open_refs/unlinked`，延迟归还簇链。
- **P1-C** `fcntl(F_SETFL)` 仅允许 `O_APPEND` 位，访问模式不可改写，封堵 mmap 写回 DAC 绕过。
- **P1-D** 定时器 IRQ 用户态返回检查点（`irq_handler.S` + `pit_user_return_hook()`）：
  环形 3 返回前投递 pending 信号并执行 `check_resched`，纯用户态死循环可抢占/可杀。
- **P1-E** 任意任务退出（含线程）都把子进程 reparent 到 init，父指针不再悬挂。
- **P1-F** VFS 路径解析对每个中间目录检查 search (X) 位。
- **P1-G** ext2 mkdir 失败回滚父目录 `i_links_count`（同一 journal 事务内修正）。
- **P1-H** FAT32 实现真正 `truncate`（O_TRUNC 归还簇链、目录项 size/first_cluster 清零）。
- **P1-I/J** `mprotect`：独占 2MB 大页先 `split_huge_page` 再逐页保护；共享大页就地改 PDE；
  对 COW 共享页（refcount>1）不授予 `PTE_RW`，下一次写走缺页私有化（共享内存 VMA 除外）。
- **P1-K** `swap_in()` 返回 -2 区分 CAS 竞争失败，缺页路径重试而非 SIGSEGV 误杀。

### P2
- **P2-1** shell `fsck` 对已挂载 ext2 卷走维护窗口：`ext2_maintenance_begin/end()` 刷缓存、
  持 `ext2_lock`、结束后从盘上重载超级块与组描述符。
- **P2-3** `sys_brk` 收缩同步裁剪堆 VMA。
- **P2-4** ELF 加载失败/进程创建失败回收 VMA（`elf_load_core` 包装 + shell 静态加载分支）。
- **P2-5** `sys_poll` 全部 fd 走 `fd_poll_probe`，支持 fd0 重定向。
- **P2-7/8** 发布流水线补 `check_doc_links.py`（14 项静态门禁）；本批生成最终树运行证据。
- **P2-9** ext2/FAT32 实现真正的 `truncate_size`（任意长度截断/稀疏扩展、尾块清零、簇链
  裁剪/扩展）；无 `truncate_size` 的旧回调不再静默假实现。
- **P2-10** `chmod/chown/ftruncate` 属主判定改用 fsuid；新增 `file_ops.chown`，ext2 持久化
  chmod/chown 到磁盘 inode。
- **P2-11** `rename` 拒绝 `.`/`..` 作为源或目标名。
- **P2-12** `sys_select` 超时改 64 位饱和运算，负时间值返回 EINVAL，NULL 超时正确阻塞。

### P3
- 模块依赖名数组移位修正（P3-2）；`setrlimit/prlimit64` 提权限制需要特权（P3-3）；
  `kill(-pgid)`/`kill(-1)` 跳过 ZOMBIE 并支持组长已退出的存活线程组（P3-4）；
  read/write 正确设置 `t_errno`（P3-5）；`/proc/efi` table 地址仅 root 可见（P3-6）；
  FAT32 空文件不再预分配簇（P3-7）；FAT32 mode 按属性推导且 chmod 持久化 READ_ONLY（P3-8）；
  squashfs 应用镜像内 mode/uid/gid（P3-9）；ext2 仅在 LARGE_FILE 特性存在时读 `i_dir_acl`
  高位大小（P3-10/21）；ext2 符号链接解析（P3-11）；嵌入文件安装失败不再谎报成功（P3-12）；
  open(目录, 写) 返回 EISDIR（P3-13）；`fsck /` 解析根设备（P3-14）；ext2 自检卸载清理（P3-15）；
  execve 重置 `brk/mmap_base`（P3-16）；`mincore` 真实驻留位图与 ENOMEM（P3-17）；
  `kernel_va_mapped` 加锁（P3-18）；未确认 TLB 批次入延迟释放队列（P3-19）；
  sticky 位在 unlink/rmdir/rename 中强制执行（P3-20）；`sys_syslog` 空 current 修复（P3-22）；
  清理根目录陈旧日志（P3-23）；upload-artifact 按 SHA 钉扎（P3-24）；发布冒烟断言
  `executed==recorded==326`（P3-25）；`workflow_dispatch` 按 tag checkout（P3-26）；
  xHCI Address Device 等待改 TSC 期限（P3-27）；xHCI 路由事件溢出不再覆盖 COMMAND COMPLETE
  （P3-28）；IPv4 分片发送错误上报（P3-29）；GUI 窗口归属改用 tgid（P3-30）；
  userspace clean 补 `edit`（P3-1）。

---

---

> 更早的版本（v4.1.5 – v4.15.0）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。
