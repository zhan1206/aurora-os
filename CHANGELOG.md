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

## v4.15.0 (2026-12-19) — v4.14.0 终极发布审查全量修复（P0×3、P1×11、P2×19、P3×24、发布工程）

输入是 2026-12-19 的《AuroraOS v4.14.0 首发正式版 · 终极发布审查报告》（审查对象
`ce05360` / tag `v4.14.0`；结论 NO-GO：3 个 P0、11 个 P1、19 个 P2、24 个 P3 与
发布工件/流水线硬伤）。本批按严重度逐条真实修复，源码标注统一为
`FIXED (v4.15.0)`。**自检基线与 v4.14.0 相同**：BIOS 单核 324 / BIOS 4 核 326 /
UEFI loader 单核 325 / UEFI loader 四核 327（`make doc-check` 实测 32 OK /
0 FAIL，由构建产物反查；P2-9 的 fsuid 切换曾让 `test_sysfs_write` 意外由 SKIP
变为 PASS，同一批把 setuid/setreuid/setresuid 系同步更新 fsuid/fsgid 后恢复
原基线——这也消除了"降权后 fsuid 仍为 0"的潜在越权）；ring3 `syscall_test`
52 项断言（50 + 新增 2 项 P0-1 fork+read 回归断言）。

### P0（发布阻塞）

- **P0-1 COW/SMAP 误判**：`#PF` 重写（`arch/x86_64/pf_handler.S`、
  `kernel/pagetable.c`、`kernel/exception.c`、`kernel/panic.c`）——
  `present && write` 分支不再要求 `U/S=1`：内核态（U/S=0）写故障只有在叶子
  「present + PTE_USER + PTE_RW 已清」时才按 COW 解析（与用户态同一套
  `cow_try_resolve_*` 流程），已是可写用户页的内核写仍走 SMAP 违例；fork 后
  `read()/fstat()/getcwd()` 向 fork 前触碰过的缓冲回填不再杀进程。
- **P0-2 ext2 目录遍历死循环**：`ext2_find_dir_entry` / `ext2_remove_dir_entry` /
  `ext2_dir_is_empty` 三处外层循环补上"块内非法目录项 → 跳过本块剩余部分"的
  前进保证（与 fsck P2-8 同款），损坏镜像不再以持 `ext2_lock` 的无限循环楔死
  整个文件系统。
- **P0-3 ext2_create 回滚在 journal 卷上失效**：`ext2_create` 出错路径改为在
  刚写入 journal 队列的**内存块拷贝**上撤回目录项并再次入队（旧码用
  `ext2_read_data_block` 直读磁盘，读到的仍是创建前旧块，`de->inode == new_ino`
  永远为假，回滚是空操作），WAL 卷不再提交"指向已释放 inode 的目录项"。

### P1（随首发修复）

- **P1-A journal 满环不可区分**：`advance_head` / `journal_begin` /
  `journal_validate_transaction` 一律保留一个空闲槽（`used + n < usable`，
  事务上限 `usable - 3`），`head == tail` 只表示空；满环时崩溃恢复不再重放 0 个
  事务（含 P3-1 `journal_get_stats`）。
- **P1-B `O_APPEND` 非原子**：`syscall.c` 不再提前采样 `inode->size`；四个写路径
  （ext2/ramfs/tmpfs/fat32）各自在持有文件系统锁后、写之前设置追加偏移。
- **P1-C `mknod()` 绕过父目录 DAC**：`k_mknod` 增加 `vfs_dir_writable(dir)` 检查
  （无权限返回 EACCES）。
- **P1-D 发布工件三项**：`lead_package.sh` 与 `release.yml` 改用已签名模块
  `build/modules/signed/mod_hello.ko`（并在打包前跑 `module_chain.py audit`）；
  `RELEASE-NOTES` 的 `disk.img` 哈希按当前脚本输出重测；README「可复现构建范围」
  删去"同一 UTC 日期"这个不成立的充分条件，改为必须显式导出
  `SOURCE_DATE_EPOCH`（发布固定 `1767229261`）。
- **P1-E CI checkstyle 红**：`checkstyle.sh` 的制表符/混合缩进检查排除
  `Makefile*` 与 `*.mk`（make 配方语法要求制表符），发布提交可通过自己的硬门禁。
- **P1-F `syslog(2)` 无凭据检查**：READ/READ_ALL/READ_CLEAR 要求 euid 0
  （与 `/proc/kmsg` 0400 同口径），guest 不能再经 `syslog` 读回含 `%p` 内核
  指针的日志环。
- **P1-G 内核向"VMA 已注册未落页"地址写返回 EFAULT**：未命中路径对内核态（U/S=0）
  故障与用户态走同一套 VMA 权限校验与按需分配；不能再按需分配时（不在 VMA /
  权限不符）才走 user-copy 异常表 fixup 返回 `-EFAULT`（或非拷贝路径 panic）。
- **P1-H 先 mount 后 journal 恢复**：ramdisk ext2 启动次序改为 裸超级块读几何
  → `journal_init`（脏卷回放）→ `fsck_run` → `ext2_mount` → `vfs_mount_root`，
  恢复后的目录项/位图对内存缓存可见。
- **P1-I `pthread_cond_wait` 取消不重持锁**：新增不带取消检查的
  `futex_wait_raw`/`futex_wait_abs_raw`；条件变量等待在取消生效前先
  `pthread_mutex_lock(m)` 再 `pthread_testcancel()`（取消被禁用时解锁继续等），
  cleanup 中解锁他人互斥锁的经典问题消除。
- **P1-J `release.yml` 不可用**：新增静态门禁步骤（12 项脚本 + checkstyle +
  workflow 校验）与 QEMU 自检冒烟；资产改与手工 `release/` 同名
  （`AuroraOS-<tag>.iso/-BOOTX64.EFI/-mod_hello.ko/-src.tar.gz` +
  `SHA256SUMS`），构建固定 `SOURCE_DATE_EPOCH`。

### P2（19 项）

- 核心：`sigreturn` 损坏帧回退同步写 `tf->rcx`（SYSRET RIP）；`mmap(MAP_FIXED)`
  的 `phys_pages` 分配提前到页表校验/拆除之前并在校验循环中响应挂起信号；
  `current->sig` 惰性分配合并进 `sig_lock`（`signal_ensure_locked`，消除与
  `signal_post` 的竞态）；`sleep_mutex` 等待者改用
  `task_block_current_killable()`（只对 SIGKILL 拒绝睡眠，非 SIGKILL 信号不再
  内核忙等）；`#PF` 恢复用户 `sigaction(SIGSEGV)` 派发（#PF stub 改为与
  `exc_common` 相同的 15-GPR raw frame，`pf_handler_tail` 调用
  `exception_user_dispatch`）。
- ext2/journal/VFS：`ext2_write_sb` 改为经 WAL 的块读改写（2K/4K 块为块 0，
  1K 块为块 1）；`fd_dup2` 在单个 `fd_create_lock` 临界区内直接复制到目标槽
  （`fd_dup_into_locked`，不再经临时槽）；`sys_open`/`k_mknod` 用
  `vfs_lookup_ref` + `vfs_iput` 固定父 inode；VFS DAC 改用 `fsuid/fsgid`；
  `fstat`/`stat` 的 `st_ino` 改报 `inode->ino`（不再泄露 inode 堆地址）。
- 驱动/网络/GUI：xHCI 事件 TRB 在 `xhci_event_lock` 内拷贝；virtio-net 缓冲
  1522 字节并增加 802.1Q/802.1ad 标签剥离；AF_UNIX bind 校验父目录写权限
  （`vfs_dir_writable`）、connect/sendto 按 owner/mode DAC 检查；GUI 窗口
  帧缓冲按页取整、整块清零并以页分配路径保证页对齐；NVMe 使能超时与 probe
  失败拆除前先 fence（`CC.EN=0` 等 `CSTS.RDY=0`），fence 未确认则判 dead 并
  泄漏队列而不再回收可能仍被 DMA 的内存。
- 发布工程/CI/文档：两处 workflow 的 `\${{ github.repository }}` 转义损坏
  修正；`build.yml` 新增"两次 clean 构建 os.iso/sqfs 逐字节一致"门禁；
  `sb/` 三把 UEFI 平台私钥与模块测试私钥的公开/已泄露性质写入 README 与
  RELEASE-NOTES 并给出换钥告警；README 增补随 ISO 分发的 GRUB(GPLv3) 许可与
  源码获取途径声明。

### P3（24 项）

- journal 满环统计/`ext2` 容量日志（实报 `journal_active_capacity()`）、
  `O_CREAT` 竞争改为接管胜者（不再报 ENOSPC）、符号链接成环返回 `ELOOP`
  （新增 errno 40）、elfloader 拒绝重叠 PT_LOAD、删除死旗 `-DMODULE_SIGN_CHECK`
  （Makefile/注释/syntax_sweep）、pthread 栈大小越界返回 EINVAL、主线程槽移出
  `PTHREAD_MAX` 池（8 个可创建线程名副其实）、`pthread_join` 仅在 `waitpid`
  真正回收到 tid 时释放槽（非创建者 join 不再误报成功/留僵尸）、
  `userspace/Makefile` 补齐 fault_test/stub_test/mstress/pthread_test 与
  check/clean、`edit.c` 修正 `r<0` 死分支与 gui_poll 持续错误忙等、
  `shell.c` stdin EOF 退出（不再 `sched_yield` 空转）、`libc` printf 支持整数
  精度与 `*` 宽度/精度、kgdb RX 环取模比较与文本命令地址校验、
  RTC 世纪寄存器(0x32)、IPv6 非首片/待重组分片丢弃、`::1` 仅本地回环路径
  接受、TCP 零窗口 persist 探测、DHCP 接收缓冲 1500 字节并告警截断、
  `run.sh` 失败时显示 make 日志尾部、`build.yml` 去重 CONTRIBUTING、
  `.dockerignore` 的 `*.txt` 收窄到草稿目录、README 行数徽章重计
  （实测 129,275）。P3-21（ASLR 熵源一次播种、`/dev/random` 与 urandom 同源）
  在 LIMITATIONS 登记保留。

### 发布工程与验证

- 版本口径：`version.h`、README 徽章与 `kernel_version=`、CHANGELOG 头部统一
  **v4.15.0**；`release/` 产物（iso/loader/已签名模块/源码包/SHA256SUMS/
  RELEASE-NOTES）按新树重建。
- 回归测试：`userspace/syscall_test.c` 增加 P0-1 回归（fork 后父进程 `read()`
  回填 fork 前触碰过的栈缓冲，子进程短暂保活以保持页面共享；2 条断言，
  实测 guest 下 `[PASS] P0-1 regression: read() back-fill after fork`）。
- `setuid`/`setreuid`/`setresuid`（及 gid 族）在修改 effective id 时同步
  `fsuid`/`fsgid`，与 P2-9 的 fsuid DAC 配套、与 Linux `set_user()` 语义一致。

## v4.14.0 (2026-12-19) — 首发拦路缺陷全量修复批次（终极审查报告 P0/P1/P2）

输入是 2026-12-19 的《AuroraOS 首发正式版·终极审查报告》（4 项 P0、10 项
P1、P2 全表与 §6 发布流程项；审查对象为 v4.13.0 快照）。本批按严重度逐条
处置；**自检基线：BIOS 单核 324 项 / BIOS 2、4 核 326 项、UEFI loader 单核
325 项 / UEFI loader 四核 327 项**（较 v4.13.0 的 320/322/321/323 各 +4：
journal dirty-boot 回放自检 1 项 + guest 凭据自检 3 项）。最终以启动横幅
`All Tests Passed (N executed, M recorded, 0 failed)` 与 `make doc-check`
实测为准；仍未关闭的条目如实登记在 `LIMITATIONS.md` 的 v4.14.0 小节。
源码标注统一为 `FIXED (v4.14.0)`。

### P0（发布阻塞）

- **P0-1 journal 提交记录栈越界读**：提交记录不再把 32 字节栈对象交给按
  `block_size` 整体写出的块层，改用按块大小分配的清零缓冲承载 commit 记录。
- **P0-2 journal 崩溃恢复是死代码**：dirty 分支在调用 `journal_recover()`
  之前不再被 `g_journal_initialized == 0` 挡死；启动期 fsck 与 WAL 回放
  恢复可达，并补充「脏 journal 重启回放」自测（自检 +1）。**同批挖出并修掉
  真正让回放恒失败的根因**：descriptor/commit 记录的 CRC 把 checksum 字段
  本身算了进去，回放侧逐块校验必然失败；现在 CRC 计算排除 checksum 字段。
  P1-5：commit 记录落盘后先推进 journal head 再 checkpoint，使毒化路径也能
  回放已提交事务。P2-12：journal 自测改用隔离句柄、不再抢占全局单例。
- **P0-3 guest/root 权限分级虚设**：改为**真实降权**——guest 会话固定
  uid/euid/suid/fsuid=1000、gid/egid/sgid/fsgid=1000、零 capabilities；
  `sh_spawn` 的动态/静态两路在会话凭据下创建子任务；内核 shell 的所有内置
  命令（含重定向、Tab 枚举、/tmp pipeline 临时文件、root_only 表）在会话
  凭据下执行并真实走 VFS DAC：guest 无法 rm/写 root 拥有的文件或根目录；
  `/tmp` 为 01777，新建文件属主=当前 fsuid/fsgid；`lock` 改为 root_only；
  `/dev/sd0`、`/dev/usb/kbd0`、`mouse0` 改 0600，其余伪设备 0666；`/proc/kmsg`
  拒绝 guest 读取。root 会话保持 uid 0。另新增 3 项凭据自检。
- **P0-4 首跑任务不恢复 FPU 状态**：三个首跑 trampoline 在进入任务代码前
  从 `current->fpu_state` 恢复 FXSAVE 区域，fork/exec 的新任务首次上 CPU
  不再继承同 CPU 上一个任务的 XMM/YMM 残值。

### P1（随首发修复）

关键词清单：P1-1 munmap 大页引用计数泄漏、P1-2 `vfs_mount` 摘除负 dentry
缺 child 检查、P1-3 `sysv_ipc_exit` 判空不一致、P1-4 fsck FIX 模式无效
inode 不回写、P1-5 journal 毒化路径的已提交事务恢复不可达、P1-6
virtio-blk/NVMe DMA 目标落在内核栈、P1-7 `create_task` 占位帧窃取窗口、
P1-8 pthread 线程栈保护页、P1-9 ramfs/tmpfs rename 环检查无锁/可跳过、
P1-10 ext2 块树释放无去重。上述 P1 的代码改动已由各子代理落地，最终清单确认
**P1-1…P1-10 全部已修，无遗留 P1**；BIOS smp1/smp4 实机自检全绿，UEFI
loader 路径计数随 `make doc-check` 复核。逐条实现要点见源码中对应的
`FIXED (v4.14.0)` 标注。

### P2 / 发布工程与文档

- **P2-17（UEFI ISO 无显示）**：`Makefile` 的 ISO grub.cfg 模板新增
  `grub_platform = efi` 分支：先启用 COM1 serial + console 输出，再
  `insmod all_video`、以 `1024x768x32,800x600x32,640x480x32,auto` 顺序
  选择固件支持的模式，仅在 `terminal_output --append gfxterm` 成功时
  `set gfxpayload=keep` 把 framebuffer tag 交给 multiboot2；gfxterm 初始化
  失败时 console/serial 保持可用。BIOS 默认路径与 `GFXPAYLOAD=` 行为不变。
  **OVMF 实测**：不再出现 `no suitable video mode found`；GRUB 选中 800×600
  24bpp GOP 模式，内核日志 `drm: GOP framebuffer 800x600 24bpp initialized`、
  `drm: compositor initialized`，自检 324/324 PASS（与 BIOS 单核同数）。
- **P2-21（squashfs/ISO 不可复现）**：`scripts/build_squashfs_image.sh`
  把 staging 树固定到 2026-01-01 01:01:01 UTC（`SOURCE_DATE_EPOCH` 可
  覆盖），探测本机 mksquashfs 并传 `-mkfs-time`（必需）、`-all-time` 与
  `-processors 1`（支持时），`umask 022`；读取 epoch 后 `unset
  SOURCE_DATE_EPOCH`，避免 squashfs-tools 4.6.1 把“环境变量 + 命令行时间
  选项”判为致命冲突。`Makefile` 的 iso 目标固定 `iso/` 暂存树 mtime，并把
  `SOURCE_DATE_EPOCH` 传给 `grub-mkrescue`；由于上游 GRUB 2.12 的
  grub-mkrescue 不认该变量（会把 `time(NULL)` 写进卷日期与时间戳 UUID），
  另加仅构建期使用的 `scripts/fixed_time.c` → `build/fixed_time.so`
  （LD_PRELOAD、`TZ=UTC`）把 grub-mkrescue 的 `time()` 固定。字节可复现的
  范围条件见 README「可复现构建范围」。收尾追加自写
  `scripts/normalize_iso.py`：把 grub-mkrescue 内部目录的 ISO9660/Rock Ridge
  日期字段钉到同一 epoch，并只清零 `efi.img` 的 FAT 空闲簇及其后未被目录树/
  引导目录/CE 引用的填充扇区（这些位置原本带进程内存残值）；连续两次
  `make iso` 的 `aurora.sqfs` 与 `os.iso` sha256 实测完全一致，归一化后
  OVMF+GRUB 仍启动 324/324 并取得 800x600 24bpp GOP 帧缓冲。
- **P2-10（symlink 持久化口径）**：ramfs/tmpfs 的内存 symlink 仍支持；
  ext2/FAT32 不支持持久 symlink，`vfs_symlink` 改为返回 `EOPNOTSUPP`（不再
  在磁盘上留下空普通文件）；squashfs 只读镜像里的 symlink 可正常解析。
- **P2-19（`.bootstub` 永久 RWX）**：`.bootstub` 改为独立 2 MiB 对齐的 R E
  段；启动后 `entry.S` / EFI loader 把它改为 RW+NX 并启用 `EFER.NXE`，链接器
  的 `LOAD segment with RWX permissions` 警告消失。同批把 `gdt_descriptor`
  移入 `.data`、kgdb 两条 `movabs` 改 RIP 相对 `lea`，并把 `.bootstub` 的
  `__lma_*` 绝对指针表声明为 `ABSOLUTE(...)`、GDTR 基址改为运行时填写；
  最终 ELF 的 `.rela.dyn` 中指向 `.bootstub` 的重定位为 0（脚本核验）。
  GNU ld 仍会对 `.bootstub` 打印一条保守的 `creating DT_TEXTREL` 诊断，
  但产物中没有对应的动态重定位；该页保留可写（内含引导页表）故为 RW+NX。
- **P2-7 / P2-15 / P2-20**：sleep_mutex 阻塞者可被 SIGKILL 终止；`fd_send`
  改为先清槽再释放（关闭 UAF 窗口）；`lock` 纳入 root_only（见 P0-3）。
- **P2-16 / P2-22 / P2-24**：ld.so 对 DT_HASH 的 dynsym 计数加镜像内校验；
  EFI loader 首启 enrollment 只扫描 loader 所在卷的 `enroll/*.auth`；普通
  sysretq 出口补 RSP 规范形校验。
- **P2-1…P2-24 全表**：已由各子代理落地（源码均带 `FIXED (v4.14.0)` 标注；
  逐条问题描述见审查报告 §5 与源码注释）。其中发布工程两项 P2-17/P2-21 见上，
  P2-10/P2-16/P2-19/P2-22/P2-24 见上/下，其余磁盘、内存、DMA、VFS、信号、
  网络与 USB 项同批修复；没有遗留的 P0/P1/P2 项，仅保留 LIMITATIONS
  「已知限制 / 未覆盖验证条件」中登记的边界项。
- **P3（构建并行口径）**：删除「`make -j8 userspace` 仍可并行」的不实注释
  与 285 行附近冗余的 `.NOTPARALLEL: $(USER_BINS) $(EMBED_SRC)`；保留顶部
  无先决条件的 `.NOTPARALLEL:`（整个 make 实例串行），文档改为「构建需
  串行」。
- **版本口径**：`version.h`、README 版本徽章与机器可读
  `kernel_version=`、CHANGELOG 头部三者统一到 **v4.14.0**；修复 CHANGELOG
  头部仍写「当前 v4.12.0」的漂移。
- **文档诚实性**：guest/root 权限边界、模块签名测试密钥的演示性质、
  KASLR 熵上限、UEFI ISO 的显示/serial 回退与 squashfs 可复现范围按修复
  后事实重写；审查报告新增的残留项登记进 LIMITATIONS.md。

## v4.13.0 (2026-12-19) — 深度审计报告全量修复批次（P0 x4、P1 x23、P2 关键项 + 核验报告 §7/§9）

输入是两份关于 v4.12.0 快照的独立报告：`AuroraOS_v4.12.0_深度审计报告.md`
（4 P0 / 23 P1 / ~40 P2 / ~60 P3）与 `AuroraOS-v4.12.0修复核验报告.md`
（§7 新发现 9 项、§9 建议）。本批按严重度逐条修复，源码标注统一为
`FIXED (v4.13.0)`；自检基线保持 320（BIOS 单核）/ 322（BIOS 四核）。

### P0（用户态可触发的内核堆 UAF / double free）

- **P0-1 fd_get 无引用保护**：新增 `fd_get_file()` / `fd_put_file()`——槽位查找与
  `filp->refcount++` 在同一个 `fd_create_lock` 临界区内完成（与 `fd_close()` 清槽
  同锁），syscall.c 全部 20 处、file.c 5 处、pipe/shell/selftest 调用点改成
  fget/fdput 协议；`sys_mmap` 去掉 get-then-dup 窗口。
- **P0-2 journal 双 kfree**：dirty 恢复分支删掉提前的 `kfree(io_buf)`，失败路径
  单独释放、成功路径走公共出口。
- **P0-3 console 重定向无锁**：新增 `console_redirect_lock` 保护
  active/buf/len 状态；`console_putc` 捕获在锁内完成；`redirect_end` 锁内摘除
  缓冲、锁外 `kfree`；`redirect_begin` 锁外分配。
- **P0-4 AF_UNIX refcount 混合**：`struct unix_sock` 新增 `owner_refs`（fd/accept
  队列/fork 的属主引用），close 以「最后一个 owner」为 teardown 条件（与在途
  op 引用解耦），对象在总 refcount 归零时释放；listener 关闭时未 accept 的子
  连接改走 `unix_close()`。

### P1（确定性的逻辑错误 / 竞态 / 安全边界）

- **P1-1 栈金丝雀**：Makefile 加 `-mstack-protector-guard=global
  -mstack-protector-guard-symbol=__stack_chk_guard`（不再读物理地址 0x28）；
  `stack_protect_init`/`__stack_chk_fail` 标 `no_stack_protector`。
- **P1-2 DF**：syscall/异常/IRQ0/1/12/#PF/kgdb 入口第一条加 `cld`。
- **P1-3 sysretq 规范形**：sigaction 安装与信号投递、sigreturn 恢复三处校验
  handler / RCX(RIP) / RIP / RSP 为规范低半地址，非法帧回退到保存上下文。
- **P1-4 guest 权限分级**：kernel shell 命令表新增 `root_only` 字段
  （mod/blktest/blkverify/fsck/kill/poweroff/reboot），guest 执行返回权限拒绝；
  自动测试驱动（interactive_shell_test.py / serial_cmd.py）支持 root 密码登录，
  verify_s4/m7/l7 相应改用 root。
- **P1-5 vma_set_prot_range**：头部切分把新权限写到新节点 `nn`（原来写到区间
  外的 `v`）。
- **P1-6 swap PTE**：`unmap_page`/`map_page` 对 swap 条目清 PTE 并释放槽位。
- **P1-7 swap-out 排除文件页**：新增 `vma_is_anonymous_at()`，只换匿名私有页。
- **P1-8 调度窃取窗口**：改为 finish_task_switch 模式——切前不动 `current`、
  全程 IF=0、per-CPU 槽记录 (prev,next)，新任务栈上的 `sched_finish_switch()`
  （新增 `task_first_run` / `syscall_first_run` / `user_first_run` 入口）发布
  current、清 prev 的 on_cpu、释放其 running 引用；移除 exit_pending 的重复 put。
  同时修复 P2-7（prev==自己）。
- **P1-9 task_free**：入口处先置 TASK_DEAD 并摘除 pid_table 槽位。
- **P1-10 阻塞丢唤醒**：`task_block_current()` 在 rq->lock 内置 BLOCKED 后重测
  可投递信号（signal_post 先原子 OR pending 再读 state），有信号则不睡。
- **P1-11 kill 线程扇出 / 进程组**：members 数组扩大到 MAX_THREADS_PER_GROUP+1；
  组杀改为无固定上限的 leader 扫描；「存在但无权限」返回 EPERM。
- **P1-12/13 FAT32**：`fat32_set_cluster` 增加全局 FAT 锁（跨 alloc/chain/inode
  四种入口共用）；`fat32_store_dir_entry` 纳入 `fat32_dir_lock`。
- **P1-14 UEFI KASLR**：回滚循环 `j < loaded_last`（不再 FreePages 未分配的段）。
- **P1-15 VFS 权限**：新增 `vfs_dir_writable()`（W|X），用在 mkdir/rmdir/unlink/
  rename/symlink/open(O_CREAT)；`vfs_chmod`/`sys_fchmod` 限 root 或 owner。
- **P1-16 dentry 借用**：vfs_lookup 对当前 inode 持 inode 引用（`cur_ino_pin`）。
- **P1-17**：`fd_fork_inherit` 全程持 `fd_create_lock`。
- **P1-18/19**：pthread barrier 先读 seq 后计数、count 原子复位；attr-detached
  线程写 `reap_tid` 进入回收扫描。
- **P1-20/21/22**：fork 固定 flags=0；PROT_NONE 清 PTE_USER；select NULL timeout
  不再立即返回。
- **P1-23**：api.md 标注 4 个幽灵 syscall、README 删 exit_group、smoke_test.py
  KASLR 断言对齐、full_smoke.sh 构建失败 fail-closed。

### P2（正确性/并发/限额，选做关键项）

- P2-6 mprotect 同步 swap PTE 权限位；P2-12 recvfrom 错误不再吞成 0；
  P2-13 pselect6 按 timespec 解析；P2-14 F_DUPFD 实现 minfd；P2-9 见 P1-8；
  P2-16 pread/pwrite/sendfile 用私有 file 副本不改共享 offset；P2-17
  mincore/sigaltstack/get_robust_list/sched_getparam 写输出并报 EFAULT；
  P2-18 负 dentry 解析互斥；P2-20 /proc/kmsg 改 0400；P2-25 无缓存 FAT 走设备
  读；P2-27 LISTEN/SYN 不再报 POLLHUP；P2-33 ANSI 参数饱和；P2-34 exec 失败回收
  注册的 VMA；P2-41 key_delete 清各线程 TSD；P2-42 .dockerignore 补漏；
  P2-11 停止态对默认终止信号恢复；P2-38 libc 堆加自旋锁。

### 第二批（提交 9b21e3f 之后的剩余清理）

- **P2-8** `shmat()` 显式地址与现有 VMA 重叠检查（EINVAL）。
- **P2-19** procfs 每 open 生成一次快照（filp->private_data，close 释放），
  缓冲由 4 KiB 提升到 64 KiB（不再截断 /proc/interrupts，分页读无撕裂）。
- **P2-21** fsck_fat32 目录栈动态翻倍扩容；push_dir 失败置 fatal 中止 FIX。
- **P2-22** ext2 分配/释放位图、GD、超级块写全部检查返回值并回滚内存计数。
- **P2-23** journal checkpoint 部分失败后毒化 journal（写 dirty JSB，拒绝新事务，
  下次挂载回放已提交事务）。
- **P2-24** ext2_create 失败回滚时清除已写入的目录项（不再指向空闲 inode）。
- **P2-25**（已修）fat32 无缓存 FAT 走设备读；**P2-26** ext2 直写兜底区分
  journal「被占/毒化」(EIO) 与「不存在」。
- **P2-27/28** TCP poll 状态修正；UDP 收包改为每数据报精确 kmalloc（上限 65535），
  出队/丢弃/关槽均释放，不再 2048 截断。
- **P2-33/34/35/36/37/38/39/40/41/42** 见第一批；本批新增：KGDB b/d/Z0/z0 地址
  校验；模块卸载依赖扫描纳入 LOADING；sh_spawn 通过 spawn 钩子在发布前安装
  重定向 fd；pthread futex 等待 50ms 分片并在返回后检查取消；ld.so 主程序
  PT_DYNAMIC 与全部动态表指针 in-image 校验、DT_HASH 先校验后解引用。
- **核验报告 §7**：#2 per-CPU `g_create_task_errno`；#3 `tlb_defer_lock` 统一
  先锁后 CLI；#4 CHANGELOG 50 passed；#5 mem.h 注释如实；#7 FIONREAD 只计
  已提交行（并修 `console_has_input` 重复 unlock）。

### 第三批（非重构类剩余项）

- **P2-3** `cow_try_resolve_4k` 校验叶 PTE_USER（非法返回 -1 → SIGSEGV，不再
  可能进入写回 RW 的缺页风暴）。
- **P2-5** `user_page_present` 页表遍历持 `pt_lock`（并发 munmap 下不再读已回收表页）。
- **P2-15** 移除 sys_read/sys_write/getdents/pread/pwrite 外层宽 STAC 窗口（VFS
  iobuf + ucopy 已做细粒度保护）。
- **P2-30** xHCI `CSZ=1`（64 字节上下文）不再带错位布局驱动，明确拒绝并登记限制。
- **P2-32** xHCI Interval 按 USB 速度换算（HS `2^(bInterval-1)`、FS/LS ×8、SS 原值）。
- **P3 #2** #OF 映射 SIGFPE；**#3** panic crash.dmp 加 O_TRUNC；**#4** 删除 strcmp
  调试打印；**#6** slab_get_stats `total_alloc` 真实计数；**#9** rbtree.h 注释
  纠正（非 LLRB）；**#13** nanosleep 循环直到到期（虚假唤醒不提前成功）；
  **#14** getdents64 显式 fd 范围检查 + getcpu 无效指针 EFAULT；**#16** dup2 清
  FD_CLOEXEC；**#18** mkdir 应用 mode&~umask；**#42** elf_apply_jmprel 失败返回
  -1；**#44** root 失败重试延时 + `lock <口令>` 不写入命令历史；**#47** fopen
  全串识别 '+'（"rb+" 等）+ printf 宽度/精度解析饱和（不再 signed int 溢出 UB）。

### 核验报告 §7 / §9

- 组杀截断与 EPERM 语义（§7 #1）、FIONREAD/console/CHANGELOG 等文档项随本批处理
  或登记于 LIMITATIONS。P3 大项（W^X 恒等区、KASLR E820 校验等）见 LIMITATIONS
  的「v4.13.0 仍未做」清单。

## v4.12.0 (2026-12-13) — 收尾批次：v4.11.0 核验报告 §8 全部 16 项 + 5 项部分修复 + P3 归档项

输入是 2026-12-12《AuroraOS v4.11.0 修复核验报告》。该核验认可 12 项 P0 全部真实修复，
但列出三类残留：**§8「修复引入/暴露的新问题」16 项**（前 4 项建议优先处理）、
**被下调为「部分修复」的 5 项**（P1-1/P1-9/P1-20/P1-36/P2-15），以及 **P3 质量债**里
仍标「未修复」的条目。本批把这 16 项全部处理完，5 项部分修复全部补齐，并顺手清掉
一批 P3 与 §11 第二轮发现。源码标注统一为 `FIXED (v4.12.0)`。

### 修复（§8 前四项：核验报告建议优先处理）

- **§8 #1 ≠ P1-9 vfork 父进程永久挂起**：v4.11.0 把 `vfork_done` 清零前移到
  `sched_start_task()` 之前，但父进程在 publish 与 `task_block_current()` 之间仍是
  TASK_RUNNING，子进程在此窗口 exec/exit 时的 `task_wakeup()` 是**文档化的 no-op**，
  父进程随后阻塞且再无人唤醒（比修复前「停摆到子退出」更糟，因为 exit 的补偿唤醒
  以 `vfork_done == 0` 为门而父进程已清过它）。新增
  `task_block_current_unless()`：把「条件重测」与「发布 TASK_BLOCKED」放进**同一个
  `rq->lock` 临界区**，生产者的 `task_wakeup()` 取同一把锁，因此不可能双方都错过。
  另加 `vfork_wait_pid` 身份门：唤醒必须来自**本次** vfork 的子进程，消除了「上一个
  vfork 的子进程迟到 exit 会伪唤醒父进程、使其在子进程仍共享地址空间时继续运行」的
  窄窗口（vfork 的全部意义所在）。
- **§8 #2 ≠ P2-15 `signal.c` sigframe 裸拷贝**：用户栈上最后两处 `stac()/memcpy()/clac()`
  改为 `ucopy_to_user()`（走 `__ex_table`）。CLONE_VM 兄弟线程在「校验 → 拷贝」之间
  munmap 用户栈时，内核态 not-present #PF 现在被 fixup 成 -EFAULT 并走既有的
  `do_signal_default()` 失败分支，不再 panic；同时把已发布的半成品帧的
  `saved_rip/saved_rsp` 清掉，避免后续 sigreturn 恢复到错误上下文。
  `pipe.c` 里同一模式的裸 `stac/memcpy` 一并删除（那里按 VFS 契约本就只接内核缓冲）。
- **§8 #3 ≠ P1-20 FAT32 四把自旋锁跨可睡眠 I/O**：`fat32_fsinfo_lock` /
  `fat32_alloc_lock` / `fat32_chain_lock` / `fat32_dir_lock` 与 per-inode
  `write_lock` 全部换成新的 `kernel/sleep_mutex.c`（阻塞互斥）。该原语把
  `block_dev.c` 的私有实现提升为共享对象：FIFO 等待队列、`task_block_current()` 在
  队列锁内发布 BLOCKED、unlocker 转移所有权后 `task_wakeup()`。**block_dev 的等待
  链表同时从 LIFO 改为 FIFO**（§8 #11：头插 + 「唤醒最老等待者」注释相反，负载下
  老兵可被无限超越）。新增启动自检 `[PASS] P1-20: sleep mutex protocol
  (held/transfer/FIFO)`。
- **§8 #4 secboot `rotate` 不产出 dbx 载荷**：`rotate` 记录吊销条目却从不写
  `dbx-<serial>.der`，全新 `gen-platform` 目录「rotate → enroll」**不产生 dbx.auth**
  （仓库里靠历史遗留 der 文件掩盖）。三层修复：吊销条目内嵌 `der_b64` 使状态自包含；
  `rotate` 写侧文件；`enroll` 对「有条目但取不到载荷」**硬失败**（此前静默跳过 =
  生成一份漏掉吊销项的 dbx.auth，即固件仍信任本平台自以为吊销的证书）。实测：
  `gen-platform → rotate → enroll` 现在产 `dbx.auth (1 revoked cert)`；删掉侧文件仅靠
  `der_b64` 仍可产；两者都缺时报错退出且不写 dbx.auth。

### 修复（§8 其余 12 项）

- **#5 ≠ P1-36 `sys_recv`/`sys_recvfrom` 假 EOF**：`read()` 在 v4.11.0 修好但 recv 族
  没同步——UDP 无数据返回 0、TCP 无数据也返回 0。现在两者按 `sys_read` 的同一政策：
  空队列 EAGAIN，`0` 只代表真正的零长数据报；TCP 用 `tcp_peer_closed()` 区分真 EOF。
- **#6 ≠ P1-1 锁纪律两套并存**：`mem.c` / `console.c` 在 v4.11.0 改成「先抢锁后 CLI」，
  与 `mcs_lock.h` 的 `spin_lock_irqsave_ex`（先 CLI）矛盾。**「先抢锁后 CLI」是不安全的**：
  MCS 用「当前任务是持有者」判递归，中断不改变当前任务，因此落在这一个指令窗口里的
  IRQ 会被判为递归而**走进临界区**（signal.c 记录的 S-C3 就是这个机制）；对
  buddy_lock 而言 IRQ 路径确实会分配，属真实的内存损坏窗口，而非理论问题。两处统一
  改为 `spin_lock_irqsave_ex`。当初促成那次改动的是 TLB shootdown ACK 饥饿，而它已由
  P0-5 的延迟释放队列兜底（等不到 ACK 只延迟归还一页，绝不 UAF/死锁）。
- **#7 ≠ txq 满时 close 的 FIN 被丢**：`tcp_txq_push()` 失败时 FIN 既未入队也未置
  `fin_sent`，于是对端收不到 FIN（回落到 60 s reaper），且 v4.11.0 的 FIN 重传因以
  `fin_sent` 为门而**永远无法武装**。控制段（无载荷 FIN/RST/SYN）现在可动用 16 帧保留额，
  数据段仍受原上限约束——内存上界不变。
- **#8 ≠ MAX_TASKS 全局闸门包含内核线程**：新增每线程组上限
  `MAX_THREADS_PER_GROUP = 64`（`sched_thread_count()` 含 zombie，否则「只 clone 不 reap」
  可绕过），并把「表满」与「分配失败」区分开：前者 `EAGAIN`（可重试），后者 `ENOMEM`
  （此前一律 ENOMEM，把临时线程上限报成永久性内存耗尽）。
- **#9 `architecture.md` 自相矛盾**：§7.4 新文本与同文件 4 处「AP 不执行任务」旧文本
  并存，另 :201「模块签名占位 XOR」、KASLR「未实现」均为 v4.7.x 前的旧叙述。
- **#10 TCP 每包两次 kmalloc → 登记**：txq 帧 + 以太帧的翻倍开销是「性能换正确性」的
  有意取舍（P1-35 把发送移出 `tcp_lock` 的代价），此前未登记；已写入 LIMITATIONS。
- **#11 block_dev 等待队列 LIFO**：见 §8 #3（改为共享 sleep_mutex，FIFO）。
- **#12 `fd_udp_set_port` 无锁写 fd 槽**：P0-11 覆盖了 close/dup2/fork 但漏了 bind。
  读槽→判类型→写回三件事现在同一个 `fd_create_lock` 临界区，兄弟线程 close 不再把
  槽位"复活"、绑不同 socket 也不再覆盖别人的条目。
- **#13 `tools/keys/README.md` 表述过宽**：`.dockerignore` 只排除 `tools/keys/sb/`
  （容器内 `make iso` 需要模块签名测试密钥），原文写成「排除 `tools/keys/`」。
- **#14 seccomp ABI/fork 继承缺回归**：`syscall_test` 增加 seccomp 过滤器继承与
  ABI 参数断言，修复不再是「无护栏」。
- **#15 `drm.c` damage 注释不实 + 四死字段**：注释声称「damage consumed by this frame」，
  但 `dirty` 从不被读、`dirty_region_*` 四字段零使用。注释改为如实说明（该合成器无
  per-window backing store，每帧都从窗口表重建，故全量重绘），死字段删除，
  「全帧重绘」登记进 LIMITATIONS。
- **#16 台账称「延迟/泄漏计数在 /proc 可查」但无消费者**：新增 `/proc/tlb`，输出
  `deferred_pending/capacity/released/leaked`（实测可读，见「验证」）。

### 修复（核验报告下调为「部分修复」的 5 项，全部补齐）

- **P1-1** 见 §8 #6（锁纪律统一）。**P1-9** 见 §8 #1。**P1-20** 见 §8 #3。
  **P1-36** 见 §8 #5。**P2-15** 见 §8 #2。

### 修复（P2 / P3 / §11 第二轮）

- **P2-22 pipe 自制 cmpxchg 锁**：TAS 锁无公平性、无持有者身份、诊断不可见，是内核里
  最后一个私有锁实现，改为 `spinlock_t`（MCS），40 处调用点不动。
- **P2-27 / P2-40**：见下「仍未做」（结构性重构，工程量与回归面超出本批范围，
  但已在 LIMITATIONS 明确登记为长期项而非「已完成」）。
- **§6.A A1 FIONREAD**：原来只要有输入就返回 1，现在返回控制台**真实可交付字节数**
  （排队行长度 + 正在编辑的行），`FIONREAD` 驱动的缓冲区估算不再基于谎言。
- **§6.A A3 kill(-pgid) / kill(0) / kill(-1)**：负数 pid 过去一律 EINVAL，POSIX 作业
  控制无法工作（shell 的 ^C 只能打到前台进程本身，管道杀不掉）。现在按进程组解析
  （-1 = 广播），按**组长**投递以保持「每进程一次 + 线程组扇出」语义；权限检查下沉到
  每个目标（`cap_can_kill()` 对非正 pid 改为「交由 do_sys_kill 逐目标裁定」，否则
  任意用户可打任意组）。同时 `kill(pid, 0)` 不再是 EINVAL，而是 POSIX 的
  **存活探测**（shell/库都用它判进程是否还在）。
- **§6.A A6**：9 处 `if (!current) { current->... }` —— 守卫内解引用刚刚判空的指针，
  改为直接返回。
- **§6.A A9**：`strtok()` 新增 `strtok_r()`（可重入形式，`strtok` 变成它的薄包装）；
  errno 仍为每进程（见 LIMITATIONS：用户态 ABI 无 TLS 块，FS 基址被内核金丝雀占用）。
- **§6.B B3**：`net.h` 里一组死的 UDP fd 编码宏（`UDP_SOCKET_PORT_MASK`/`SLOT_*`/
  `GET_PORT`/`GET_SLOT`/`MAKE`/`IS_UDP`）删除——真实编码是 `syscall.h` 的 `FD_UDP_MAKE()`，
  而 `UDP_SOCKET_MAKE(port)` 甚至无法编码它自己 `SLOT_SHIFT` 描述的槽号。
- **§6.B B7 `/dev/random` 与 `/dev/urandom` 同一实现**：软件回退是单次 TSC 播种的
  xorshift64*（可预测）。现在两者都用内核 ChaCha20 池（`aslr.c`）；`/dev/random`
  只在池**拿到过 RDRAND** 时立即服务，否则等一段**有界**时间（≤20 ticks）后降级并告警
  ——绝不无限期睡在内核态（v4.6.0 修掉的缺陷）。新增 `sched_sleep_ticks()` 供非
  syscall 路径做有界睡眠。
- **§6.B B9**：`smp.c` 里 3.9 KB 的 `static const uint8_t trampoline_code[]` 死数组删除
  （`build_trampoline()` 才是真实实现，两者长期并存且死的那份 lgdt 从来不对）。
- **§6.D D10 锁屏任意输入即解锁**：解锁现在需要口令（`lock [passphrase]`，默认
  `unlock`），输入时遮蔽回显（`console_set_echo_mask`），错误则保持锁定并重绘。
  如实声明：这是**防旁人的屏幕锁**，不是认证边界（无密码数据库、重启即清），
  已写进 LIMITATIONS。
- **§6.D D14 动态链接 exec 丢 argv**：`exec_elf(path)` 的公开签名根本没有 argv，
  内核 shell 走动态分支时只传 `argv[0]=path`，`exec /dynhello a b` 里 a/b 全部丢弃
  （shell 注释自认）。新增 `exec_elf_argv(path, argv, envp)`，动态与静态分支都收到
  真实向量，`exec_elf()` 保留为兼容包装。
- **§6.E E4 `PAGE_SIZE` 多处定义**：现统一到 `include/types.h`（`mem.h` / `pagetable.h`
  只保留受 `#ifndef` 保护的别名）。
- **§11.2 MCS 全零面包屑**：`mcs_slot_alloc()` 过去先置位 used 再说填帧，TLB 放弃路径
  的「谁持有锁」诊断因此会打印 `holds lock 0x0 (caller 0x0, enqueued=0)`——什么都没
  指出。现在**拿到槽位的那一刻**就写入 lock/caller/owner（必须在 CAS 之后：写在
  CAS 之前会被在中间抢占同一槽位的 IRQ 覆盖，实测会触发 stage-8 panic），
  `spin_unlock()` 也会跳过尚未发布 node 的帧。诊断现在报
  `target CPU 3 slot 0 holds lock 0x…(caller 0x…)`。
- **§11.4 分配器无 malloc 注解**：`kmalloc()` 加 `__attribute__((malloc))`；
  `alloc_pages()` 明确**不加** `alloc_size`（参数是阶不是字节数，加了就是撒谎），
  理由写在声明处。

### 验证

- 干净串行全量构建（WSL，`make -j1 WERROR=1`，内核必须串行）：exit 0，**0 error、
  0 C 警告**，仅 3 条与本批 diff 无关的既有 ld 警告（`gdt.o` 只读段重定位 /
  RWX LOAD 段 / PIE 的 DT_TEXTREL）。
- QEMU/KVM 实测（BIOS + GRUB ISO）：单核 `All Tests Passed (320 executed, 320 recorded,
  0 failed)`（v4.11.0 为 318，+2 = sleep_mutex 自检 + kill 组/探测自检）；
  四核 `322/322/0`（v4.11.0 为 320）。
- ring-3 回归：`SYSCALL-TEST: 50 passed, 0 failed`；`fault_test 4 passed, 0 failed`；
  `pthread_test: ALL OK`（含 shared fd / cleanup / pthread_kill / join-self EDEADLK）。
- 运行时新增证据：`cat /proc/tlb` → `deferred_pending: 0 / capacity: 256 /
  released: 0 / leaked: 0`；四核启动日志中的 MCS 面包屑已带真实 lock/caller。
- **本批自己踩到并修掉的一个回归**：MCS 帧预填充最初写在 CAS 之前，被「CAS 前插入的
  IRQ 抢走同一槽位」的场景打穿——实测 `MCS LOCK PANIC: stage=8 … node=0`。改为 CAS
  之后填充 + `spin_unlock()` 跳过 node 未发布的帧后消失。此事同时说明 §11.2 的诊断
  并不是装饰品：它直接定位了这次 panic。

### 仍未做（诚实记录，均已登记）

- **P2-27**（fs lookup 双写并存）、**P2-40**（fs.h/fat32.h 结构重构）、**§6.E E2**
  （`emit_dirent` 七份副本合并）：结构性重构，回归面覆盖四个文件系统 + 全部分区路径，
  本批不硬做；LIMITATIONS 明确登记为长期项。
- **§6.D D5/D6/D7/D8**（ECDSA 模偏差/low-s、ASN.1 高标签号、RFC 6979 续推、KDF）：
  密码学实现层面的加固，需要专门的向量测试（`scripts/rfc6979_check.py` 已在仓库），
  未在本批改动；LIMITATIONS 保留如实条目。
- **§6.D D15**（`run_pipeline` 竞态）、**§6.D D16**（文档口径残留）、**§6.E E5/E7/E9–E14**、
  **§6.C C1/C7**：质量债/性能项，逐条仍以「成立」状态留在 LIMITATIONS 与审查报告里，
  不假装已修。
- 实体机 / 实体固件 Secure Boot / GUI 逐帧目视 / 真实网卡互传：同前，未做。

---

> 更早的版本（v4.1.5 – v4.11.0）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。
