# CHANGELOG 归档（v4.1.5 – v4.11.0）

> 从 `CHANGELOG.md` 拆出：主文件只保留最新一版，这里保存全部历史发布段落，
> 格式与主文件一致，按时间倒序。新增条目请写进主文件，不要写在这里。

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

> 更早的版本（v4.1.5 – v4.11.0）就在本文件下方；最新一版在 `CHANGELOG.md`。

---

## v4.11.0 (2026-12-12) — 第三方深度审查修复批次：12 P0 / 42 P1 / 65 P2 / ~95 P3 全量回应

以第三方 2026-12-12《AuroraOS 全面深度审查报告》为输入，逐条在真实代码上复核、
修复并在真实启动的 QEMU（BIOS `-smp 1/4`，KVM）上回归。逐条处置台账（修复/降级/
不成立 + 证据）见 [`docs/AUDIT-FIX-REPORT-v4.11.0.md`](../AUDIT-FIX-REPORT-v4.11.0.md)。
源码里本批修复统一标注 `FIXED (v4.11.0)`。

### 修复（内存安全 / 可靠性，P0）

- **P0-1 `sys_pipe()` EFAULT 回滚双重释放 + UAF**：回滚只保留两次 `fd_close()`
  （引用计数已保证 ring/inode/filp 各释放一次），删除对已释放内存的 `ri->priv`
  读取与对 ri/wi 的重复 `kfree`；pipe 直接构造的 filp 以 refcount=1 起步，
  `vfs_close()` 不再把"legacy 零引用"当最后引用。
- **P0-2 `pipe_create_internal()` 半失败 UAF 写 + 双重释放**：已发布的 fd 经
  `fd_close()` 释放，未发布端直接释放，ring 恰好释放一次；`pipe()` 在 fd 表耗尽时
  返回 EMFILE（此前是裸 -1、errno=0）。
- **P0-3/P0-4 `symlinkat`/`newfstatat` 裸用户指针**：先 `strncpy_from_user` 到内核
  缓冲再解析，非法指针返回 EFAULT 而不是内核 #PF panic。顺带发现并修复根因更深
  一层的问题：`vfs_open()` 没有 O_CREAT 分支，导致**新建符号链接永远失败**
  （EACCES）——新增 `vfs_symlink()` 经父目录 create 创建 inode 并挂 symlink_target。
- **P0-5 TLB shootdown "放弃后仍释放旧页"**：`smp_tlb_shootdown*()` 返回"是否全部
  确认"；`pagetable.c` 增加有界（256 项）延迟释放队列，按目标 CPU 的 full-flush
  确认代数回收，`TLB_BUSY_SPINS` 提到与 ACK 预算同量级；同一不变量扩展到
  `sys_munmap`/brk/MADV_DONTNEED/shm/swap/exec 旧地址空间回收（未确认则保守泄漏 +
  限流告警，绝不把页还给 buddy）。
- **P0-6 panic 帧枚举错位 2 槽**：v4.9.3 给 exc_common 增加 RBX/RBP 后 C 侧枚举
  未同步，全部 panic 报文错位。补齐枚举 + 编译期 `_Static_assert` + 启动自检真实
  解码（新增 1 项自检）。
- **P0-7 `fsck_fat32` 固定 512 字节缓冲 + LBA 换算**：几何 fail-closed
  （`bps == 设备逻辑扇区`，与 FAT32 主驱动一致）、按真实扇区分配缓冲、LBA 全部字节
  级换算，并补 FAT 容量/保留区/FSInfo 归属校验（伪造/截断卷不再被"修复"写坏）。
- **P0-8 drm 合成器零锁**：唯一 `g_gui_lock`（irqsave）覆盖窗口链表/active_window/
  cursor；渲染改"锁内快照 + 锁外绘制"、销毁改"锁内摘链 + 延迟回收"，IRQ 只锁存，
  不再在中断里遍历链表/重绘。
- **P0-9/P0-10 xHCI 超时释放仍被控制器占有的 DMA / USB 热拔悬挂 HID**：超时只泄漏
  并把端点/控制器标 dead；热拔在 `kfree(usb_dev)` 前摘除 hid/storage 条目（storage
  侧换 fail-closed bdev 回调），下一次 `hid_poll()` 不再解引用已释放对象。
- **P0-11 `fd_close()`/`fd_dup2()` 无锁修改共享 fd 表**：槽位清空/交换进
  `fd_create_lock` 临界区（资源释放移到锁外），dup 的引用获取与槽位分配同临界区；
  CLONE_FILES 并发 close 不再双重释放。
- **P0-12 签名私钥入库（含 UEFI PK/KEK/db）**：`tools/keys/sb/` 补显式
  "TEST KEY / 已泄漏"警告；`platform.json` 清理 6 条自我吊销重复条目并加
  `test_keys`/`note`；私钥生成脚本 chmod 0600；`.dockerignore` 排除
  `tools/keys/sb/`（保留构建必需的模块测试密钥，见该文件注释）。

### 修复（P1 批次，详见台账）

- **进程/系统调用**：poll/select 补 `sleepers_inc` 配对与 EINTR、vfork 唤醒清零
  前移、waitpid EINTR、5 处 task 引用泄漏、task_free 释放 seccomp、sigaction 失败
  路径 errno、RLIMIT_AS/RLIMIT_CPU 真实生效（DATA/STACK/NOFILE 仍列后续）、read()
  的 UDP/TCP 假 EOF、`PR_SET_SECCOMP` ABI 与 fork 继承。
- **文件系统**：journal block_size 取真实超级块值（4K 块 WAL 不再静默失效）、
  fat32/squashfs 失败路径泄漏、squashfs 符号链接、fat32 LFN 别名、FAT32/EXT2 写
  路径 I/O 移出长临界区（block_dev 同步改阻塞互斥）、journal owner/容量原子、
  W∧X 拒载 + 模块 section 级 RO+X/RW+NX、模块加载锁、FSInfo 单锁 RMW、
  tmpfs/ramfs 稀疏写上限。
- **驱动/GUI**：NVMe/virtio/xHCI 关中断忙等改为锁外等待、LAPIC 伪中断 0xFF 不再
  EOI、virtio 队列尺寸写回、串口 IRQ 有界 TX、控制台/键盘/合成器并发。
- **网络**：IPv6 `X::Y` 解析重写、TCP 发送移出 tcp_lock + RFC 6298 RTT/RTO 接线、
  SACK 陈旧块、监听 socket 关闭泄漏、FIN 重传、UDP 端口冲突、DHCP 每轮新 xid、
  SO_KEEPALIVE/SO_SNDBUF 生效。
- **引导/用户态**：Secure Boot 状态 fail-closed、内核镜像一次读入消除校验/加载
  TOCTOU、`.sig` 严格长度、尊重显式关闭的 SecureBootEnable、ld.so 库槽位按真实
  尺寸推进 + 失败路径归还、内核 shell 借用 inode 改 `vfs_lookup_ref` + iput
  （目录枚举与 Tab 补全改经目录文件描述符，reference-safe）。

### 修复（P2/P3 批次，摘要）

- 内存/并发：内存分配器"先 cli 后抢锁"→先 lock 后 irq_save；COW 克隆批量
  shootdown；AP 独立 RSP0 栈；`map_page` 的用户映射 paddr 校验；panic 栈扫描无锁
  走表；KASLR 下界纳入 mbi/mmap/cmdline/mods；TLB mailbox 原子序；AP 启动超时与
  marker；slab PFN 断言。
- **用户拷贝 TOCTOU（P2-15）**：新增 `__ex_table` 异常修复表 +
  `arch/x86_64/user_copy.S` 受保护拷贝原语 + `user_copy.c` 查表 + `pf_handler.S`
  fixup 钩子：用户指针在校验后被并发 munmap 时返回 EFAULT，而不是内核缺页 panic
  （启动自检真实注入内核态缺页验证；表项用 32 位相对偏移，PIE+KASLR 安全）。
- 其余 P2：RT/驱动等待路径、console 快照、GUI fb 槽位、USB storage 热拔、
  procfs maps 改 VMA 渲染、getdents 缓冲不足 EINVAL、cmdline 类型、seccomp 单块
  精确分配、sysv_ipc 的 TLB 释放闭环、UDP lock、unix 阻塞节点回收等。
- P3：squashfs 块偏移 O(n²)→O(n)、fsck 目录树遍历（不再只查 root+12 直接块）、
  kgdb G 包长度校验、selftest 两处假 PASS 改为真实断言、boot 安全链 4 项、
  ld.so 有界扫描与 DT_NEEDED 路径收紧、efi_runtime 边界。

### 新增（测试 / 文档）

- 内核自检新增回归断言：panic 帧解码、用户拷贝 fixup（真实注入内核态缺页）、
  IPv6 文本解析、并发 stress 真正断言 worker 完成与回收、perf 计数器真实增长、
  **P1-4 GUI_MAP 回归**（多页 kmalloc 缓冲逐页按 PTE_USER 映射，覆盖
  `sys_gui_map` 的真实帧缓冲形状）（BIOS 单核 307 → **318** 项）。
- 用户态 `syscall_test` 新增 8 条 P0 回归断言（pipe EFAULT 回滚、半失败 pipe、
  symlinkat/fstatat 坏指针与合法路径），38 → **46** 项。
- 失败/中断子智能体改动独立复核（第二轮）：逐个核对其落盘代码的完整性并补运行时
  验证——动态链接 `exec /dynhello` 全链通过；`/edit` 的 GUI_MAP 真实映射通过
  （并修复其 PFN 空间对齐回归 + 新增启动自检）；KGDB RSP 短 G/P 包拒绝在启动
  自检中真实执行；USB 存储、virtio-blk/NVMe、网络压测脚本全 PASS。详见台账 §8。
- 新增 [`docs/AUDIT-FIX-REPORT-v4.11.0.md`](../AUDIT-FIX-REPORT-v4.11.0.md)：
  审查 214 项逐条处置台账 + 本轮内部独立审查的确认缺陷与处置 + 已知边界。
- README/LIMITATIONS 更新自检与断言计数、修复行数徽章、过期状态描述。

### 验证

- 干净全量构建：`make -j8 all` exit 0，0 error，**0 C 警告**（仅 3 条既有 ld 警告，
  与本批 diff 无关）。
- QEMU/KVM 实际启动：BIOS 单核 `All Tests Passed (318 executed, 318 recorded,
  0 failed)`；BIOS 四核 `320/320/0`（此前 319 项版本连续 10 次复跑 10/10；新增
  P1-4 自检后的 320 项版本亦多次单/四核复跑全过）；四核下 P2-1 TCP
  loopback 四条断言全过、无 `[PF]` 诊断噪音。
- ring-3：`SYSCALL-TEST: 46 passed, 0 failed`（含 P0-1/2/3/4 回归）；`fault_test
  4 passed, 0 failed`（NULL 读/取指/MAP_FIXED 穿内核映射/内核存活）。
- 子系统脚本：ext2 根（S5）、squashfs（S6）、FAT32 200MiB 写路径 + 掉电 fsck + 重启读回（M6）、
  模块签名正/负例（L4）、pthread（L8）、userspace shell（S10）、Secure Boot 五段 OVMF
  验收（L5）、UEFI loader OVMF 启动、USB 存储（L2）、virtio-blk+NVMe（M7）、
  网络四阶段压测（L6）、KGDB RSP（S2）、GUI 鼠标（S1）——全部 PASS，见
  `docs/AUDIT-FIX-REPORT-v4.11.0.md` §7/§8。
- 文档/静态门禁：`make doc-check` **32 OK / 0 FAIL / 0 WARN / 0 PENDING**；
  `audit_changelog.sh`、`check_eol.sh`、`check_syscall_abi.py`、`check_doc_links.py`、
  `audit_self_developed.sh`、`check_header_includes.sh`、`check_nested_comments.sh`、
  `check_static_vs_header.sh` 全部 PASS（`format_check.sh` 因本机 WSL 未装 clang-format
  未执行，非代码问题）。
- 仍未做（诚实记录）：**实体机验证**；实体固件 Secure Boot 链；GUI 逐帧目视与
  真实网卡宿主互传同前；一次约 1/15 概率的 `-smp 4` 启动 panic 观察到但 10 次
  连续复跑未再现（根因未定位，已登记在 LIMITATIONS / 台账 §6.6）。

---

---

## v4.10.1 (2026-12-06) — v4.10.0 验收回归修复：单核 syscall 延迟、SMP 丢核竞态、#PF 诊断噪音、文档门禁清零

以第三方 2026-12-06 验收报告（`docs/evidence/ACCEPTANCE-v4.10.0.md`）为输入，逐条复跑、
定位并修复其未达成项；修复后的全量复跑证据见 `docs/evidence/ACCEPTANCE-v4.10.1.md`。
源码里本批修复统一标注 `FIXED (v4.10.1)`。

### 修复（功能性）

- **P0-1 单核 syscall 延迟回归（验收 §1）**：v4.10.0 给调度捷径加的
  `!rq_has_runnable_other(rq, current)` 门限在单核上恒为假——guest 内 echo 服务是
  `net_poll()+schedule()` 忙循环、常驻 READY，于是捷径永不执行，每次系统调用重新等
  一个 10 ms tick（验收实测 `-smp 1` `getpid` 190 → 31,596,845 cycles，`mstress pipe 300`
  0.10 s → 8.22 s；根因已由验收报告定位到该行）。现在去掉该门限：捷径的唯一判据是
  "current 是就绪树最小键"（`next == NULL`），公平性与设备轮询交给每 CPU 的
  `SCHED_SHORTCUT_BUDGET=64`（用尽后交还 idle 一轮，idle 循环先轮询设备再调度）与
  每 16 次重键。实测（KVM，`scripts/verify_p01_latency.py`）：`-smp 1/2/4/8` 的
  `getpid` 193 / 191 / 192 / 192 cycles/op，`mstress pipe 300` 0.053 / 0.096 /
  0.100 / 0.098 s——单核回到与多核同量级，也与 v4.9.3 的单核基线（≈190 cycles）一致。
- **SMP exec 首帧竞态（复跑时发现的既有缺陷，最严重的 TLB 抖动来源）**：
  `create_user_task_from_entry()` 先用 `create_task(user_trampoline)` 把任务挂进目标 CPU
  的就绪队列并 IPI，之后才改写 `frame[6..8]`/cr3/VMA。v4.6.0 的 `preempt_disable()`
  只能挡住本核抢占，挡不住别的 CPU；多核下目标 CPU 抢跑占位帧，`ret` 进
  `user_trampoline` 的 `hlt` 循环（继承 IF=0），该 CPU 从此不再响应 IPI/tick——表现为
  `-smp 4` 约 1/4 启动丢一颗 CPU、日志刷 `never acknowledged`、启动墙钟 150 s+。
  QEMU monitor 现场（RIP=user_trampoline+9、RFLAGS.IF=0、HLT=1）与目标核
  `pid % online_cpus` 的对应关系确认了该链路。修复采用与 v4.10.0 给 fork 的同一契约：
  `create_task(NULL)` 创建 TASK_BLOCKED、不入队，帧/cr3/VMA 全部完成后
  `sched_start_task()` 发布。修复后连续 6 次 `-smp 4` 启动无该风暴，启动回到 14–15 s。
- **#PF 原始诊断噪音（验收 §3.2）**：`pf_raw_report()` 过去对**所有**缺页打印
  （前 40 次）`[PF] CR2=... IP=... ERR=...`，正常 COW 缺页也会刷屏——验收在
  `mstress all 1000` 的 `-smp 4` 运行里看到 5 行，用户会误以为内核在崩溃。现在默认
  编译关闭（`-DPF_RAW_DIAG=1` 才打开），panic 前的调用无条件保留，致命缺页现场不丢失。
- **页错误处理路径的锁纪律**：`#PF` 是中断门，handler 进入时 IF=0，若在 handler 内
  等 `pt_lock` 就无法应答持锁 CPU 发来的 TLB shootdown（发送方要等满一次重试预算）。
  现在 `pf_handler_c()` 在处理前 `irq_enable()`，`pt_lock` 等待遵循全内核统一的
  `spin_lock → irq_save` 顺序，临界区仍然关中断。`#PF` 处理与 Linux 一样允许中断，
  `iretq` 会恢复被中断的 RFLAGS。
- **文档门禁 WARN 清零（验收 P2-1）**：`make doc-check` 从 7 条 WARN 清零到
  **33 OK / 0 FAIL / 0 WARN**。做法不是改数字：README/LIMITATIONS 补上可机检的当前
  基线措辞（`BIOS 单核 307 / UEFI 308` 等）；`doc_check.py` 把"明写旧版本号的同行
  历史引用"从 WARN 改为 OK（历史引用不是漂移，与门禁自己的注释一致），语义与产物
  计数不同、从不参与判定的信息性模式缺失时不再计 WARN。

### 改进（可观测性 / 测试）

- 新增 `scripts/verify_p01_latency.py`（自研、仅标准库）：同一 ISO 以 `-smp 1/2/4/8`
  启动、串口登录、执行 `exec /mstress bench 1000` 与 `exec /mstress pipe 300`，断言
  `getpid ≤ 1000 cycles/op`、`pipe 300 < 1 s`、启动横幅 `All Tests Passed (N/N/0)`、
  无 panic、无 `[PF]` 噪音；检测到 LIMITATIONS 记载的 TLB 抖动风暴形态时显式重跑该
  配置并记 `known TLB wedge` NOTE，不把它混进 P0-1 结论。
- TLB ACK 超时日志补充目标 CPU 现场（`online` / `pid` / `state` / `mcs_depth` /
  `last_lock` / `last_op`）与目标核持有的 MCS 锁帧（lock/caller），使"偶发不应答"
  能直接从串口日志定位，而不再只有一句 "may be stale"。

### 验证

- `scripts/verify_p01_latency.py`（KVM）：`-smp 1/2/4/8` 全部 PASS，数值见上。
- 内核自检（doc-check 的真实启动横幅）：BIOS 单核 307 / BIOS 四核 309 / UEFI 单核 308
  （自研 loader + FAT ESP）/ UEFI 四核 310，0 失败；另跑 BIOS 双核 309、BIOS 八核 309。
- `scripts/verify_m1_m5.sh kvm` 连续两次 PASS（含宿主 TCP 回环对端、unix/futex/pipe），
  覆盖验收报告要求的"偶发回环握手失败"回归。
- `scripts/verify_m10_ci.sh 10 kvm`：10/10 绿；`scripts/verify_m7_block.sh kvm`（virtio-blk +
  NVMe 写读回 + 重启）、`scripts/verify_s10_ushell.sh kvm`、`scripts/verify_l8_pthread.sh kvm`
  （12 项断言）、`scripts/verify_s7_timezone.sh kvm`（登录横幅与 `date` 同一 CST）全部 PASS。
- 四核用户态压力：`mstress all 1000` @ `-smp 4`：ALL OK，全程 0 行 `[PF]` 诊断噪音。
- 门禁：`make doc-check` 33 OK / 0 FAIL / 0 WARN；`check_doc_links.py`（54 条链接）、
  `audit_changelog.sh`、`check_eol.sh`、头文件/嵌套注释/静态声明检查、
  `check_syscall_abi.py`、`rfc6979_check.py`、`solinas_mirror_check.py`、
  `audit_self_developed.sh` 全部 PASS。
- 仍未做（诚实记录）：**实体机验证（验收 P0-2）**——本环境只有 QEMU（BIOS + OVMF），
  没有可用物理机；真实网卡 / Secure Boot 实机链路、`__thread`/%fs TLS、异步取消同前。
  TLB shootdown 仍有单次可恢复的超时（见 LIMITATIONS），不影响自检结果与 syscall 延迟。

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

## v4.9.3 (2026-11-22) — 外部审计确认缺陷修复批次（构建 / CI / 文档 / libc）

本轮按外部审计逐条修复**已确认**的缺陷，范围是构建系统、CI、文档口径与用户态 libc。
内核侧的同一轮修复（ext2 目录枚举与 truncate、ftruncate 边界、fork 巨页 COW、
sigreturn 寄存器恢复、IPv4 分片、xHCI/NVMe、KGDB 加固、模块依赖环检测）以 `kernel/`
下对应的 `FIXED (v4.9.3)` 注释与实机/自检证据为准，本节不重复其实现细节。

**构建 / CI**
- **squashfs-tools 全线补齐**：`make iso`/`make sqfs` 硬依赖 `mksquashfs`
  （`scripts/build_squashfs_image.sh` 在缺失时 `exit 1`），但依赖清单全都漏了它——
  `Dockerfile`、三个构建 workflow（`build.yml`/`daily-build.yml`/`release.yml`）、
  `build.sh` 的依赖检查、`README`/`CONTRIBUTING`/开发者与快速上手文档、WSL 安装脚本。
  干净环境按文档构建会直接失败，现在装包即带 `squashfs-tools`，
  `build.sh` 也会在开始时报出缺失的 `mksquashfs`。
- **mksquashfs 失败不再静默**：`scripts/build_squashfs_image.sh` 原先把 mksquashfs 的
  stdout/stderr 全部丢进 `/dev/null`，失败只留一句 "mksquashfs failed"。现在保留
  `-quiet` 的成功静默，但失败时回放真实诊断（日志落在构建目录）。
- **BUILD_DATE / GIT_HASH 真正注入**：`kernel/include/version.h` 声称这两个宏
  "由 Makefile 通过 -D 传入"并用 `#ifndef` 保护回退值，但 Makefile 从未传过：
  `BUILD_DATE` 静默变成 `__DATE__`（编译当天）、`GIT_HASH` 恒为 `"unknown"`，
  "逐字节可复现构建"的声明因此不成立。现在 Makefile 计算并注入
  `-DBUILD_DATE`/`-DGIT_HASH`：设置 `SOURCE_DATE_EPOCH` 时用它（`date -u -d @epoch`），
  否则取当前 UTC 日期，git 不可用回退 `unknown`；格式与 `__DATE__` 一致
  （`Mmm dd yyyy`，日号空格填充）。`SOURCE_DATE_EPOCH` 同时固定 `-DBUILD_TIME`
  （否则 `kernel/panic.c` 把 `__TIME__` 编进 `.rodata`，镜像仍逐字节不可复现）。
  三个值并入 `CFLAGS_SIG`：值变化触发全量重编，值不变时 stamp 与 mtime 不动，
  不破坏增量构建。
- **ld.so 编译选项三处统一**：根 `Makefile`、`userspace/Makefile`、
  `userspace/ld-so/Makefile` 原本各存一份且已漂移（根那份缺
  `-mno-mmx -mno-80387 -Wall -Wextra`），同一个 `ld-so.c` 会因构建入口不同产出
  不同镜像。现在三处是同一组 canonical flags，include 路径留在各自规则行。
- **`distclean` 文件名更正**：删除的 `userspace/ld-so/ld.so.o` 改为实际产物
  `ld-so.o`（`userspace/Makefile` 与 `scripts/clean_generated.sh` 一直是正确的）。
- **`userspace/edit` 列入 `.gitignore`**：它是构建产物（ELF），却曾被 git 跟踪并与
  `edit.c` 漂移；现在按其它用户态二进制的同一规则忽略，不再作为源码提交。
- **`.gitignore` 收紧**：全局 `*.txt` 会隐藏任何真实的 .txt 源/文档文件，规则收窄为
  `/.ci/*.txt` 与 `/.review/*.txt`（仓库当前没有任何被跟踪的 .txt 文件，因此没有
  文件被新规则隐藏）；补上 `/.wt/` 与 `/.screenshots/` 两个 scratch 目录
  （前者此前只靠 `.git/info/exclude`，克隆后不可见）。

**用户态 libc（`userspace/libc.c`）**
- **`sprintf` 的 `%s` 支持宽度/精度**：原先完全不解析 `.`，`%.5s` 会原样打印
  `%.`；现在 `%s` 支持精度（最大字符数）、宽度与 `-` 左对齐，`%c` 也支持宽度。
  500 字节上限保留并写明：返回值仍是"完整所需长度"，`ret > 500` 即表示输出被
  截断，NUL 终止位置正确。
- **stdio 去掉假缓冲**：`fopen` 为每个流 `malloc(4096)`，但 `fread`/`fwrite` 从未
  使用它（实际每次调用直连 `read`/`write`）。本轮选择"删掉死缓冲并如实记录"
  而不是引入未经充分验证的缓冲层：流现在**无缓冲**，`fgetc`/`fputc` 每次一字节、
  一次系统调用，注释与文档一致。
- **`getenv`/`setenv` 改为 POSIX 语义**：原 `getenv` 返回单个静态缓冲，第二次调用
  会覆盖第一次的指针；现在用小型静态环境表缓存查询结果，指针在后续 `getenv`
  之间保持有效。`setenv(name, value, 0)` 真正遵守 overwrite（变量已存在则不改写）；
  非法名字（空名或含 `=`）与超长名字/值返回 -1 并置 `errno`。

**文档口径（代码为准）**
- `README.md` / `LIMITATIONS.md`：内核 shell 命令数由 "45 个条目 / 唯一 43 个" 更正为
  **50 个条目 / 48 个唯一命令**（`kernel/shell.c` 的 `cmd_table` 实测），与
  `DOC-NUMBERS` 的 `kernel_shell_cmds=50` 一致。
- `docs/archive/completion_status.md` #24：L1 已落地 KASLR（PIE 内核 + `kernel/entry.S` 自搬移
  stub + `.rela.dyn` + slide 记录与应用），该行由"部分 / KASLR 未实现"更正为"完成"
  并交叉引用 `LIMITATIONS.md` 的 L1 行。
- `kernel/aslr.c` 文件头（v4.6.0 残留）不再声称"非 PIE、无重定位、`kaslr_init()` 不
  产生 slide"，改为描述同一文件下方真实存在的 KASLR 记录/上报/自检路径。
- `docs/api.md` 撤回"183 个编号全部实现（零 ENOSYS 缺口）"：183 个 Linux ABI 编号
  都有 dispatch 分支，但树里仍有 **6 处** ENOSYS 返回——2 处无条件 stub
  （`SYS_MODIFY_LDT`、ext2 的 `ext2_ops_rename()`）与 4 处未知/不支持操作的错误返回
  （futex 未知 cmd、`handle_syscall()` 的 default 分支、越界 syscall 号、GUI 未知 op）。
- `LIMITATIONS.md` M4：`CLONE_VM` 已实现、SysV shm 不再创建者专属（以
  `kernel/syscall.c` 的 `sys_fork()` 与 `kernel/sysv_ipc.c` 的 `sys_shmat()` 为准）；
  AF_UNIX 行数由 "~800 行" 更正为 **1226 行**（`wc -l kernel/net/unix.c`）。

**内核侧同轮修复（同一份外部审计的其余确认缺陷）**

本节开头说明这些修复以 `kernel/` 下的 `FIXED (v4.9.3)` 注释为准；下面只列对外可见的
行为变化与验证方式：

- ext2：`dir_ops.read` 接入 `ext2_readdir()`（此前 `ls`/getdents 在 ext2 根上完全不可用，
  内核 shell 退回 dentry 缓存）；目录项查找/删除/非空判断不再止步于 12 个直接块
  （改走 `ext2_bmap()` 走通间接块，目录项写回用真实物理块号）；新增 `truncate` op
  （`O_TRUNC` 不再静默无效）；超级块 `s_free_*_count` 随分配/释放更新。
- getdents64：转换缓冲按 `count/2` 收敛，且不再把目录偏移回退到"已转换记录的紧凑长度"
  （目录存在空洞时该值不是合法的恢复位置，会在下一条记录中间恢复并报 EIO）。
- 内存：fork 对 PML4[1..255] 可写 2 MiB 大页的返回值语义修正（1 = 已共享只读，需要降父权，
  不是失败），并补上父侧 RW 清除与一次性跨 CPU flush；`map_huge_page_2mb()` 的
  512 次逐页 shootdown 改为一次全刷；`clone_leaf_cow()` 的跨 CPU 失效合并为一次
  `smp_tlb_shootdown_all()`（CLONE_VM 线程落地后"单任务独占地址空间"的前提不再成立）。
- 信号/kernel ABI：`struct trapframe` 增加 `rbx`/`rbp`（`arch/x86_64/syscall.S` 与
  `exception_handlers.S` 同步），sigreturn 因此能真正恢复被 handler 改写的
  callee-saved 寄存器；新增自检 `sigreturn: rbx/rbp restored from the sigframe`。
- KGDB：ring-3 `int3`/`#DB` 不再进入内核命令环（改投 SIGTRAP，用户态单步不再自旋），
  `#DB` 停止帧的 `$rsp` 修正为 CPU 压栈后的真实值。
- 模块：依赖自动加载增加深度上限（循环依赖不再爆栈）；签名校验改为默认开启，
  只有显式 `MODULE_SIGN_SKIP` 才关闭并告警。
- 网络/驱动：IPv4 发送分片 flags/offset 修正；RX 缓冲按最大帧线性放大且超长帧显式丢弃
  （不再截断后返回成功）；TCP `snd_una` 只接受在飞行窗口内的 ACK；`shutdown(2)` 实现
  TCP/AF_UNIX 半关闭；AF_UNIX `close()` 改为引用计数（dup/fork 后不再一关就拆链）；
  NVMe CAP.TO 取 bits 31:24、CREATE IOCQ/IOSQ cdw11 按规范；xHCI 速度表统一为单一映射、
  interrupt-IN/bulk 改用 DMA bounce buffer；virtio-blk 先探测 modern 能力再回退 legacy。
- UEFI：KASLR 两次加载都失败时 fail-closed（不再对未分配内存应用 `.rela.dyn` 并跳转）；
  Runtime 表头 CRC32 参与校验（非零且不匹配即拒绝 handoff）。
- 文件系统/安全杂项：ramfs 增加 `capacity` 记账（`ftruncate` 放大后不再越界读内核堆）；
  `O_EXCL` 真正实现（此前宏都不存在）；tmpfs 部分写不再丢 size；seccomp `JA` 用 64 位
  加法（32 位回绕可构成后向跳转）。

**验证**（可复跑，证据见对应日志）

- `make doc-check`：PASS（四条启动配置的自检数 307/309/308/310 与 `DOC-NUMBERS` 一致）。
- `scripts/check_nested_comments.sh` / `check_header_includes.sh` / `check_eol.sh` /
  `audit_changelog.sh`：全部 PASS。
- 新增 `scripts/verify_ext2_bigdir.sh`（配 `scripts/serial_cmdfile.py`，纯 stdlib 串口驱动）：
  用 >12 KiB 目录的 ext2 镜像启动 guest，断言间接块内条目的读取/删除、非空目录的
  `rmdir` 拒绝、以及用户态 `ls`（真实 getdents64）列出全部 400 项。本机 KVM 下 PASS。

---

> 本文件即归档本身：v4.1.5 – v4.9.3 的全部发布段落都在下面（最新一版在 `CHANGELOG.md`）。

---

## v4.9.2 (2026-11-22) — 1.0 验收报告遗留项全部修复（P0-2 / P2-1 / M8 16bpp）

第三方 1.0 验收报告（`docs/evidence/ACCEPTANCE-LOG.md`）判定
**S10 不通过**（单核用户态 shell 收不到输入，1.0 的唯一 P0 阻塞项）、
**M8 部分**（16bpp 端到端未达成）、并把 **P2-1**（guest 内 TCP 回环不可用）记为已知限制。
本轮把三项全部按机制修掉并重跑全量验收，另修掉一个只有 16bpp 才能暴露的帧缓冲描述符缺陷。

**P0-2 单核用户态 shell 无输入（S10：失败 → 通过）**。实测定位（不是按报告的猜测改）：
控制台输入只由 idle 循环里的 `console_poll_serial()` 读取，因此输入依赖 idle 任务被调度。
guest 内 echo server 是 `net_poll()+schedule()` 忙循环；单核下 `schedule()` 的 M3
「保持当前任务」捷径（`idle_tasks[1] == NULL` 且无其它可运行任务）让它永不交还 CPU，
`exec /shell` 之后 idle 再没运行过——QMP 采样 40 次 RIP 全在 net.c/sched.c，
控制台读者 BLOCKED、`ready_count` 永远是 0。`-smp 2` 能通过只是因为 AP 的 idle 在轮询。
两处独立缺陷都修：
- **输入不再依赖调度**：COM1 16550 的接收中断（IRQ4 → 向量 0x24）由 `irq.c` 装门，
  `console_serial_irq_init()` 经 I/O APIC 路由（无 APIC 时走 8259 解除屏蔽）并打开
  `IER bit0`；中断处理把 FIFO 直接灌进和 PS/2 键盘同一条行编辑缓冲。
  `console_poll_serial()` 保留为中断启用前的兜底。
- **忙任务不能饿死轮询器**：单核捷径加每 CPU 预算 `SCHED_SHORTCUT_BUDGET`（64 次），
  用尽即把 CPU 交给 idle 一轮；idle 循环改成**先轮询再 `schedule()`**（原先反了，
  有其它可运行任务时交还 CPU 会立刻被抢回、轮询器永远跑不到），
  `sched_note_poll_run()` 归还预算。
验收：`scripts/verify_s10_ushell.sh`（脚本固定 `-smp 1`，不掩盖问题）25/25 全 PASS。

**P2-1 guest 内 TCP 回环（限制 → 修复）**。`tcp_bind()` 自 v4.5.2 起把监听套接字钉在
第一个非回环接口地址上，accept 时新连接又照抄 listener 的 `local_ip`，于是
`connect(127.0.0.1:7)` 的握手能完成、但客户端最后一个 ACK 的目的地址是 127.0.0.1，
匹配不到任何套接字，协议栈回 RST → `connect()` 返回 -111（宿主经 hostfwd 访问同一服务却正常，
所以看起来像回环设备坏了）。修法：`bind()` 回到 POSIX `INADDR_ANY`（0.0.0.0）；
accept 出的连接绑定**SYN 的目的地址**（通配监听器由此得知对端访问的是哪个本机地址）；
`tcp_find_by_addr()` 增加通配回退。新增自检 `tcp_loopback_selftest()` 6 项：
真实监听 + 真实客户端 + `connect(127.0.0.1)` + 三向握手 + 双向回显，全走
`ip_send()`/`ipv4_input()`/`tcp_rx()`，不是注入测试。

**M8 16bpp 端到端（部分 → 达成）**。两个真实缺陷：
- `kernel/main.c` 把 Multiboot2 帧缓冲标签的 `type 1`（"RGB，带真实掩码"）当成 GOP 的
  `pixel_format` 枚举传给 `fb_format_init()`，后者按"BGR reserved"强行改写为固定 8:8:8
  布局。24bpp 下两种布局恰好一致（所以 24bpp 一直正常），16bpp 下 8 位通道放不进 16 位，
  `fb_format_valid()` 拒绝描述符、`console_init_fb()` 静默退回 VGA 文本控制台
  （16bpp 图形模式下截图全黑）。现在按 `FB_PIXEL_BITMASK` 使用固件给的真实掩码。
- 像素格式属于显示控制器而不是 loader：新增 `kernel/vbe.c`，通过 Bochs VBE DISPI
  寄存器（0x1CE/0x1CF）由内核自己编程 1024x768 RGB565 并回读校验；
  `vbe16` 内核命令行选项启用（默认仍用 GRUB 给的模式，GUI/截图类验收的固定像素坐标不受影响）。
验收：新增 `scripts/verify_m8_fb16.sh`，QMP 截图证明 1024x768 真实 RGB565 扫描：
`0xAAAAAA → #adaaad`（R5=B5=0xAD、G6=0xAA）、`0x555555 → #525552`、
`0xFFFF55 → #ffff52`、`0xAA5500 → #ad5500`，且**不存在**未量化的 0xAAAAAA/0xFFFF55
和通道对调的 0x00A5AA——这几个值只可能来自真实 16bpp 表面；另校验 40 条文本带严格
16 像素一格（pitch 错会剪切字形）。

**自检规模**：BIOS 单核 300 → **306**（+6 回环），4 核 302 → **308**，
UEFI 单核 301 → **307**，UEFI 4 核 303 → **309**（数字由 `make doc-check` 从构建产物反查）。

---

## 未发布（L 系列收官，2026-11-14）— L1–L7 全部完成（全链自研）

七项差距逐项闭环，每项都有可复跑的验收脚本与证据。自检规模从
**BIOS 291/293、UEFI 292/294** 涨到 **BIOS 300/302、UEFI 301/303**
（单核/4 核，数字由 `make doc-check` 从构建产物反查）。

**L1 KASLR**：PIE 内核 + 随机物理装载 + `.rela.dyn` 处理，启动日志给出真实 slide
与重定位条数，不再是 `not applied`。

**L2 USB 存储**：xHCI → BOT → SCSI READ(10)/WRITE(10)/INQUIRY/READ CAPACITY，
U 盘出现 `/dev/sd0` 并可读写 FAT32。`scripts/verify_l2_usb_storage.sh` 10/10。

**L3 GUI 应用生态**：Aurora Edit 文本编辑器跑在合成器上（真实 back buffer + 窗口树 +
swap）；PS/2 键盘经 `drm_keyboard_focus_owned()` 路由到焦点窗口，不再只喂控制台。

**L4 模块签名生产化**：自研 ECDSA P-256（模幂/点加/点乘全在 `tools/module_sign.py`）、
DER、manifest；`scripts/ci_module_signing.sh` 13 项门禁含 3 个必须失败的负例；
交付树 `make module-audit` 通过。

**L5 Secure Boot 全链（全链自研）**：PK/KEK/db 体系、Authenticode 签 PE32+、
`EFI_SIGNATURE_LIST`、`EFI_VARIABLE_AUTHENTICATION_2`、rotate/revoke/dbx，
loader 首启注册与 dbx 一次性撤销。`scripts/verify_l5_secureboot.sh`（可加
`AURORA_USE_OWN_SIGNER=1` 强制自研签名器）五段全绿：注册 3/3 被固件接受 →
`secureboot=1 policy=1 kernel_sig=1` → 未签名被拒 → dbx 撤销后被拒。
过程中定位并修复 7 个编码陷阱，复盘见 LIMITATIONS.md。

**L6 网络压测框架**：`scripts/net_bench.py` 一次启动测吞吐/时延/并发/丢包四段，
基线落在 `docs/evidence/L6-network-baseline.{json,md}`；RTT 恒等于一个时钟节拍的
成因（idle 循环 `hlt`）已记录在 `docs/evidence/L6-notes.md`。

**L7 双文件系统写 + 断电 + fsck**：新增 `kernel/fsck_fat32.c`（FAT32 此前完全没有
一致性检查）：BPB 校验、双 FAT 比对、目录项/链环/交叉链/孤儿簇检测与修复，
并带「扫描未完成时拒绝释放簇」的安全规则；新增 `fsck` shell 命令。
`scripts/verify_l7_powerloss.sh` 三段全绿：ext2 断电、FAT32 断电、注入损伤修复。

---

## 未发布（目标 v4.9.0，2026-11-07）— 1.0 差距清单 M1–M10

本轮清 `docs/ROADMAP.md` 的 10 项 M 级差距。每项都有可复跑的验收脚本
（`scripts/verify_m*.sh`）与证据文档 `docs/evidence/M-SERIES.md`；自检从 278 涨到
**BIOS 单核 291 / BIOS 4 核 293 / UEFI 单核 292 / UEFI 4 核 294**（数字由
`make doc-check` 从构建产物反查）。**未打 tag**：M4 的双进程 futex 压力与 M8 的
16bpp 端到端仍未达成，见文末与 LIMITATIONS.md。

**M1 epoll 的 socket 就绪**：`tcp_poll_ready()/udp_poll_ready()` 接入
`fd_poll_probe()`，poll 与 epoll 共用同一探针；epoll 等待改为事件驱动
（`net_poll_waiters[]` + `net_poll_wakeup_all()`，只在真正取到帧时唤醒），不再每 10 ms
重扫。自检 +5；用户态 `mstress epoll` 单线程管理 3 条 TCP 连接（≤8 次 epoll_wait 完成）。

**M2 RFC 5961 盲重置防护**：`tcp_rst_verdict()` 按 `RCV.NXT` 与接收窗口判定 RST，
窗口内非精确回 challenge ACK，窗口外静默丢弃；SYN_SENT 只接受确认本端 SYN 的 RST。
六处直接 `tcp_socket_free()` 全部改走判定。自检 +2（伪造 SEQ=0xDEADBEEF 不拆连接）。

**M3 AF_UNIX 锁序**：`unix_lock_pair()` 的地址序成为唯一双锁顺序（`unix_connect()`
由"先 listener 后 client"改为地址序；`socketpair` 改走 `unix_link_pair()`）。压力测试
还暴露并修掉一个真实缺陷：`fd_unix_install()` 的无标签指针让 `fd_close()` 走 default
分支，`close()` 只清槽位不释放 socket（每轮泄漏两个 socket + 128 KiB 缓冲）。
内核态 10 万次 create/close 通过；用户态 500 dgram + 300 stream + 50 轮两进程并发关闭通过。

**M4 futex 丢失唤醒**：`futex_wait_atomic()` 在同一把锁内完成"重读 uaddr → 入队 →
`task_block_current()`"，唤醒方取同一把锁，从协议上消除丢唤醒窗口。自检 +3（EAGAIN /
入队并超时 / 空唤醒返回 0）。**未完成**：无 CLONE_VM，且 SysV shm 段创建者专属，
双进程 ping-pong 无法搭建。

**M5 pipe 生命周期**：`pipe_ring.refs` 引用计数 + `pipe_global_lock`（每个 inode 一份 +
每次在途 read/write/close 一份），删除静态 `retired_ring`；阻塞调用持引用跨 `schedule()`，
唤醒后重新加锁的对象必然存活。内核态 10 万次创建/销毁 + 数据完整性断言通过。

**M6 FAT32 写路径**：新增 `root=fat32[:dev]`；FAT 名称比较改为大小写不敏感（原先
"small.bin" 打不开 "SMALL.BIN"）；分配/释放簇时维护 FSInfo 空闲计数（原先 200 MiB 写完
FSInfo 仍报 16378 空闲，任何 fsck 都会失败）。`bigwrite/bigread` 走 VFS+FAT32 写 200 MiB，
断电后自写 fsck `tools/fat32_check.py`（BPB/双 FAT/簇链/交叉链接/LFN 校验和/FSInfo +
200 MiB 逐字节内容比对）通过，重启后 guest 再读回全量校验通过。

**M7 块设备写**：新增 `blktest/blkverify`，virtio-blk 与 NVMe 各跑写+读回+重启复验，
CRC 一致（NVMe 的 Identify/I-O 队列/PRP/读写全链路实测，不再只到枚举）。

**M8 24bpp 真实渲染**：Multiboot2 头补 **framebuffer request tag（头内类型 5）**，
解析信息标签的 framebuffer tag，BIOS/VBE 路径首次真正使用线性帧缓冲。
`make iso GFXPAYLOAD=1024x768x24` 下 QEMU stdvga 真实扫描 24bpp，控制台与自检正常，
截图存 `docs/evidence/M8-24bpp-console.png`。**未达成**：OVMF 只给 32bpp GOP；16bpp
被 GRUB 2.12 回落成 24bpp，仅在像素层 32 项断言覆盖。

**M9 运行时区 >1 GiB**：`kernel/entry.S` 在任何 C 代码前建立 0..4 GiB 高位窗口
（`0xFFFF808000000000`，PML4[257]，2 MiB 页，避开 UEFI 帧缓冲占用的 PML4[256]）；
loader 用 `窗口+物理地址` 调 `SetVirtualAddressMap()` 并换算 `rt_table`；内核
`efi_rt_addr_ok()` 同时接受恒等地址与窗口地址。OVMF `-m 4G` 下运行时服务
`virtual at 0xffff8080…`，GetTime/GetVariable 成功，自检 292 项全绿（原先此项直接禁用）。

**M10 超时与抖动**：`run_qemu_test.py` 默认 180→360 s（仍"见 verdict 即退出"），
交互 shell boot 180→360、total 420→840、单命令 30→60，串口驱动 240→480/600→1200；
修掉 `make -j` 下用户态 hash-stamp 删除二进制引发的 `FileNotFoundError` 竞态。
`scripts/verify_m10_ci.sh 10` 连跑 10 次全绿。

---

## v4.9.1 (2026-11-21) — 全量验收（S/M/L）发现的两个真实缺陷

对 S1–S10、M1–M10、L1/L2/L5/L8 做第三方复跑，逐项给出判定；报告见
`docs/evidence/ACCEPTANCE-LOG.md`。

- **`mod load` 会让内核 panic（已修）**：签名校验通过后第一次调用模块 init 就
  指令取指 page fault（`ERR=0x11`，`PTE=0x80000000…63`，bit63=NX）——内核镜像按 W^X
  映射，模块段从同一恒等映射的 kmalloc 堆里拿内存，没有执行权限。KASLR/W^X 落地前
  整片 RWX 所以看不出来。`module_load()` 现在在调用 `init` 前把模块页重新映射为可执行
- **单核下用户态 shell 收不到输入（未修，已记录）**：`exec /shell` 后，`-smp 1` 时
  串口键入的命令一条也到不了 `/shell`（`df`/`free`/`uname` 全空），`-smp 2` 时 16 条
  命令全通。属于单核输入/唤醒路径缺陷，1.0 前必须修
- **KGDB 验收脚本被 KASLR 打瞎（已修）**：S2 用符号断点，KASLR 之后符号仍在链接地址，
  `break pit_irq_c_handler` 永不命中（gdb continue 跑完整段启动）。脚本改为
  `symbol-file` + `add-symbol-file <kernel> <link+slide>`，断点/单步/backtrace/迟到
  attach 全部恢复
- **验收脚本硬编码命令数（已修）**：S3/S10 断言"内核 shell 恰好 45 条命令"，后续加了
  poweroff/reboot/kgdb 等变成 50 条，于是红。改为"≥ 45"并说明意图
- **L5 验收污染受控文件（已修）**：`tools/secboot.py revoke` 无条件追加，每跑一次
  `verify_l5_secureboot.sh` 就向 `tools/keys/sb/platform.json` 多写一条重复 dbx 记录；
  改为按 serial+sha256 去重

复跑结论：S1–S9 通过（S2/S4 修复后），S10 因上述单核缺陷不通过；M1–M7、M9、M10 通过，
M8 为 24bpp 达成/16bpp 未达成（V49-3）；L1/L2/L5/L8 通过；L6/L7 本轮未复跑。

---

## v4.9.0 (2026-11-21) — M3/M4 收尾、系统调用延迟修复与自研 pthread 层

分支 `wip-m-series` 的 10 个提交加 1 个稳定性修复已 `--no-ff` 合并进主线
（合并提交见 `git log --merges -1`）。此前"同一份源码重新构建后约 2/3 的产物会在
自检中途崩"的阻塞问题已定位并修复：验收 5/5 通过，6 条回归脚本 5 条全绿（`verify_m1_m5.sh` 的用户态 TCP 段仍卡在已记录的 M1 限制）；
完整复盘见 **`docs/evidence/M-SERIES.md`**。

**调度：每次系统调用损耗一个 tick（10 ms → 70 ns）**：`schedule()` 的兜底分支
在"就绪树最小值就是 current"时把 CPU 交给了 idle，idle 在 `sti;hlt` 上等下一个
tick 才切回。修复后单核不再让出 CPU（判据接受 `TASK_READY`、记账 vruntime、
重键回就绪树三件事缺一不可）。实测 `getpid` 32,045,016 → **186 cycles**
（`MTEST=bench` 复核 406 cycles/op），`pipe()+close()×2` 96,165,914 → 3,832，
`socketpair` dgram 2,623 / stream 20,283。

**调度修正：`yield()` 不能被上面那条捷径跳过**：单核"不让出 CPU 给 idle"的优化
原本对 `yield()` 也生效，于是 `yield()` 变成空操作；而 idle 循环是唯一调用
`console_poll_serial()` / `net_poll()` / USB HID / 合成器输入轮询的地方 ——
任何在 `yield()` 循环里等待的内核任务（登录提示就是）都会让串口键盘永久失联。
现在用 per-CPU 标记区分"这次 `schedule()` 来自 `yield()`"，只在那种情况下走原来
的路径；抢占检查点仍享受捷径，延迟收益不受影响。

**M3 AF_UNIX 关闭路径**：`fd_unix_install()` 的无标签指针让 `fd_close()` 只清槽位、
不释放 socket（每轮泄漏两个 socket + 128 KiB 缓冲）的问题已修；用户态 10 万次
`socketpair+close` 首次跑满 —— `MSTRESS: unix OK (100000/100000 socketpair+close
cycles, dgram)`，内核态 10 万次同样通过。

**M4 用户态线程**：`sys_clone()` 实现最小 `CLONE_VM|CLONE_THREAD`（共享 cr3、
clone 传入新用户栈、不复制 VMA），用户态 pthread 形态封装跑双线程 futex 往返
20000 轮 **0 次丢失唤醒**（`0 timeout fallbacks, eagain=0, turn=40000`）。
范围仍是"最小"：fd 表与信号状态是复制而非共享，无 TLS/取消/join（L8 保留）。

**TCP：`connect()` 必须等握手完成**：`tcp_connect()` 只是把 SYN 排进发送队列，
旧代码随即返回 0，于是"连上就写"的客户端（M1 的 epoll 客户端正是如此）在
SYN_SENT 状态下拿到 `write()` 失败。用 QEMU `-object filter-dump` 抓包确认：
SYN / SYN-ACK / 最终 ACK 都在线上，但三次 `write()` 全部发生在 SYN-ACK 被处理
**之前**。同时 `sys_write` 原本把所有 `tcp_send()` 失败都强行记成 `ECONNRESET`
（把可重试的 EAGAIN 伪装成连接重置），现在如实返回。修复后
`MSTRESS: epoll OK (echoed=3/3, epoll_wait calls=1, timeouts=0)`，
`scripts/verify_m1_m5.sh` 用户态段首次全绿。

**L8 部分完成：自研 pthread 层**：`userspace/pthread.c` 提供
`pthread_create/join/detach/exit/self`、futex 互斥量、`pthread_getspecific/
setspecific` 形式的线程私有数据、延迟取消；内核补齐 `clone` 的
`CLONE_PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID/SETTLS`，并把进程级拆除
（fd/VMA/子进程/SIGCHLD）限定在非线程任务上。`scripts/verify_l8_pthread.sh`
10 项断言全绿（4 线程 join、计数精确 8000、TLS 不串线、线程退出后
mmap/heap/管道完好、取消在取消点生效、detach 可回收）。仍未完成：
`__thread`/`%fs` 编译期 TLS、`CLONE_FILES` 真共享、线程组信号投递、异步取消，
原因与改造路径见 `docs/evidence/L8-pthread.md`。

**内存：内核镜像曾被页分配器交出（静默三重故障的根因）**：
`phys_mem_init()` 把 relocated image 的**字节地址**直接当 **PFN** 传给
`buddy_mark_reserved()`，而 PFN 0 对应 1 MiB，于是整个预留窗口整体上移 1 MiB ——
物理 `[镜像起始, 起始+1 MiB)` 留在空闲链表里。该窗口正是 `.bootstub` 的早期页表
（`pml4/pdpt/pd`），而 `alloc_pages()` 是清零分配器：一次落入其中的分配就会抹掉
正在使用的页表，CPU 直接三重故障、串口一个字都不输出，这正是"崩点分散、无 panic
文本"的来源。修复后启动时校验该窗口（`phys_mem: kernel image pfn … fully
reserved`，此前实测 **256 页 = 1 MiB** 可分配），并让 `alloc_pages()` 拒绝并报告
任何与镜像重叠的块；BIOS/GRUB 与 UEFI 两条初始化路径都改。

**M5 pipe inode 泄漏**：`pipe_create_internal()` 未设 `heap_allocated`/`refcount`，
`inode_release()` 走"无 release 回调的嵌入 inode"分支什么也不做 —— 每个 pipe 泄漏
两个 `struct inode`（M5 的 10 万轮共 20 万个）。pipe 的 ops 表现在提供
`release_inode`，创建引用置 1。修后 10 万轮 churn 的每个检查点空闲内存完全一致
（209452 KiB）。

**可观测性**：panic 的串口忙等加超时（此前 panic 会在第一行自锁，现场全丢）；
`#PF` 用字符常量 + 局部变量直接写 COM1（`[PF] CR2=… IP=… ERR=…`），内存被破坏时
也能拿到现场；`strcmp` 去掉 8 字节快路径并拒绝解引用非内核指针；`#GP`/异常入口
加 lock-free 原始横幅。

**构建**：`CFLAGS += -fno-builtin`（`-ffreestanding` 挡不住 GCC 替换内核字符串
函数）；`kernel/sched.h` 注释里的 `arch/x86_64/*.S` 会触发 `-Wcomment`，在
`scripts/verify_m*.sh` 使用的 `WERROR=1` 下直接编译失败，已改写。

---

## v4.8.0 (2026-11-07) — 1.0 差距清单 S1–S10 全清

本轮把 `docs/ROADMAP.md` 里 10 项 S 级差距（"实现了但没接线"或
"文档口径漂移"）逐项落地：每一项都有可复跑的验收脚本、真实 QEMU 启动日志与
证据文档（`docs/evidence/S*.md`），没有一项靠改文档宣称。
主线回归：BIOS/GRUB 单核 **278/278**、BIOS 4 核 **280/280**、UEFI loader
单核 **279/279**、UEFI 4 核 **281/281**（该路径存在已记录的 TLB-flush 偶发抖动，
只作参考数值、不作文档门禁），全部 `All Tests Passed`；
`make doc-check`、`make WERROR=1`、`make check-eol`、自研审计全绿。

**S1 — GUI 鼠标接线**：新增 PS/2 辅助口驱动（i8042 探测、IRQ12 三字节包、
9 位有符号增量、按键锁存）与输入汇聚层 `gui_input.c`（PS/2 锁存 + USB HID
`hid_event` 队列 → `drm_input_handle_mouse_move/button`），`gui` 命令现在打开
两个窗口。验收用 QMP `input-send-event` 注入相对移动/点击 + QMP screendump
做光标位图定位：光标 (640,400)→(650,410)→(850,550) 精确跟随，点击使焦点与
z-order 真实切换（串口 `drm: focus changed to "Second Window"` + 标题栏/重叠
像素翻转）。自检 +2 项（`drm-input:`）。

**S2 — KGDB RSP 接线**：把原本零调用者的 GDB RSP 状态机接成真实 KGDB 目标端。
调试通道走**第二个串口 COM2(0x2F8)**（IRQ3 → 向量 0x23，独立 ring buffer +
idle 轮询），COM1 轮询控制台保持不变（零回归）；`kgdb` 内核命令行触发有界
boot rendezvous，INT3/#DB 帧交给 RSP 停止循环，`c/s` 支持软断点 step-over，
`D/k` detach。修复三处真 bug：legacy amd64 `g` 包应为 164 字节（旧 192 会被
gdb 报 "Truncated register 26"）、#BP IST 帧处理、#DB 帧不得改写被中断的
RSP/SS 槽。验收用真实 gdb 15.1 批量脚本：attach → 在 `pit_irq_c_handler` 下
断点 → `info registers`/`bt` → `stepi`（rip +4）→ `continue` 再次命中 →
`delete`/`detach`，迟到 attach 也可用；不带 flag 的启动无 RSP 流量、自检不变。

**S3 — IPv6 收包接线**：`ipv6_input()` 现在做真实本地投递（目的地址/回环/组播），
ICMPv6 Echo Request 走真实发送路径生成 Echo Reply（伪首部校验和自研实现），
`ipv6_recv()`（原本零调用者）从本地投递队列取数据；新增内核 shell `ping6`
（44 → 45 条命令）。`ping6 ::1` 实测 4/4 回包；自检 +8 项（独立校验和向量、
注入 Echo Request → 真实 TX 计数、reply 投递回 `ipv6_recv()`、ping6 4/4）。

**S4 — 模块投递（生产密钥）**：内置开发公钥 `0xDEADBEEF...` 从生产路径移除。
自研 `tools/module_sign.py` 生成真实 ECDSA P-256 发布测试密钥（`tools/keys/`，
明确标注 TEST DEPLOYMENT KEY），`make`/`make iso` 构建 → 签名 → 把签过名的
`/mod_hello.ko` 嵌进内核镜像；`mod load /mod_hello.ko` 实测成功
（`[mod_hello] init: Hello from the .km kernel module!`，`mod list` 显示 LIVE），
未签名/篡改模块仍然 fail-closed。自检 +8 项（嵌入、签名头、验签、拒绝篡改）。
顺带修出模块加载器两个真 bug：8 字节硬编码重定位上界拒绝合法 4 字节 PLT32、
STB_LOCAL 段符号（.rodata/.bss）解析成 0；以及签名工具 `--emit-header` 的
u256 字序反转（此前内核永远验不过）。

**S5 — ext2 根**：`make disk` 生成确定性 8 MiB ext2 `build/disk.img`
（`scripts/mk_ext2_disk.sh`，两次构建 sha256 一致、`e2fsck -fn` 干净）；
`make iso KCMDLINE="root=ext2"` 把内核命令行写进 GRUB 菜单；
`root=ext2[:设备]` 时 `fs_init()` 从 virtio-blk 磁盘挂 `/` 为 ext2
（日志 `fs: ext2 mounted from vda`，/etc/hostname 可读），默认启动仍是 ramfs；
`run.sh --disk/--ext2-root`。自检 +1 项（root=ext2 时 4 项真实断言，否则 1 条
如实 SKIP）。顺带修 ext2 写路径的缓存 inode size 不刷新 bug。

**S6 — squashfs 投递**：`make sqfs` 生成 `build/aurora.sqfs`，`make iso` 把它
作为 `module2 /boot/aurora.sqfs` 交给内核；新增 MB2 module 捕获与只读块设备
`"squashfs0"` 注册（此前 `fs.c` 的挂载分支永远不执行），挂载到 `/squashfs` 并
真实读到 `readme.txt` / `data/hello.txt`（内核与用户态 cat 双路径）。UEFI
无 MB2 module 列表时如实 skip。修出 squashfs 读取器 3 个真实格式 bug（目录
起始偏移/填充长度上界、header count=entries−1、entry size=name_len−1）并补
`getdents` 目录读取。

**S7 — 时间时区**：新增自研 TZif v1/v2 解析 + POSIX-TZ 解析（`kernel/tz.c`），
`scripts/gen_localtime.py` 生成真实 115 字节 TZif v2（Asia/Shanghai，POSIX 尾部
`CST-8`），`fs_init()` 落到 `/etc/localtime`；`date` 输出
`2026-11-07  Sat  12:18:50 CST (UTC+08:00)`，`date -u` 输出
`2026-11-07  Sat  04:18:49 UTC`，CMOS RTC 与 EFI GetTime 两条时间源走同一
UTC→本地转换；`/etc/localtime` 缺失时如实回退 UTC。自检 +5 项。

**S8 — 文档口径门禁**：新增 `scripts/doc_check.py` + `make doc-check`
（另附 `doc-check-fast`）。它**从构建产物反查**：真实启动 BIOS/GRUB ×
smp1/smp4 与 UEFI loader × smp1/smp4 四次，解析真实
`All Tests Passed (N executed, M recorded, 0 failed)` 横幅；在运行中的镜像里
按 TAB 枚举内核 shell 命令表、进用户态 shell 数 `help`；解析生成的
`kernel/embedded_files.c`；实时探测 `/proc/efi`、`ping6 ::1`、`root=ext2` 挂载与
squashfs 挂载标记；再与 README 里机器可读的 `<!-- DOC-NUMBERS -->` 块及
LIMITATIONS 子集比对，任何"文档说 X、产物说 Y"都精确失败。同时带
GREEN/RED fixture 自检（证明该门禁既能通过也能失败）、构建产物静默变更
（quiescence）保护、缺失产物清晰报错、已知 SMP TLB 抖动一次重试。

**S9 — /proc/efi**：内核运行期服务状态不再只存在于自检日志：新增只读
`/proc/efi`（`mode=virtual|physical|off`、`regions=<n>`、`set_virtual=0x<status>`、
`table=0x<addr> revision=<maj>.<min>`），用户态 `exec cat /proc/efi` 实测可读；
BIOS 实测 `mode=off`，UEFI 实测 `mode=virtual regions=4 set_virtual=0x0`。
自检 +5 项。

**S10 — 两套 shell 命令对齐**：用户态 shell 重写为表驱动（32 条命令，help
逐行同表驱动，计数不会漂），`ls -l`（真实 fstat 大小）、`cp`、`mv`（rename(2)，
跨设备 EXDEV 回退复制）、`rm`、`mkdir`、`ps`（新增 `/proc/ps` 进程表）、
`kill`（真实子进程 SIGTERM→143→回收）、`df`、`free`、`uname` 等全部可用；
内核 shell 45 条。自检不新增（用户态验收脚本 20 条命令往返）。顺带修 kernel
fork 子进程首个系统调用被 "is_fork_child" 陈旧标志吞掉的真实 bug、`rename`
errno 透传，以及 `make -j` 下用户态嵌入的构建竞态。

**验收与门禁**：10 个 `scripts/verify_s*.sh` 在干净树上全部
`RESULT: PASS`（`AURORA_ACCEL=kvm` 与默认 TCG 运行）；
`docs/evidence/S-SERIES.md` 保存真实日志/截图/gdb transcript；
`make doc-check` 绿；`scripts/audit_self_developed.sh` 由红转绿（修复了
"derived from ... OS" 被 "possible" 命中的假阳性，并排除 build/.wt/.git 等
非源码目录）；`make check-eol`、`make -j16 WERROR=1` 全绿。

---

## v4.7.11 (2026-11-07) — 电源路径可用化 + 三处验证遗留修复

v4.7.9 验证时发现的问题（`ResetSystem` 无用户可达路径、签名校验晚于装载），本轮修完，
并在测试中牵出两个更底层的问题。

- **`poweroff` / `reboot` 进内核 shell（44 条命令）**：`acpi_shutdown()` / `acpi_reboot()`
  早已优先调用固件 `ResetSystem`，但镜像里没有任何入口，是死代码。现在 `poweroff` 与
  `reboot` 直接可用，**UEFI 下实测** `efi-rt: ResetSystem(shutdown|cold reset)` 后 QEMU
  退出；BIOS 下走 ACPI / 键盘控制器回退
- **ACPI S5 在 BIOS 上从来没成功过**（本轮实测暴露）：写 `0x3400`（SLP_TYP=5）回读得到
  `0x1400`——SLP_EN 被硬件丢弃，机器不关机。两个根因：① 传统 BIOS 可能把芯片组留在
  legacy 模式（`PM1_CNT.SCI_EN == 0`）；② QEMU 的 PIIX4 用 **SLP_TYP=0** 表示 S5
  （不是 5/7）。现在先按 ACPI 规范把 `FADT.ACPI_ENABLE` 写入 `SMI_CMD` 并轮询 SCI_EN，
  再依次探测 5 → 7 → 0；**实测 BIOS `poweroff` 成功断电**
- **签名校验提前到装载之前**：原先在校验前就把内核 PT_LOAD 段写进了内存；虽然拒绝时
  不会执行，但"先验签再装载"不成立。移到 ELF 头校验之后、段拷贝之前，三个对抗用例
  （有效 / 改签名 / 改摘要）结果不变
- **测试脚本超时**：自检从 208 项涨到 240+ 项，`scripts/uefi_loader_test.sh` 默认 90 s
  在 TCG 上已临界（本轮复现一次假 FAIL），默认改为 180 s
- 文档：LIMITATIONS 的内核 shell 命令数由 42 更正为 44

---

## v4.7.10 (2026-11-06) — v4.7.9 四项 UEFI 特性的独立验证 + 3 处修正

对 `ec93418`（v4.7.9）的运行时服务、GOP 像素格式、签名内核、多 ESP 四项做独立验证，
不改动其设计。完整报告见 [docs/evidence/ACCEPTANCE-LOG.md](../evidence/ACCEPTANCE-LOG.md)。

**验证结论（全部实测，非引用作者脚本）**

- **Runtime Services 真实可用**：`SetVirtualAddressMap` 返回 `0x0`、模式=virtual、
  4 个运行时区通过校验；`GetTime` 返回真实时间并被 RTC 采纳；
  `GetVariable("PlatformLang")` 读到 3 字节。`-smp 4` 自研 loader 启动 242/242
- **签名内核的 RSA 真的在算**：只翻转签名字节（摘要不变）→ 拒绝且 `reason 0x4`；
  只翻转摘要 → `reason 0x3`；有效签名可启动。主机侧 KAT 36/36
- **多 ESP 跨卷可用**：内核只放在第二个 FAT 卷时 `loaded from alternate ESP` 并正常启动
- **24bpp**：内核侧为通用像素格式化，24bpp 有逐字节断言；真实 GOP 端到端只覆盖 32bpp
  （OVMF 不提供 24bpp 模式，作者文档已如实声明）

**修正**

- `scripts/verify_fb_loader_va_probe.sh` 已成空测试：它 sed 的目标常量现在只存在于
  注释中，补丁无效、启动的是同一个 loader，永远 PASS。重写为**常量一致性门禁**
  （loader/kernel 的 framebuffer VA 必须相等且为 PML4[256]，并实跑真实 GOP 渲染）
- `collect_runtime_regions()` 在运行时区超过数组上限时静默截断，内核会接受不完整列表。
  改为失败关闭（超过上限即判定不可用）
- `docs/architecture.md` 累积 41 个 UTF-8 BOM，清除为 1 个

---

## v4.7.9 (2026-11-01) — 四项 UEFI 遗留项收尾：运行期服务、GOP 像素格式、签名内核、多 ESP 回退

v4.7.8 报告的「仍未做」表里还剩四项 UEFI 工作，本轮把它们全部做完；打开 GOP 控制台
的过程中又暴露并修掉一个既有 P0。逐条证据、验证矩阵与仍存在的限制见
[docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **新增·UEFI Runtime Services 交接**：loader 在 Boot Services 存活时收集
  `EfiRuntimeServicesCode/Data` 区段并发布 runtime 表；`ExitBootServices` 之后以
  恒等虚拟映射调用 `SetVirtualAddressMap()`（固件拒绝则如实降级为物理模式）。内核新增
  `kernel/efi_runtime.c` 调用层（ms_abi 函数指针、`RUNTSERV` 表头校验），`rtc.c` 改用
  `GetTime()` 作时间源（带合理性校验，失败回退 CMOS），`acpi.c` 关机/重启优先
  `ResetSystem()`。boot_info 升到 v3，v1/v2 前缀逐字节不变。**实测 OVMF：`set-virtual
  status 0x0`（虚拟模式生效）、`GetTime` 与 `GetVariable("PlatformLang")` 真实返回**
- **新增·签名内核加载**：自写 SHA-256（FIPS 180-4，流式）+ RSA-2048 PKCS#1 v1.5 验签
  （Montgomery CIOS）与 312 字节分离签名文件 `<kernel>.sig`；`make sign-kernel` 签名，
  固件 `SecureBoot=1` 或 `make uefi SB_FORCE=1` 时强制校验，失败打印
  `SECURITY VIOLATION` + reason code 并拒绝交接。**实测：C 验签器宿主自测 40/40 全过
  （含 1,000,000×'a' FIPS KAT、11 个 RSA 负例、真实内核镜像 e2e、Python hashlib/pow
  交叉验证），同一镜像两次签名字节一致。**四种策略场景实跑通过：签名内核
  `verified=yes` 启动并跑完 240/240、未签名（reason 1）与篡改（reason 3）被拒、
  策略关闭时未签名内核照常启动**
- **新增·多 ESP / 多路径内核回退**：loader 枚举所有 SimpleFileSystem 卷（自身卷优先），
  依次尝试 loader 同目录、`\boot\kernel.elf`、`\kernel.elf`、`\EFI\AURORA\...`、
  `\EFI\BOOT\...`、`\aurora\...` 及大写变体；全失败时明确报
  `kernel image not found on any SimpleFileSystem volume` 并拒绝跳转
- **新增·通用 GOP 像素格式层**：`kernel/fb_format.c` 支持 32bpp BGRX/RGBX、24bpp
  BitMask（两种字节序）、16bpp RGB565、15bpp XRGB1555、10:10:10:2、padded pitch、
  裁剪与格式无关滚动；console 与 DRM/compositor 屏幕路径全部改走它，客户窗口表面仍是
  内核内部 32bpp BGRX。**新增 30 项逐字节自检断言**
- **修复·P0（打开 GOP 控制台时暴露的既有缺陷）**：`exec()` 地址空间只复制 0–1 GiB
  内核恒等子树，而 framebuffer 在 1 GiB 之上 → 用户任务第一次输出即缺页，panic 打印器
  经同一故障递归、32 层 MCS 锁槽锁死（`MCS LOCK PANIC: stage=3`）。loader 改为把
  framebuffer 映射进内核半区 `PML4[256]`（VA `0xffff800000000000`，2 MiB 写直达页）
  并交接该 VA；旧的"framebuffer 必须在 1 GiB 以下"限制随之消失。**实测：QMP 截图为
  1280x800 的完整控制台（像素/版式分析 12/12 PASS），同一启动 240/240 项自检到登录提示**
- **修复·`mcopy` 覆盖提示 / mtools offset 语法把验收队列卡死 14+ 分钟**：
  `scripts/uefi_loader_test.sh` 加 `exec </dev/null`，回读 ESP 改为先 `dd` 抽分区到
  `/tmp` 再由 mtools 操作；两个 `verify_v479_*.sh` 沿用
- **改进·构建**：EFI loader 改为多翻译单元编译（`boot/*.c` → `build/efi_*.o`），并加
  `build/efi_flags.stamp` 记录 `SB_FORCE` 值——只改 CFLAGS 的开关 make 看不见，旧行为
  会在切换 `SB_FORCE` 后链接陈旧的非强制 loader（强制策略测试会假通过）；新增
  `make sign-kernel` 目标（详见 [docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md) §2）
- **改进·自检**：结果缓存 256 → 384 项；新增 30 项 `fb:` 断言 + `efi-rt` 记账
  （BIOS/multiboot 路径 1 项 "not applicable"，UEFI 路径 4 项真调用断言），
  **实测 BIOS 单核 237 项、UEFI 单核 240 项**（按平台分别为 206+31 / 206+34），
  仍以启动横幅 `All Tests Passed (N executed, M recorded, 0 failed)` 为准
- **文档**：README/LIMITATIONS 同步（运行期服务、签名内核、多 ESP、GOP 格式与"仍未做"
  边界）；v4.7.8 报告 §四 的四项已完成

---

## v4.7.8 (2026-10-31) — 自研 EFI loader 强化：ACPI/SMP 交接、内存图与协议版本

自研 loader（`boot/efi_main.c`）此前只能把内核拉起来，**拿不到 ACPI**：`acpi_init()`
只扫 EBDA/BIOS，UEFI 下必然空手而归，于是 `-smp 4` 的自研 loader 启动永远是单核，
也没有 S5 关机。本轮把它补成一个真正的引导器。

- **ACPI 交接（核心）**：从 EFI 配置表（ACPI 2.0 / 1.0 两个 GUID）取 RSDP。
  - 若 RSDP、根表、MADT 都在内核的 1 GiB 恒等窗口内 → 直接传原地址；
  - 否则把 **RSDP + 一份精简 XSDT + MADT(+FADT)** 复制到 1 GiB 以下，改写 `rsdt/xsdt`
    指针、重算 RSDP 的两级校验和与 XSDT 校验和，再交给内核。
  内核侧新增 `acpi_adopt_rsdp()` 的调用点（`main.c`），并顺带缓存 FADT。
  **实测**：`-smp 4` 下自研 loader 启动从 206 项断言（单核）变为 **208 项**，
  串口可见 `smp: detected 4 CPU(s)`、`acpi: adopted RSDP, MADT at 0x...`；
  强制走重定位路径（`-DLOADER_FORCE_ACPI_RELOC=1`）同样 208/208，校验和全部通过
- **内存图不再静默截断**：`mmap[]` 从 256 项扩到 512 项；仍放不下时置
  `mmap_truncated` 并在 ConOut 与内核日志各报一次（旧的静默截断会把已占用内存
  当成空闲交给 buddy）
- **boot_info 协议版本化**：结构升到 v2（新增 ACPI 字段、扩大 mmap），内核启动时打印
  `uefi: boot_info v2 (N mmap entries)`；版本不匹配时明确警告"loader 与 kernel 需一起重建"，
  而不是按旧布局误读
- **SFS GUID 宏同步**：`uefi.h` 里的 `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID` 仍是
  v4.7.0 之前的错值（`0x0964E5B2`），`efi_main.c` 靠局部常量幸免。宏已改正，
  避免新的代码路径再次引入"打不开文件系统"
- **日志不再自相矛盾**：`acpi_init()` 在 UEFI 下找不到 RSDP 时不再打印
  "ACPI unavailable"，改为"legacy BIOS 区域没有 RSDP（其它引导通道可能提供）"，
  随后由 loader 的交接日志与 `[ OK ] ACPI` 接上

---

## v4.7.7 (2026-10-31) — 假实现（stub）清理批次：15 个系统调用变为真实实现

v4.7.5 审查报告列出的 40+ "假实现" 中，本轮把**能从 ring 3 观测验证**的
15 个改成真实现，并新增 `userspace/stub_test`（43 项断言）作为回归门禁。
逐条证据与仍然保留的限制见 [docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **sendfile**：原实现用 `sys_read/sys_write` 传内核缓冲，被用户指针校验一律拒绝 →
  恒 EFAULT。改为内核内 `vfs_read/vfs_write` 循环（64 KiB 分块），支持 `offset`
  指针语义、CAP 型 fd 的读/写能力校验。**实测：27 字节整段复制，目标文件内容一致**
- **getpeername**：原恒 ENOTCONN。TCP 走 `tcp_getpeername()`，AF_UNIX 新增
  `unix_getpeername()`（返回对端绑定路径），非套接字 ENOTSOCK。**实测通过**
- **arch_prctl**：原对任何 code 恒成功且不生效。**结论：本内核无法支持用户 TLS 基址**
  ——内核用 `-fstack-protector-strong`，栈金丝雀在 `%fs:0x28`（FS 基址被内核占用），
  两个 GS MSR 又被 `smp_set_gs_bases()` 用于 per-CPU 状态。尝试在切换时写
  `IA32_FS_BASE` 会让下一个函数尾声比对用户态金丝雀并挂死整机。因此改为
  **SET_* 返回 ENOTSUP、GET_* 返回真实基址 0**，不再假装成功
- **capget / capset**：原恒返回 0。按 Linux `_LINUX_CAPABILITY_VERSION_3` 布局填充
  eff/perm，capset 只允许**收窄**（任何超出 permitted 的位 → EPERM）
- **getrusage**：原不填缓冲。现在填 utime（tick 计数换算）、majflt、nvcsw；无内核态
  时间拆分，因此 stime 如实为 0 而不是编造
- **syslog**：原恒返回 0。READ/READ_ALL 经内核 bounce buffer 读日志环并复制到用户，
  SIZE_BUFFER 返回容量，CLEAR 等需权限的动作用 EPERM 明确拒绝
- **getgroups / setgroups**：原有名无实（恒 0 / 接受后丢弃）。改为 per-task
  `groups[16]`，setgroups 需 euid 0，getgroups 遵循 size==0 查询、size<count 的 EINVAL
- **umask**：原来是无人消费的全局变量。改为 per-task 字段，并在 `open(O_CREAT)`、
  `mkdir` 后按掩码收紧权限；**同时修好 `stat/fstat` 硬编码 0755 的问题**，
  否则掩码永远观测不到（实测 0600 / 0700）
- **getsid**：原忽略参数。改为按 pid 查会话，非法 pid → ESRCH
- **setfsuid / setfsgid**：原只读不写。改为按 real/effective/saved 规则设置并返回旧值
- **set_tid_address**：原只存指针，退出侧没实现。`do_exit_current()` 现在清零该字并
  `futex_wake()`（pthread_join 语义）
- **ioctl(console)**：原任意请求恒成功。实现 TCGETS/TCSETS/TCSETSW/TCSETSF（含 ECHO
  开关，真的控制行编辑回显）与 FIONREAD，其余 ENOTTY；fd 0..2 未打标签时也按终端处理
- **alarm / setitimer / getitimer**：原恒 0。ITIMER_REAL 由 100 Hz tick 驱动
  （`alarm_ticks` 倒计时并投递 SIGALRM），虚/档计时器 EINVAL
- **nice / getpriority / setpriority**：原来 setpriority 是"加到优先级"且忽略 which/who。
  改为 per-task `nice_value` + `priority = 128 - nice*3` 的真实映射（权重仍由 priority
  驱动），非本人/提权需 euid 0
- **prctl**：补 PR_SET_NAME / PR_GET_NAME（真正写 `task_struct.name`，ps 可见）、
  PR_GET_DUMPABLE/PR_SET_DUMPABLE 明确语义
- **新测试**：`userspace/stub_test.c`（43 项断言，`exec /stub_test` 输出
  `STUB-TEST: all passed`），已加入 `USER_BINS` 与嵌入镜像

---

## v4.7.6 (2026-10-31) — v4.7.5 审查报告修复批次（P0×1 / P1×8 / P2×4）

针对 `AuroraOS_v4.7.5_全面审查与真实验证报告.md`。逐条证据与未修项见
[docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **P0·UEFI 双路径 panic**：`smp_init()` 的三个单核回退分支在持有 `smp_init_lock`
  时执行 `cpu_data[0].current_task = NULL`。v4.7.5 把 `current` 改成 per-CPU 之后，
  MCS 的解锁校验读到 owner=NULL 而记录帧的 owner 是真实任务 → `stage=7` panic；
  UEFI 路径必走回退分支，因此**两条 UEFI 启动路径都在 40% 崩溃**。改为
  `sched_bsp_restore()` 重新发布 BSP 身份。**实测：OVMF+GRUB 208/208 到登录界面，
  自研 loader 206/206，均无 panic**
- **P1·UEFI 下 SMP 退化**：`acpi_init()` 只扫描 EBDA/BIOS，GRUB-EFI 通过 Multiboot2
  tag 给的 RSDP 虽被 `smp_init()` 找到却从未解析 → `-smp 4` 的 UEFI 启动只有 1 核。
  新增 `acpi_adopt_rsdp()`，在 `smp_init()` 里采用该 RSDP 解析 XSDT/RSDT 并缓存 MADT。
  **实测：OVMF 路径从 206 项（单核）变为 208 项（多核自检）**
- **P1·用户态 shell 空行永久挂死**：`console.c` 的唤醒一次性（唤醒即清注册）+
  `sys_read` 读循环把"空行"（len==0）当"无数据"重复阻塞 → 一次空回车后控制台永久失联。
  唤醒不再注销注册，读循环用 `console_has_input()` 区分两种 0，并由读方在退出时
  `console_unregister_reader()`。**实测：`exec /shell` → 空回车 → `echo alive-2` 正常**
- **P1·`ping <域名>` 字节序反转**：`dns_resolve()` 大端打包、shell 小端拆包 →
  实际发往 243.147.66.172 而非 172.66.147.243。改用 `dns_query()` 的字节数组接口
- **P1·journal_crash_test 栈越界读**：把 512B 栈缓冲传给按 `block_size`(≥1024) 拷贝的
  `journal_write` → 每次启动都越界读栈。改 `kmalloc(block_size)` 并在两条退出路径释放
- **P1·VMA 分裂漏取文件引用**：`vma_unmap_range()` 的 `*right = *v` 未 `vfs_file_dup`
  → 部分 munmap 后两个节点共享一次引用，第二次 close 引用下溢（UAF）
- **P1·shmat 回滚引用下溢**：失败回滚对**尚未 inc** 的页做 `page_ref_dec`（inc 在循环
  之后才补）→ 跨进程 UAF。改为只 unmap
- **P1·ARP 请求分支用带回退的接口**：只要 NIC UP 就替链路上任意 IP 回 ARP reply
  （含 8.8.8.8）→ 无差别 ARP 欺骗。改用精确匹配 `net_if_find_by_ip_exact()`
- **P1·纯 ACK 刷新重传门限**：`last_send_ticks` 在纯 ACK 时也被刷新，对端持续发包时
  未确认数据永远等不到 RTO。改为仅 data/SYN/FIN 刷新
- **P1·xHCI BAR 直接当指针**：QEMU 把 xHCI BAR 放在 0xFD000000+（1 GiB 恒等映射外），
  首次读能力寄存器即缺页 panic。改用 v4.7.3 的 `pci_map_bar_mmio()`（此前默认配置
  不挂 xHCI，所以从未被触发）
- **P1·哈希戳漏 `user/`**：`USER_SRC_HASH` 只哈希 `userspace/`，改 `user/ls.c` 后
  携带新 mtime 的旧二进制可绕过防陈旧机制。已纳入 `user/*.c`
- **P1·冒烟脚本假通过**：`full_smoke.sh` 只打印 panic 计数与裁决、恒 exit 0。改为
  fail-closed（无裁决行/有 panic/自检失败均非零）
- **P2**：UEFI 路径的 `STACK OVERFLOW DETECTED! canary=0x0` 误报（canary 仅由
  Multiboot 入口写入，0 表示未初始化）；文档口径更正——syscall 192 个 dispatch case /
  183 编号并新增 8 个 ABI 冲突编号清单、tmpfs 为独立实现（非复用 RamFS）、
  virtio_net 收包为 O(1) 自由链表、自检单核 206/多核 208

---

## v4.7.5 (2026-10-31) — per-CPU 运行队列 / AP 任务调度落地

在 v4.7.4 的 per-CPU `current`、每 CPU idle 任务与 AP 调度循环骨架上补齐协议、
修掉跨核竞态，并在 QEMU `-smp 1/2/4/8` 实测：每个在线 CPU 独立调度并真实执行任务。

- **修复·BSP 身份丢失（启动即挂）**：`smp_init()` 会 `memset(cpu_data)`，v4.7.4 只在
  `schedule()` 里发布 `current`，清零后 BSP 的 `current_task`/`kernel_stack` 变 NULL，
  `/hello` 首个用户任务被 SIGILL、随后 MCS 预算告警刷屏（`-smp 1` 同样复现）。
  新增 `sched_bsp_restore()` 在 memset 后立即重发布（MCS 以 `cpu_data[0].current_task`
  作早期 owner，必须在取 `smp_init_lock` 之前恢复，否则 stage-7 解锁 panic）；
  `sched_set_current()` 改为 GS 已生效时只写本核槽位，AP 不再覆盖 `boot_current`；
  MADT 解析不再把 CPU0 的 `current_task` 清回 NULL
- **修复·AP 上用户态 syscall #UD（SIGILL）**：EFER/STAR/LSTAR/FMASK 与 CR0/CR4
  （OSFXSR、SMEP/SMAP）都是**每核**寄存器，此前只有 BSP 初始化。新增
  `syscall_init_cpu()` 并在 `ap_entry()` 中补齐每核 MSR 与 CR0/CR4（含 fninit）；
  用户任务在 AP 上也真正可用（`Hello from userspace!` 在 CPU2 实测）
- **改进·每 CPU 重调度标志**：全局 `need_resched` 换成 `cpu_data.resched_pending`
  （位于原 padding，`sizeof(cpu_data)` 仍为 256B、GS:200/208 偏移不变）；
  定时器 tick、IPI_RESCHED 与 `check_resched()` 只读写本核请求，消除“AP 置位、
  BSP 消费”的串扰
- **新增·pull 式工作窃取**：`schedule()` 在即将转入 idle 前调用 `smp_schedule()`；
  只窃 `TASK_READY` + `on_cpu == 0`（未在任何核上执行或已提交执行）+ 亲和性允许的任务，
  取最大 vruntime，双队列按 CPU id 顺序加锁，并保留源 CPU 至少 1 个可运行任务
  （否则两核互窃同一任务会活锁，实测出现 2942 次 ping-pong 无进展）；
  删除 smp.c 中从未接线的第二份 `smp_steal_task()` 与无人调用的
  `smp_enqueue_task()/smp_dequeue_task()`
- **修复·双核执行同一内核栈（#UD panic）**：`check_resched()`/`yield()` 会先把任务标
  `TASK_READY` 再由 `schedule()` 保存上下文，这段窗口里任务仍在原核执行；窃取器在此
  时把同一 task 挪到另一核执行 → `KERNEL PANIC: Unhandled exception 6 (#UD) at
  RIP=0x200002f`（执行进了 multiboot 头）。新增 `task_struct.on_cpu`（=CPU+1，切换
  完成后在**新栈**上清零），窃取与迁移一律要求 `on_cpu == 0`
- **修复·亲和性迁移重复入队**：`sched_setaffinity` 原先把任务 `smp_enqueue_task` 到
  新队列却不出旧队列（同一任务同时挂在两个 rq）。新增 `smp_migrate_task()`：READY
  任务原子搬移，RUNNING 任务只记掩码、到下次唤醒时迁移；`task_wakeup()` 也按掩码
  改写目标 CPU
- **修复·idle 走进 halt 路径**：陈旧 `need_resched` 让 `preempt_enable()` 把 BSP idle
  标 READY 后调 `schedule()`，无其他可运行任务时落到 halt 循环（“CPU 0 no runnable
  tasks”刷屏、启动停住）。`current == local_idle` 现在是显式分支，idle 永不 halt
- **修复·跨核唤醒被擦除**：`schedule()` 的 BLOCKED 收尾在持锁状态下重新检查状态，
  避免 task_block_current() 之后、schedule() 之前到达的唤醒被 `rq_tree_erase()` 抹掉
- **自检**：`create_task` 断言接受 READY/RUNNING（AP 可能已抢先运行）；block/wakeup
  不再假设跨核唤醒后立即 READY；`smp stress` 在 `num_cpus > 1` 时**断言**至少两个
  CPU 真实参与（旧行为只打印）
- **诊断修复（v4.7.5 补丁，全部来自真实启动日志/项目门禁）**：
  - `log_trace()` 只认 `%s/%d/%u/%x`，遇到 `%p`/`%llx` 会原样打印且**不消费参数**，
    导致后续参数整体错位——MCS 告警曾显示 `lock %p word=0x25df04c depth=97`
    （实际 0x25df04c 是锁地址、97 是锁字）。补齐 `%p`（64 位指针）与 `l/ll` 修饰，
    MCS/异常日志现在输出真实值
  - TLB shootdown 诊断：ACK 超时消息补充发送方 CPU；`pt_lock` 改为**先取锁再关中断**
    （等待方在开中断状态下排队，可响应其他核的 shootdown IPI）；ACK 等待期间强制
    开中断；fork 克隆页表时逐页广播改为本地 `invlpg`（地址空间只有一个任务、且
    `on_cpu` 保证不在两核并发执行，迁移会重载 CR3）；2MB 拆分/回收/COW 的 512 次
    逐页 shootdown 合并为一次整表刷新。自检多核下仍可能出现一次
    `tlb: ACK timeout ... retrying as full flush`（随后降级整刷并重试成功，208 项全 PASS），
    彻底消除需要惰性/批量失效协议，已写入 LIMITATIONS
  - `scripts/audit_self_developed.sh`：修正 3 处把普通英文（reported/taken/derived
    from）误判为代码来源短语的假阳性，并把 `github.com/actions`、`.review/`、
    `docs/archive/compliance_report.md` 标注为文档/工具引用（非代码出处）；**标准与 --strict
    模式均通过**
  - 行尾：7 个被本轮编辑过的文件恢复为 LF（`make normalize-eol` + `check_eol` 通过）
- **验证（QEMU，全部以启动日志为准）**：`-smp 1` → `All Tests Passed (206 …)`；
  `-smp 2/4/8` → `All Tests Passed (208 …)`；`smp stress` 4 个 worker 分别在
  2/3/4 个 CPU 上被观测执行；`-smp 4` 抓到 3 次真实窃取迁移（pid 7/11/15，
  CPU3→CPU2/CPU1）；`-smp 4` 同时验证 `/hello` 在 AP 上运行并正常退出
- **文档**：LIMITATIONS/README/completion_status/DESIGN/architecture 同步为
  “真实 per-CPU 调度”，并写明剩余边界（运行中任务无 stop-the-world 迁移、无 NUMA、
  无 RT 类、抢占点仍在系统调用返回）

---

## v4.7.3 (2026-10-31) — 验证报告修复批次（2×P0 / 6×P1 / 5×P2）

针对 `AuroraOS_v4.7.2_全面真实验证报告`（QEMU 10 + OVMF，全流程实测）与随附
`nvme_panic日志.txt`。逐条证据与未修项见 [docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **P0·调度饥饿（S-01）**：`min_vruntime` 只增不减——被选中任务的 vruntime ≤ 全局下限时
  每次调度都 +1，下限以 ~300/s 膨胀到 18420，而树内真实最小值只有 9467；新 exec 的任务
  初始化为该下限，要等运行中的任务"追平"才被调度（实测 25~60 s）。改为**双向跟踪树最小键**，
  并去掉等值时 +1 的复利项。实测 `exec /hello` **8/8 在 0.06 s 内出结果**（此前 4/12 < 5 s）
- **P0·NVMe 挂载即 panic（B-04）**：驱动把 BAR0 物理地址（0xfebf0000，超出 1 GiB 恒等映射）
  直接当指针解引用 → CR2=0xfebf0014 缺页 panic。新增 `pci_map_bar_mmio()`（标准
  write-all-ones 探测 BAR 大小 + 映射进内核高半区 64 MiB 场地），NVMe 改用它。
  修完暴露第二层：ASQ/ACQ 是 `kmalloc` 的 slab 块，ACQ 落在 0xffc0800（非 4 KiB 对齐），
  控制器回 CSTS.CFS 而非 RDY → 队列改用 `alloc_pages` 页对齐 DMA 内存。
  **实测：controller enabled、namespace 1 = 131072×512 B、nvme0 注册、自检 206/206、无 panic**
- **P1·哈希戳死代码（B-01）**：`userspace.sha` 未进依赖图，规则永不执行。改为
  `$(USER_BINS): | $(BUILDDIR)/userspace.sha`（order-only：先跑戳、改动时删除旧二进制，
  且不污染链接命令的 `$^`）
- **P1·88 个 CRLF 文件（B-02）**：全库归一化为 LF；新增 `scripts/check_eol.sh` +
  `make check-eol`、`make normalize-eol`
- **P1·run.sh 注释（B-03）**：代码早已是 pflash 双文件，但注释仍写 `-bios OVMF_CODE_4M.fd`
  （3.5 MB 非 2 的幂，QEMU 必拒），已改正并写明原因
- **P1·head/tail -N（B-05）**：只认 `-n N`，`head -5 f` 把 `-5` 当文件名。新增共享解析器
  支持 `-N`、`-nN`、`-n N`
- **P1·procfs（B-07）**：`/proc/interrupts` 空 → perf 的 per-vector 计数器从未被调用；
  在 PIT(32) 与键盘(33) 处理里补 `perf_irq_inc`。`/proc/mounts` 两条硬编码 → VFS 新增
  挂载登记表 `vfs_list_mounts()`。`/proc/filesystems` 补 devtmpfs/fat32/squashfs，
  并删掉 shell 里那份三行硬编码（统一走 procfs）
- **P1·mkdir 假报错（B-08）**：未复现（`mkdir newdir` 走 `vfs_mkdir` 返回 0，实测无错误输出；
  见报告 §二）
- **P2**：测试脚本提示符正则改为真实 cwd（`guest@aurora:/$`）、`uefi_loader_test.sh` 增加
  真实判定（此前恒 exit 0）、`regression_test.py` 的 cat 文案断言同步、
  README 命令表补 `ping`/`gui`/`autotest`、sysinfo 的 Build 日期改用 `BUILD_DATE`
  （此前硬编码 2026-06-20，与 uname 矛盾）、syscall 数量统一 183、
  LIMITATIONS 用户态 Shell 口径改为"约 25 条分派（help 列 22 项）"、
  README/ completion_status 的"loader 从未在固件下启动"矛盾文案更新

---

## v4.7.2 (2026-10-30) — 深度审计报告修复批次（2×P0 / 17×P1 / 30×P2 中的可落地项）

针对 `AuroraOS_深度审计报告_v4.7.1.md`（QEMU 10 + OVMF + 4 路并行静态审查）。
逐条根因与实测证据见 [docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **P0·waitpid(-1) 挂死控制台（D-2/S-A7）**：无子进程时不再永久阻塞，返回 ECHILD；
  阻塞路径增加 `signal_would_deliver → EINTR`，Ctrl+C 可中断
- **P0·dynhello 崩溃（D-1）**：本地 3/3 次复跑均为 `dynamic link OK`，崩溃签名
  （RIP=0x1026）与 v4.7.0 的 PLT 蹦床错误完全一致 → 判定快照内嵌了旧 ld.so。
  构建改为**按源码哈希**强制重建用户态程序，快照携带的陈旧二进制无法再被链接进镜像；
  同时加固 ld.so（DT_SYMTAB/STRTAB/RELA/JMPREL/GOT 必须落在 PT_LOAD 内、COPY 目标校验）
- **P1·时钟（D-3/S-C1）**：RTC 只读一次缓存 boot epoch，墙钟 = epoch + uptime（此前
  是"当前 RTC + uptime"，每秒快一倍，实测漂移 98 s）；顺带补 tv_usec
- **P1·mprotect 被 COW 旁路（S-A1）**：VMA 回写循环的边界判断把"恰好覆盖"的 VMA 整个
  跳过；改为 `vma_set_prot_range()` 精确裁剪/分裂
- **P1·sbrk 覆盖存活堆页（S-A2）**：从 `round_up(old_brk)` 开始、跳过已映射页
- **P1·vfork 死代码（S-A3）**：`sys_vfork` 传 `CLONE_VFORK`
- **P1·fork 不继承 cwd/env（S-A4）**：补齐两块固定数组
- **P1·ext2 权限/大小丢失（S-B1）**、**新目录 links=1（S-B3）**：lookup 传播
  size/mode，目录 links 从 2 起
- **P1·AP tick 冒充 BSP（S-C2）**：`current_cpu_id()` 不再等 `smp_sched_ready`，
  GS 就绪即用自身 cpu_id（带 self 指针校验）
- **P1·Ctrl+C 互斥失效（S-C3/W-1）**：`signal_lock`/`pid_lock` 全部改为关中断获取
- **P1·工程化**：`make iso` 校验 El Torito 引导目录（D-5）；`run_qemu_test.py` 改为
  轮询真实裁决（S-D1）；`regression_test.py`/`smoke_test.py` 用 guest 登录（S-D2）；
  网络端到端脚本改为失败即非零（S-D5）
- **P2**：COW 私有副本泄漏（S-A5）、裸页表遍历改加锁访问器（S-A6）、sa_mask 不可阻塞
  SIGKILL/SIGSTOP（S-A8）、getenv 补 NUL（S-A9）、brk VMA 锚点（S-A10）、
  ramfs/tmpfs 稀疏空洞清零（S-B5）、journal 自测缓冲按块分配（S-B6）、
  ext2 拒绝不兼容特性（S-B9）、TLB ACK 超时追发全量失效（S-C4）、
  virtio 槽位线性分配（S-C5）、printf `%d` 负数与 `%x` 前缀（D-7/S-D6）、
  getdents 边界（S-D7）、ls 路径越界（S-D8）、口令常量时间比较并清零（S-D10）、
  提示符/env 使用真实登录名（D-8/S-D11）、ld.so 表指针校验（S-D12）、
  `.gitattributes` 与 distclean 补全（S-D13）、文档数字校正（S-D14）
- **P0/P1·EFI 基线（D-6）**：clone 不再深拷贝内核映射（EFI 路径 0-4 GiB 恒等映射
  曾被当作可写 2 MiB 页逐个复制，导致分配失败→SKIP 204 项）；可写 2 MiB 页改为
  只读共享 + 写时复制；自检超时预算由 ~20 s 放宽到 ~100 s（挂死检测而非性能门禁）
- **未修**（逐条见报告 §五）：map_page 中间表回滚、unlink-while-open 块回收、
  >12KiB 目录维护、squashfs 符号链接与 mode、fat32 LFN/尺寸持久化、行解析引号、
  其余诊断类脚本、NVMe/xHCI 实测项

---

## v4.7.1 (2026-10-25) — 第三方验证报告修复批次（6×P0 / 11×P1）

针对 `AuroraOS_v4.7.0_全面真实验证报告`（QEMU 10 + OVMF + 6 路静态深审）。逐条根因、
代码位置与实测证据见 [docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **P0·用户态可崩内核**：`mmap(MAP_FIXED)` 改为先校验后 unmap（且只拆 4KB 用户页）；
  用户态 NULL 读/野取指统一投递 SIGSEGV，不再 panic；OOM 改 SIGKILL 防活锁
- **P0·动态链接**：ld.so PLT 蹦床栈偏移差 8 字节（v4.6.0 引入），`exec /dynhello` 恢复
  `dynamic link OK`
- **P0·自研 EFI 启动链（四重缺陷全修）**：SFS GUID 笔误、内核链接基址与 OVMF 保留内存
  冲突（1 MiB→32 MiB，`load_addr` 改用链接符号、Makefile 补 `linker.ld` 依赖）、
  GetMemoryMap 状态码编码、内核入口 ms_abi。**首次在 OVMF + FAT ESP 下实测启动到登录界面**
- **P1**：futex 键改物理页+偏移；管道环延迟释放；swap 槽泄漏；ls/which 走目录流；
  echo 服务器改多连接轮转（去掉 ~2 s TTL、RST 不再楔死）；TCP 零校验和拒收；
  IOAPIC 路由 IRQ1 + 键盘 stub LAPIC EOI（PS/2 键盘实测可用）；journal 环回与事务属主；
  ext2 inode size/mode 落地
- **P2（14 项）**：swap_in OOM 不再丢数据、IRQ stub 栈对齐、PIC EOI、VMA 残留/分裂、
  fork 继承 brk、sbrk 收缩 unmap、伪文件系统 inode 泄漏、virtio MMIO 窗口按设备分配、
  virtio_blk BAR 映射（补齐 v4.7.0 的不实声称）、exec/解释器 VMA、xHCI 端点上下文位域
- **文档**：修正 syscall_test 断言数（38）、用户态 Shell 命令数（27）、ld-so 行数、
  EXT2 三重间接块、tmpfs、FAT32 限制、SACK 能力描述、sched.c 注释、sysinfo 调度器标签；
  官方 `scripts/smoke_test.py` 改为 guest 登录（v4.7.0 加密码后它自己失败了）
- **验证**：单核 10/10、64 MB 2/2、SMP4 2/2、SMP8 2/2、OVMF ISO 通过、
  EFI loader 通过、fault_test 4/4、syscall_test 38/38、dynhello/键盘/TCP 长会话/RST/UDP 全过
- **未修**：SACK 发送侧重传、tcp_lock 忙等、ext2 写路径若干项、fsck、NVMe/xHCI 实测、
  AF_UNIX 引用、ld.so RWX、libc 格式宽度、模块本地符号（逐条见修复记录 §四）

---

## v4.7.0 (2026-10-24) — 动态正确性修复批次（真实验证报告 C-1…C-4）

针对 2026-10-24 第三方全真实验证报告（QEMU 实机、27+ 次引导、中断级跟踪）暴露的
四个一票否决缺陷与全部 High/Medium/Low 项。逐条根因、代码位置与本地实测数据见
[docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **修复（C-1·引导 #DF）**：MCS 槽位从"深度栈"改为每 CPU 位图分配，解锁即释放，
  跨任务抢占不再无限抬高深度；`mcs_lock_panic` 改为纯串口无锁报告器并转储全部
  持有帧，消除"panic → log_printf → 再 panic"的递归爆栈
- **修复（C-2·SMP 死锁）**：AP 不再 memset 掉 MADT 写入的 `lapic_id`，也不再被
  全局缓存覆盖为 BSP 的 ID；IPI 终于送达目标核，TLB shootdown 的 ACK 正常返回
- **修复（C-3/H-1/H-2·syscall 返回链）**：`syscall.S` 返回路径在弹寄存器前
  漏了 `add $16`，`pop %rax` 取到的是用户 RSP，导致所有路径类 syscall 返回
  栈地址、errno 永不设置、mmap 把栈顶当地址返回（写入即 SIGSEGV）、第二次
  `exec` 的 `iretq` 以 #GP 失败；同时修正 RSI/RDI 弹栈顺序
- **修复（H-2·mmap/VMA）**：mmap 窗口改为 `ASLR_MMAP_BASE` 起、上限
  `ASLR_MMAP_LIMIT`（低于栈 ASLR），新增 `vma_find_gap()` 按已有 VMA 找空洞；
  `shmat` 默认地址复用同一逻辑
- **修复（C-4·virtio-net）**：modern capability 优先（transitional 设备不再误走
  legacy）；PCI BAR 显式映射进内核高半区（原先直接解引用 0xFE000000 物理地址
  触发内核 #PF）；`queue_select`/`queue_notify_off` 改按字节偏移访问（原
  `[off/4]` 截断导致所有队列配置写到 queue 0）；modern 头长度改为 12 字节；
  修正 `driver_feature_select`/`driver_feature` 偏移；virtio-blk 同类问题一并修复
- **修复（H-4）**：`printk` 整行持有控制台写锁，SMP 日志不再字符级交错
- **修复（M/L）**：`%p` 按 64 位指针取参；登录增加口令（root 默认 `aurora`，
  仅存 SHA-256，输入掩码；guest 无密码）；mkdir/rmdir/unlink 保留精确 errno；
  HPET 的 0xFED00000 MMIO 显式映射（不再 WARN 后禁用）
- **验证**：单核引导 10/10、SMP4 3/3、SMP8 2/2 跑完 206 项自检；连续
  `exec /hello` + `/cat` 无崩溃；`syscall_test` 0 失败；DHCP 获取 10.0.2.15，
  宿主 TCP echo 回显正确；release/debug 构建零警告
- **说明**：AP 参与任务调度仍未启用（README 与 LIMITATIONS 保持如实描述）；
  本轮只做本地提交，未推送 GitHub

---

## v4.6.0 (2026-10-24) — 深度审查修复批次

按 2026-10 深度审查报告（514 项：24 Critical / 111 High / 198 Medium / 181 Low）修复
安全、并发、文件系统、网络、构建与文档问题。逐条修复记录、验证方式与未修项见
[docs/archive/FIX-REPORTS-INDEX.md](../archive/FIX-REPORTS-INDEX.md)。

- **安全**：用户指针校验补 PTE_USER 与恒等映射区排除；能力位仅 init 满权、fork/exec
  不继承；seccomp 边界改 64 位比较；信号投递补 `tf->rcx`（恢复用户态 handler）；
  VFS inode 引用计数、页引用计数、COW/mprotect、pipe 唤醒、task 释放路径修复
- **文件系统/网络**：ext2 块组描述符溢出、FAT32 fat_cache 越界、squashfs 回退溢出、
  TCP 选项死循环、IPv4 分片重组、NVMe PRP/队列头修复
- **构建/CI**：`WERROR=1` 追加式告警开关；debug/release 分目录对象树；CI 触发条件、
  QEMU 自检判定、JUnit 生成、产物链、发布流程全部改为真实门禁；`scripts/` 内的
  硬编码路径、失效脚本与空闲动作清理
- **文档**：版本统一 v4.6.0；删除 SMP AP 参与调度、KASLR、模块签名默认可用、
  多架构可构建等不实宣称；`test_report` / `architecture` / `DESIGN` / `configuration`
  等按代码事实修订
- **说明**：本版本不宣称"CI 全绿"；CI 已改为真实门禁（失败即失败），最近一次本地
  验证见 [docs/archive/test_report.md](../archive/test_report.md)，运行期数字以启动横幅为准

---

## v4.5.2 (2026-10-17) — 运行时缺陷修复批次（v2/v3 审计）

- **修复（P0·自旋锁）**：MCS 排队锁重写为教科书式队尾交接。原实现把"当前 CPU 不是队尾"当成错误并 panic，实际那是 MCS 的正常状态（有人排在我后面），2 核启动必然崩溃；递归加锁改为独立的持有者栈帧，不再占用锁字里的"递归位"（该位在 MCS 语义下不可靠）
- **修复（P0·SMP AP 启动）**：AP 三重故障四处根因——① AP 栈指针把立即数 `0x83D0` 当地址（应为 `mov 0x83D0,%rsp`），AP 实际跑在引导页内的 200 字节栈上；② AP 的 `EFER.NXE` 未置位，访问内核 NX 页触发保留位 #PF；③ AP 从未安装内核 IDT，`sti` 后第一个时钟中断读实模式 IVT 伪门；④ 各 AP 共享同一个栈。修复后 `-smp 2/8` 全部 CPU 上线并跑完自检
- **修复（P0·中断安全）**：控制台/日志锁改为关中断获取。定时器 IRQ 里打印诊断会重入本 CPU 已持有的控制台锁（自死锁）；另修复 `log_trace` 在 `smp_sched_ready` 之前所有 CPU 共用同一格式化缓冲区导致的截断
- **修复（P0·UEFI 早期崩溃）**：新增 `gs_bases_live` 标志，内核接管 GS 之前绝不解引用 `%gs:0`。UEFI 固件会留下非零 GS 基址，旧代码"读出来再判断是否合法"本身就是缺页；另修复 AP 的段寄存器重载把 MSR 编好的 GS 基址覆盖为 0
- **修复（P0·内核栈溢出）**：任务内核栈 16KB→32KB（order 3），并在栈底留一页未映射守卫页。审计实测 shell 的 exec 调用链约 20KB，溢出部分静默砸毁相邻内核对象，导致裸命令 `hello` 间歇 #UD panic
- **修复（P1·网络锁）**：TCP 重传定时器改用 `spin_trylock`（IRQ 上下文与任务上下文争同一把 `tcp_lock` 时为自死锁）；网络端到端因此恢复：DHCP 完成 DISCOVER→OFFER→REQUEST→ACK，TCP/UDP 回显可用
- **修复（P1·UEFI 内存探测）**：物理内存上限取"最高可用地址"而非"最大单区"，OVMF 下不再误报 8MiB/0 空闲页并导致分配器 OOM + `sched.c:348` 断言 panic
- **修复（P1·自检统计）**：结果缓存 128→256，执行计数先于入缓存，`/proc/selftest` 同时报告 executed/recorded，仅在记录完整时输出 `ALL PASSED`；补齐 6 处"只打印不记录"的 PASS 行
- **修复（P1·驱动状态）**：驱动初始化改为三态真实上报（ready/absent/failed），不存在的硬件不再打印 `OK`，失败路径不再打印 `[ OK ]`
- **修复（P1·用户态）**：shell `exec` 相对路径解析、`uname` 版本字段、`ps` 进程名；`/proc/selftest` 与文档计数对齐
- **修复（P1·DHCP 洪泛）**：无网卡时不启动 DHCP；有网卡但无服务器时重试上限 2 轮后进入终态，不再无限刷日志
- **修复（P1·动态链接）**：`make` 的嵌入列表补齐 `dynhello`/`libdyn.so`/`ld.so`，与 `build_all.sh` 一致（此前默认构建静默少了三个程序）
- **修复（工程）**：Makefile 增加 `-MMD -MP` 头文件依赖（改 `.h` 不再静默不重编，曾导致"修好的内核没被编进去"）；干净 checkout 单命令构建自动生成用户态与嵌入源码
- **对齐**：版本号统一为 v4.5.2（代码注释 / banner / uname / CHANGELOG 一致）
- **已知限制**：多核可启动、AP 上线并响应中断、自检全过，但 AP 暂不参与任务调度（每 CPU 运行队列的锁协议待重做）；`boot/efi_main.c` 的独立 UEFI 加载器仍非验证路径，UEFI 实测走 GRUB→multiboot2→内核

---

## v4.5.1 (2026-09-05) — 系统调用补全 + System V IPC + swap + TCP 动态化

- **新增**：epoll 三件套（`SYS_EPOLL_CREATE/CTL/WAIT`，213/232/233）
- **新增**：ext2 写路径（`create/mkdir/unlink/rmdir` 接入 VFS `file_ops`）
- **新增**：System V IPC 三件套（共享内存 `shmget/shmat/shmdt/shmctl`、信号量 `semget/semop/semctl`、消息队列 `msgget/msgsnd/msgrcv/msgctl`）
- **新增**：swap 换页子系统（匿名页换出/换入，内核保留内存后备，缺页换入 + OOM 换出）
- **补全**：消除全部 74 个 ENOSYS 缺口，182 个 Linux ABI 编号全部实现
- **重构**：TCP 连接池 16 固定数组 → 动态链表；拥塞控制槽位同步动态化（突破 16 连接上限）
- **修复**：ext2 3 个越界（块/inode 分配扫描越界、inode 读写拷贝大小）；swap 3 个 PTE 编码 bug
- **验证**：206 项内核自检全 PASS

---

## v4.5.0 (2026-08-15) — 交付验证批次

- 5 套宿主回归 141 断言全绿；全树 72 个内核 `.c` 严格编译修复（7 项 P0，16 文件）
- 修复 3 项运行时缺陷（BPF 执行上限/跳转语义、用户指针边界）
- 文档同步、标记清理（`TODO/FIXME/HACK` 降至 0）

## v4.4.5 (2026-08-13) — 遗漏项补全

- P1 调度 + P2 锁/IDT/驱动 + P3 性能/死代码，共 11 项

## v4.3.6 (2026-07-30) — 安全加固 + 工程完善

- 模块签名确认为 ECDSA P-256；5 项安全/工程改进

## v4.3.5 (2026-07-29) — 实测修复

- 10 项测试暴露的 Bug 全量修复

## v4.3.4 (2026-07-29) — 架构级大功能

- SMP（AP 核参与调度 + 任务窃取）、SACK、NewReno 拥塞控制等 8 大子系统全量实现
  - **勘误（v4.6.0）**：本条当时的"AP 核参与调度 + 任务窃取"与代码事实不符
    （AP 只上线/响应中断，不执行任务，任务窃取为未接线的死代码）。v4.6.0 起
    README/LIMITATIONS/DESIGN/architecture 均已按"多核启动可用、多核任务调度未启用"
    如实描述。

## v4.3.3 (2026-07-29) — 全量修复

- 模块/网络/FS/用户态/引导，共 16 项

## v4.3.2 (2026-07-29) — 根因修复

- BSS 栈溢出（BUG-CURRENT-NULL/CR3-CACHE 根因）+ 安全/FS/网络全量修复

## v4.3.1 (2026-07-28) — 诚实文档与根因级修复

- 77 项审计全量映射，文档与代码对齐

## v4.2.6 (2026-07-26) — 重大功能版本

- 11 项长期特性集成

## v4.2.4 (2026-07-22) — 编译阻断修复与质量加固

- 编译/链接错误修复

## v4.2.3 (2026-07-22) — 全面 Bug 修复与多架构集成

- Bug 修复 + 多架构移植

## v4.2.2 (2026-07-22) — 架构优化与文档完善

- 架构优化

## v4.2.1 (2026-07-20) — 安全加固与驱动稳定性修复

- 安全加固 + 驱动稳定性

## v4.1.9 (2026-07-19) — 生产化路线图收尾

- Phase 1-3 生产化路线图收尾

## v4.1.8 (2026-07-19) — 第五轮深度审计修复

- 109 项 Bug 修复

## v4.1.6 (2026-07-18) — 编译/链接错误修复 + 运行时安全加固

- 编译链接错误全面修复

## v4.1.5 (2026-07-18) — 关键 Bug 修复 + 文档一致性修正

- 关键 Bug 修复

## v4.1.4 (2026-07-16) — 全面 Bug 修复 + 安全性加固

- 全面 Bug 修复

## v4.1.3 (2026-07-15) — 安全加固 + 稳定性提升 + 功能完善

- 安全加固 + 稳定性

## v4.1.2 (2026-07-15) — 关键缺陷修复 + 调度器公平性改进

- 关键缺陷修复

## v4.1.1 (2026-07-14) — 功能评估验证 + CI 基础设施 + 审查规范

- 功能评估 + CI 基础设施

## v4.1.0 (2026-07-13) — 第三轮全项目深度审查

- 修复 11 个遗留问题 + 75 个新发现 Bug，涵盖分页表、调度器、信号、管道、TSS/中断、存储、网络、安全、文件系统

## v4.0.9 (2026-07-13) — 发展阶段推进

- 阶段一验证 + 阶段二安全加固 + 阶段三进程模型改进

## v4.0.8 (2026-07-13) — 第二轮深度修复

- 修复 5 个部分修复 + 6 个未修复遗留问题 + 47 个新 Bug

## v4.0.7 (2026-07-13) — 全项目 Bug 修复与安全加固

- 约 100+ 源文件审查，修复 53 个 Bug

## v4.0.6 (2026-07-13) — 安全机制深度加固

- 安全机制加固

## v4.0.5 (2026-07-13) — 中断死锁修复 + 文档虚构说明清理

- 中断死锁修复

## v4.0.4 (2026-07-13) — 全面安全审计 + 合规性验证

- 安全审计

## v4.0.3 (2026-07-11) — 多架构缺陷修复 + 内核健壮性增强

- 多架构缺陷修复

## v4.0.2 (2026-07-11) — 关键缺陷修复 (P0-P3)

- P0-P3 关键缺陷修复

## v4.0.1 (2026-07-11) — 死代码集成修复 + 测试基础设施重写

- 死代码集成修复

## v4.0.0 (2026-07-11) — 重大功能更新

- 紧急 + 短期 + 中期 + 长期规划全面实现

## v3.9.4 (2026-07-09) — 四轮复审 SMAP 遗漏修复

- SMAP 遗漏修复

## v3.9.3 (2026-07-09) — 安全加固 + 性能计数器

- 安全加固 + 性能计数器

## v3.9.2 (2026-07-09) — 三轮复审修复

- 三轮复审修复

## v3.9.1 (2026-07-09) — 复审报告修复与质量提升

- 复审报告修复

## v3.8.0 (2026-07-05) — Audit Report Round 2: Accuracy & Honesty

- 审计报告准确性

## v3.7.0 (2026-07-05) — Audit Report Compliance & Path Correction

- 审计合规 + 路径修正

## v3.6.0 (2026-07-02) — Documentation Accuracy & Integrity Fix

- 文档准确性

## v3.5.0 (2026-07-02) — Comprehensive Quality Assurance & Documentation

- 质量保证 + 文档

## v3.4.0 (2026-07-02) — Comprehensive Quality Assurance & Production Hardening

- 质量保证 + 生产加固

## v3.3.0 (2026-06-27) — System Call Expansion & Security Hardening

- 系统调用扩展 + 安全加固

## v3.2.0 (2026-06-20) — Comprehensive Bug Fixes & UX Optimization

- 全面 Bug 修复 + UX 优化

## v3.0.4 (2026-06-20) — CoolPotOS-Inspired Performance & Security Optimizations

- 性能 + 安全优化

## v3.0.3 (2026-06-19) — CoolPotOS-Inspired Enhancements & Documentation

- 增强 + 文档

## v3.0.2 (2026-06-19) — Code Quality & Security Hardening

- 代码质量 + 安全加固

## v3.0.1 (2026-06-19) — Developer Contribution Guide & Community Building

- 贡献指南 + 社区建设

## v2.5.1 (2026-06-19) — Code Robustness & Error Handling Enhancement

- 健壮性 + 错误处理

## v2.5.0 (2026-06-19) — Build Cleanliness & Robustness Audit

- 构建整洁性审计

## v2.4.0 (2026-06-19) — Quality & Security Enhancement

- 质量 + 安全增强

## v2.3.0 (2026-06-19) — Open Source Ready

- 开源准备

## v2.2.0 (2026-06-19) — Self-Reliance & Visual Design

- 自研 + 视觉设计

## v2.1.0 (2026-06-19) — Quality & Stability Release

- 质量 + 稳定性

## v2.0.0 (2026-06-13) — Production Readiness

- 生产就绪

## v1.0.0 — Initial Release

- 首个版本
