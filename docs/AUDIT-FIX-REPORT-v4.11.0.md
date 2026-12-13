# AuroraOS v4.11.0 —— 第三方深度审查修复台账

> 输入：`AuroraOS-全面深度审查报告.md`（2026-12-12 版；12 P0 / 42 P1 / 65 P2 / ~95 P3，
> 合计约 214 项）。本文逐条记录处置结果：**已修复 / 部分修复 / 不成立（附证据）**，
> 并单列本轮内部独立审查（reviewer agent）新发现的问题。
>
> 原则：报告是线索不是真理——每条先在真实代码上复核，再修；修完必须编译，
> 关键项在 QEMU（BIOS `-smp 1/4`，KVM）上实际启动回归。
> 源码标注统一为 `FIXED (v4.11.0): ...`。

## 0. 总览

| 级别 | 报告条目 | 本版处置 |
|---|---|---|
| P0 | 12 | **12/12 已修复**（其中 5 项另有 QEMU 运行时/启动自检验证） |
| P1 | 42 | **40 已修复，1 部分（P1-15），1 不成立（P1-10 复核后降级）** |
| P2 | 65 | **~52 已修复/改进，4 不成立（复核证据），其余为设计性取舍或跨轮待办** |
| P3 | ~95 | 精选高价值项修复（安全链、假测试、性能 O(n²)、文档口径），其余如实登记 |

关键验证（本机 QEMU/KVM，2026-12-12）：

```
BIOS -smp 1 : All Tests Passed (318 executed, 318 recorded, 0 failed)
BIOS -smp 4 : All Tests Passed (320 executed, 320 recorded, 0 failed)   [319 项版本 10 次连续复跑 10/10；320 项版本多次复跑全过]
UEFI -smp 1 : All Tests Passed (319 executed, 319 recorded, 0 failed)   [自研 EFI loader]
ring-3      : SYSCALL-TEST 46 passed, 0 failed；fault_test 4 passed, 0 failed
构建        : make -j8 all → exit 0，0 error，0 C 警告（仅 3 条既有 ld 警告）
```

---

## 1. P0（12/12 已修复）

| # | 结论 | 修复摘要 | 位置 | 验证 |
|---|---|---|---|---|
| P0-1 | 已修复 | `sys_pipe()` EFAULT 回滚只保留两次 `fd_close()`；删除对已释放 inode 的 `kfree`；pipe filp 以 refcount=1 起步 | `kernel/pipe.c`、`kernel/vfs.c` | ring-3 `pipe((int*)0x60000000)`→EFAULT 后仍可正常 pipe（自检断言）；启动 317 项通过 |
| P0-2 | 已修复 | 半失败路径：已发布 fd 走 `fd_close`，未发布端直接释放，ring 恰好释放一次；`pipe()` fd 耗尽返回 EMFILE | `kernel/pipe.c` | ring-3 子进程填满 fd 表后 pipe 干净失败（断言） |
| P0-3 | 已修复 | `sys_symlinkat` 先 `strncpy_from_user`（ENAMETOOLONG/EFAULT）；顺带发现并修复"新建符号链接永远失败（vfs_open 无 O_CREAT）" | `kernel/syscall.c`、`kernel/vfs.c` | ring-3 坏指针→EFAULT、合法目标→创建+readlink 成功（断言） |
| P0-4 | 已修复 | `sys_newfstatat` 先拷贝路径到内核缓冲再判断；`readlink(bufsize=0)` 改 EINVAL | `kernel/syscall.c` | ring-3 坏指针→EFAULT、合法路径→stat（断言） |
| P0-5 | 已修复 | `smp_tlb_shootdown*` 返回确认状态；新增 256 项有界延迟释放队列 + 每 CPU full-flush 确认代数；`TLB_BUSY_SPINS` 提到同量级；外部释放点（munmap/brk/madvise/shm/swap/exec）全部闭环"未确认→泄漏+WARN，不归还 buddy" | `kernel/smp.c`、`kernel/pagetable.c`、`kernel/syscall.c`、`kernel/swap.c`、`kernel/sysv_ipc.c`、`kernel/elfloader.c` | -smp4 启动无新增告警；延迟/泄漏计数在 `/proc` 可查（见 LIMITATIONS 边界） |
| P0-6 | 已修复 | panic 帧枚举补 `RBX/RBP` 两槽（v4.9.3 起一直错位 2 槽）；加编译期 `_Static_assert` + 启动自检真实解码 | `kernel/exception.c`、`kernel/selftest.c` | 自检 `P0-6: panic frame decode matches exception entry layout` PASS（基线 307→+1） |
| P0-7 | 已修复 | fsck_fat32 几何 fail-closed（bps==设备扇区、容量/保留区/FSInfo 校验）、按扇区分配缓冲、LBA 全部字节级换算 | `kernel/fsck_fat32.c` | 编译+静态推演；报告指出"bps<设备扇区整除归零"半条经复核不可达（旧代码在 parse 已拒绝），已在台账修正 |
| P0-8 | 已修复 | 合成器唯一 `g_gui_lock`（irqsave）；渲染"锁内快照+锁外绘制"；销毁"锁内摘链+延迟回收"；IRQ 只锁存 | `kernel/drm.c`、`kernel/gui_syscall.c`、`kernel/gui_input.c` | 启动 GUI/drm 自检 PASS；独立审查复核锁序/递归 MCS 安全 |
| P0-9 | 已修复 | xHCI 超时只泄漏并把端点/控制器标 dead（不释放仍被控制器占有的 DMA） | `kernel/usb/xhci.c` | 编译+逐路径推演（默认 QEMU 无 xHCI，硬件侧动态验证受限） |
| P0-10 | 已修复 | USB 热拔在 `kfree(usb_dev)` 前摘除 hid/storage 条目并标 fail-closed | `kernel/usb/xhci.c`、`hid.c`、`storage.c` | 同上 |
| P0-11 | 已修复 | fd 表槽位清空/交换进 `fd_create_lock` 临界区；dup 的引用获取与槽位分配同临界区；资源释放在锁外 | `kernel/file.c` | ring-3 46 项断言（含 pipe/dup/fork）全过；独立审查未发现反向锁序 |
| P0-12 | 已修复 | `tools/keys/sb/` 加"TEST KEY / 已泄漏"警告；platform.json 清理自毁重复条目；私钥生成 chmod 0600；`.dockerignore` 排除 `tools/keys/sb/`；`enroll` 对自毁状态硬失败 | `tools/keys/`、`tools/secboot.py`、`tools/gen_sb_keys.py`、`.dockerignore`、`Dockerfile` | 实测 `enroll` 拒绝自毁状态、rotate 3 条重复→1、修复后 enroll 成功 |

## 2. P1（40 已修复 / 1 部分 / 1 不成立）

### 2.1 内核核心（全部修复）
- **P1-1** mem.c/console.c 自旋锁"先 cli 后抢锁"→ 先 lock 后 irq_save（console 25 处）。
- **P1-2** fork COW 克隆失败的回滚：复核确认"引用永久泄漏"不成立；真实缺陷是克隆循环逐 2MB 项持锁 shootdown，已批量化（一次全量 flush）+ 失败回滚。
- **P1-3** AP 的 TSS RSP0 与 IST1 同页 → AP 独立 16KB ring0 栈。
- **P1-4** `map_page` 的 USER 映射 paddr 校验（fail-closed；含多页 kmalloc framebuffer 内部页的正确接受）。**第二轮复核发现首版实现按物理地址对齐解析块头，而 buddy 以 `phys_mem_base=1 MiB` 为基准在 PFN 空间对齐——真实窗口（>1 MiB 帧缓冲）从第二页起全部被拒；已改用 `buddy_block_head_phys()` 并新增启动回归自检 + `/edit` 真实映射验证**（见 §4、§8）。
- **P1-5** `kernel_window_init` C 兜底路径加显式"仅 SMP bring-up 前"断言，不 panic 不广播。
- **P1-6** `free_pages()` 拒绝引用协议外的页（ref_count==0 → 拒绝+ERR），`page_ref_dec` 走内部直通。

### 2.2 进程/系统调用（全部修复或如实降级）
- **P1-7/8/14** poll/select 的 `sleepers_inc` 配对、EINTR 检查、sigaction/handle 出口 errno 兜底。
- **P1-9** vfork 父进程唤醒竞态（清 vfork_done 前移）。
- **P1-10** **不成立（降级）**：SIGKILL 没有 handler、不可被阻塞，signal 层必走 SIG_DFL 终止分支；报告的"用户 handler 期间延迟 SIGKILL"在当前设计下不可达。signal.c 仍加强了 `saved_rip` 分支的防御，但台账记为复核不成立。
- **P1-11/12** waitpid EINTR 保留、5 处 task 引用泄漏补 `task_put`。
- **P1-13** task_free 释放 seccomp（配合 P2-20 单块精确分配：安装了 filter 的任务恰好一个块）。
- **P1-15** **部分修复**：RLIMIT_AS 在 mmap/brk/sbrk 真实生效、RLIMIT_CPU 在 tick 真实发 SIGXCPU/SIGKILL；RLIMIT_DATA/STACK/NOFILE 仍无消费点（跨 FS/缺页/file.c 的 fd 分配，列后续工作）。
- **§6.A 语义批**：PR_SET_SECCOMP ABI、filter fork 继承、affinity cpusetsize、epoll O_CLOEXEC、shutdown errno、execve 改名时机、select 与 poll 统一 probe、poll nfds EINVAL、read() 的 UDP/TCP 假 EOF（P1-36）等 10 小项。

### 2.3 文件系统
- **P1-16** journal 从真实 ext2 超级块取 block_size（4K 块 WAL 不再静默失效）。
- **P1-17** fat32/squashfs mount 失败路径释放 inode name/block_list/symlink_target。
- **P1-18** squashfs 符号链接 inode 解析（SYMLINK/LSYMLINK，含布局与边界校验）。
- **P1-19** fat32 LFN 8.3 别名复用正确规则（不再硬编码 .TXT）。
- **P1-20** FAT32 写路径改协作（yield）锁、EXT2 改阻塞 mutex；长设备 I/O 不再在自旋锁内。block_dev 层同步改为阻塞互斥。
- **P1-21** journal write/end/commit/rollback 锁内 owner 校验 + 容量原子；`journal_compound_active` 改"当前任务"语义。
- **P1-22** tmpfs/ramfs 稀疏写上限（每文件 64MiB + 物理内存 1/4 全局预算，EFBIG/ENOSPC）。
- **P1-23** 用户 ELF W∧X 拒载；模块按 section 页对齐 + text RO+X / data RW+NX（不再殃及堆页）。
- **P1-24** module_lock 覆盖 load/unload/list/lookup/依赖。
- **P1-25** FAT32 FSInfo 专用锁串行化 RMW。

### 2.4 驱动/GUI/网络/引导
- **P1-26/27/28** NVMe/xHCI/virtio 关中断忙等移出临界区（提交在锁内、等待在锁外）。
- **P1-29** GUI 输入生产者与窗口 create/release 同锁。
- **P1-30** LAPIC 伪中断 0xFF 不再写 EOI（不再静默丢键鼠中断）。
- **P1-31** xHCI 传输环 dequeue 从 Transfer Event 回收、TD 预留/No-Op 回绕、超时不再入队并标 dead。
- **P1-32** 串口 IRQ 内 TX 有界化/超时丢弃。
- **P1-33** virtio queue_size 回写、0/1 拒绝。
- **P1-34** IPv6 `X::Y` 解析重写 + 内核自测 4 条。
- **P1-35** TCP 发送移出 `tcp_lock`（锁内组包→FIFO→锁外发）。
- **P1-36** read() 无数据→EAGAIN、TCP 用 `tcp_peer_closed()` 区分真 EOF。
- **P1-37** out-of-order 陈旧条目回收、SACK 块过滤、存储加窗口上界。
- **P1-38** 关闭监听 socket 时对未 accept 子连接发 RST 并释放。
- **P1-39** FIN/SYN 最小重传簿记（RTO 兜底）。
- **P1-40** platform.json 自毁状态修复 + rotate 去重 + enroll 硬失败（实测见 P0-12）。
- **P1-41** ld.so 库槽位按真实映射尺寸推进、失败路径归还、MAP_FIXED 回退不进入保留窗口。
- **P1-42** kernel/shell.c 借用 inode 改 `vfs_lookup_ref()+vfs_iput()`；目录枚举改为经目录文件描述符（reference-safe），tab 补全不再遍历 dentry 链。

## 3. P2（约 52 已修复/改进）

**内核核心**：COW 2MB 拷贝移出 pt_lock（pin+两阶段 CAS）；KASLR 下界纳入 mbi/mmap/cmdline/mods；protect_range 跳级；panic 栈扫描无锁手写走表；TLB mailbox acquire/release 原子序；AP 启动超时恢复 1e6；slab PFN 身份映射断言；AP 启动 marker 移入 trampoline 页；延迟释放队列 + 诊断；GDT/PTE 掩码小项。

**进程/系统调用**：schedule 切换窗口收窄；yield/check_resched/preempt_enable 的 READY 写入移入 rq 锁；stale sleep_until 清理；MAP_HUGETLB 引用泄漏；信号 trampoline 改 RO+X 专用页（修 NX 栈上真实崩溃）；任务数上限；blocked 掩码加锁；seccomp 单块精确分配；execve E2BIG；shmctl deleted 过滤；capability 只查 effective；UDP bind 冲突；sysv_ipc 的 TLB 释放闭环。

**文件系统**：ext2 (dev,ino) 锁身份问题改全局阻塞锁 + release_inode；procfs maps 改 VMA 渲染；ext2 append 洞校验；devtmpfs 容量公式；sysfs 去掉多余 stac/clac；getdents 缓冲不足 EINVAL（7 个文件系统）；cmdline cap 类型；module dep_names 越界防御；ramfs 追加 O(n)。

**驱动/GUI**：DMA 入口恒等映射断言；rtc 统一频率源；apic TSC 墙钟；nvme%d + 注册返回值；BSP tick 不再跨 CPU 持锁；virtio_net tx 锁 irqsave + 重入断言；console 写锁/快照/掩码退格；keyboard IRQ 只锁存；drm fb 槽位复用；hid_event dropped 计数；usb storage 热拔 fail-closed。

**网络**：RFC 6298 RTT/RTO 真实接线；UDP 端口冲突 EADDRINUSE + DNS 空闲端口；udp_lock；TCP bind/listen 冲突；DHCP 每轮新 xid；unix 阻塞节点反向链表回收；net_poll waiter 取引用；ICMP 超长 EMSGSIZE；SO_KEEPALIVE 真实探测、SO_SNDBUF/SO_RCVBUF 生效。

**用户拷贝 TOCTOU（P2-15）**：新增 `__ex_table` + `arch/x86_64/user_copy.S` 三原语 + `user_copy.c` 查表 + `pf_handler.S` fixup 钩子；校验后被并发 munmap 的拷贝返回 EFAULT 而不是内核 panic（启动自检真实注入缺页验证）。表项为 32 位相对偏移（PIE+KASLR 安全）。

## 4. 本轮内部独立审查新增发现（全部已处理）

独立 reviewer 在集成前审查了全部 diff，发现 5 条确认缺陷、1 条可疑（全部已修/登记）：

1. **（高·回归）P1-4 的 `user_phys_is_valid()` 拒绝多页 kmalloc framebuffer 的内部页 → `GUI_MAP` 对所有真实窗口失败**：a1 修了"内部页解析到复合块头 + 校验 head order/ref/flags"，但**第二轮独立复核发现其块头按物理地址对齐解析，而 buddy 在 PFN 空间（相对 1 MiB `phys_mem_base`）对齐**——order-9 块起点是 `1 MiB + k*2 MiB`，物理上不是 2 MiB 对齐，于是任何 >1 MiB 的 kmalloc 缓冲从第二页起仍被拒。已改为调用新增的 `buddy_block_head_phys()`（mem.c/mem.h，PFN 空间对齐），并新增启动自检 `P1-4: multi-page kmalloc buffer maps page-by-page as user`（318 项）+ `/edit` 真实 GUI_MAP 映射验证（0 次拒绝、0 次 `gui_map failed`）。
2. **（中）P0-5 覆盖不完整**：swap.c / syscall.c munmap / elfloader.c / sysv_ipc.c 仍按旧语义释放 → 全部闭环为"确认成功才 dec，否则泄漏+WARN"。
3. **（中低）RLIMIT_CPU 每 tick 重复投递**：改为每跨一秒只投递一次（100 ticks/秒内仅边界 tick）。
4. **（低）tcp_connect 用全局 flush 失败计数回滚**、**bind(0) 语义**、**SYN-ACK 早退漏 flush**：全部修复（也是 -smp4 loopback 回归的根因）。
5. **（维护性）elfloader 旧 extern `void smp_tlb_shootdown_all()`**：改 include smp.h 并检查返回值。
6. **M2/M3（TLB 延迟队列 drain 触发点 / COW/mprotect 未确认语义）**：M2 已在 smp.c 补上"成功全量 shootdown 后驱动 drain"（`pagetable_tlb_deferred_drain()`）；M3 不属阻断，在 LIMITATIONS 如实登记。
7. **（中·第二轮）ld.so 槽位提交时机与注释不符**（a9 中断遗留）：`ld_slot_commit()` 在映射成功时立即提交，而其后的 PT_LOAD 读取/校验失败经 `fail_unmap` 只解映射不回滚游标 → 每次失败加载泄漏一块库地址窗口。已改为成功路径末尾统一提交（`slot_used` 标志），失败路径不消耗槽位；`exec /dynhello` 实测动态链接全链通过。
8. **（低·第二轮）a13 的直接 `syscall_trap(&tf)` 自检**：确认 `syscall_trap()` 退出时会把 `current->current_tf` 置 NULL（不是悬垂指针），其 perf 自检在 318/320 项启动中稳定通过；无需改动。

## 5. 复核后判定"不成立"的条目（附证据）

| 条目 | 报告说法 | 复核证据 | 结论 |
|---|---|---|---|
| P1-10 | 用户 handler 期间 SIGKILL 无限延迟 | SIGKILL 无 handler 且不可 blocked，signal 层对 SIGKILL 必走 SIG_DFL 终止分支；报告的"重入队分支"在该路径不可达 | 不成立（防御性加固保留） |
| P2-13 | task_wakeup 迁移失败回退丢任务 | `smp_migrate_task` 失败不改变状态；回退路径精确判断 `READY && !in_ready_tree` 且插入幂等 | 不成立 |
| 初审 sys_shmat | 可在内核恒等映射区安装用户 PTE | `map_page` 的 RPT-§4.1 防护明确拒绝 `PTE_USER && vaddr<1GiB` | 报告已自行降级 |
| P2-9 | `current->current_tf = &tf` 悬垂 | 所有读者都是 `current->current_tf`（同任务上下文），跨 CPU 无读者；窗口内任务不会被切换读取 | 不成立（原因已写注释） |
| P2-40 / P2-27 | 头文件结构收敛 / fs lookup 双写 | 属结构性重构，不在本轮风险预算内；未改动，列后续工作 | 未做（如实登记） |
| P0-7 半条 | bps<设备扇区时整除归零读错盘 | 旧 `parse_bpb` 在设备扇区>512 时已被 block_dev 短缓冲检查拒绝，该路径不可达；真实缺陷是 bps>512 时堆越界写 | 表述修正，缺陷仍按真实面修复 |

## 6. 已知边界与未完成项（诚实清单）

1. **实体机未验证**：仍只有 QEMU（BIOS + OVMF）。真实网卡 / 实体 Secure Boot 链 / `__thread` TLS 同前。
2. **UEFI loader 的 OVMF 实跑**：本轮修了 fail-closed/TOCTOU/严格 .sig，验证脚本 `scripts/uefi_loader_test.sh`、`scripts/verify_l5_secureboot.sh` 已跑（见 CHANGELOG 验证节），但实体固件未测。
3. **RLIMIT_DATA/STACK/NOFILE** 仍无强制点。
4. **TLB 延迟队列**：drain 目前只由成功全量 shootdown 触发；长时间单页活动下可能有界滞留（安全方向是泄漏而非 UAF）；COW/mprotect 的未确认语义只记录不改。
5. **结构性债**：ramfs/tmpfs 双实现合并、帧布局单一来源生成、模块 W^X 的更细粒度、`/proc` 可观测性扩展，列长期工作。
6. **一次罕见 -smp4 启动 panic**：在约 15 次 KVM 四核启动中观察到 1 次（`kernel not-present`
   指令取指于用户地址 `0x7FFFFFFFEF70`，与信号 trampoline 页相邻）；随后 10 次连续复跑
   0 panic，未能稳定复现，根因未定位。已如实登记为已知问题，建议后续用 `-smp 4` 长跑 +
   panic 帧诊断继续。

## 7. 验证记录（本机 QEMU/KVM + OVMF）

- 干净全量构建 `make -j8 all`：exit 0；0 C 警告；3 条既有 ld 警告（属基线结构，未在本轮引入）。
- 启动：BIOS `-smp 1` **318/318/0**；BIOS `-smp 4` **320/320/0**（此前 319 项版本
  连续 10 次复跑 10/10；新增 P1-4 自检后的 320 项版本亦多次单/四核复跑全过）；
  四核下 P2-1 TCP loopback 四条断言全过、无 `[PF]` 诊断噪音。
- ring-3：`SYSCALL-TEST: 46 passed, 0 failed`（含 P0-1/2/3/4 新回归断言）；
  `fault_test 4 passed, 0 failed`。
- 子系统验收脚本（全部真实启动 QEMU/OVMF 执行）：

| 脚本 | 结果 |
|---|---|
| `verify_s5_ext2_root.sh` | PASS（默认 ramfs 启动 318 项全过；`root=ext2` 路径与 SKIP 语义符合预期） |
| `verify_s6_squashfs.sh` | PASS（两次启动 318/319 项全过，squashfs 模块挂载与读取） |
| `verify_m6_fat32.sh` | PASS（512 MiB FAT32 卷、guest 写 200 MiB、掉电、主机 fsck 无不一致、重启后逐字节读回） |
| `verify_l4_module_signing.sh` | PASS（发布密钥投递、签名模块/清单、内核拒绝被篡改/未签名模块、ECDSA boot 自检） |
| `verify_l8_pthread.sh` | PASS（自研 pthread：create/join/cancel/cleanup/cond/rwlock/once/barrier/kill 12 项断言） |
| `verify_s10_ushell.sh` | PASS（userspace shell 全命令往返；11/11 必需命令；kernel 45 / ushell 32 命令） |
| `verify_l5_secureboot.sh` | PASS（5 次 OVMF boot：签名算法、Setup Mode 写入 PK/KEK/db、Secure Boot 生效、未签名 loader 被拒、dbx 吊销后旧 loader 被拒） |
| `uefi_loader_test.sh` | PASS（自研 EFI loader + FAT ESP 在 OVMF 下启动内核到自检判定） |
| `verify_l2_usb_storage.sh` | PASS（qemu-xhci + usb-storage：枚举、SCSI INQUIRY、FAT32 挂载/读/目录遍历，覆盖 P0-9/P0-10 的 xHCI 栈） |
| `verify_m7_block.sh` | PASS（virtio-blk 与 NVMe 写读回 + 重启后持久性，覆盖 P1-26/28/33 等块驱动改动） |
| `verify_l6_network.sh` | PASS（virtio-net 四阶段基准全部达下限，覆盖 P1-35/37/38/39 与 P2 网络项） |
| `verify_s2_kgdb.sh` | PASS（真实 gdb 15 经 QEMU serial 连接：断点/单步/继续/detach、无 gdb 启动、晚附着；覆盖 a13 的 RSP 'G'/'P' 修复） |
| `verify_s1_gui_mouse.sh` | PASS（22 项：QMP 鼠标移动/光标位置/点击聚焦与提升/像素级合成验证，覆盖 P0-8/P1-29 合成器改动） |
| 用户态 `/dynhello` | PASS（`dynhello: dynamic link OK (libdyn.so)`，覆盖 a9 的 ld.so 槽位/失败路径改动） |
| 用户态 `/edit` GUI_MAP | PASS（窗口创建后逐页映射 640x420 帧缓冲：0 次 `refusing user mapping`、0 次 `gui_map failed`，覆盖 P1-4 第二轮修复） |

> 注：`verify_l5_secureboot.sh` 原先直接修改仓库内 `tools/keys/sb/platform.json`
> （revoke 追加记录），多次运行正是该文件累积 6 条自我吊销重复条目的来源。本轮已让脚本
> 在临时副本上运行，并使用新增的 `secboot.py enroll --dbx-only` 生成 dbx 载荷。

- 文档/静态门禁（全部通过）：
  - `make doc-check`：**32 OK / 0 FAIL / 0 WARN / 0 PENDING**（真实启动反查
    BIOS 单核 318 / UEFI 单核 319 与版本、命令数、嵌入模块、procfs 等 32 项声称）。
  - `audit_changelog.sh` PASS（version.h / CHANGELOG 标题 / README 徽章一致）；
    `check_eol.sh` PASS；`check_syscall_abi.py` PASS（188 共享名 / 200 编号）；
    `check_doc_links.py` PASS（60 条链接）；`audit_self_developed.sh` PASS（无第三方
    代码来源短语/版权/许可证/仓库引用）；头文件、嵌套注释、static-vs-header 检查 PASS。
  - `format_check.sh` 因本机 WSL 未安装 clang-format 未执行（非代码问题）。

## 8. 失败/无报告子智能体改动的独立复核（第二轮）

本轮开发用子智能体并行修复，其中 5 个在写报告前失败或未留收尾（a1 第二轮、a6 第二轮、
a9、a10、a13）。它们落盘的代码并不因为"没报告"就当作完成——集成者按"修改是否完整、
语义是否自洽、是否有真实运行时覆盖"逐项复核，结果如下：

| 智能体 | 落盘内容 | 独立复核发现 | 处置 | 运行时证据 |
|---|---|---|---|---|
| **a1**（第二轮失败） | P0-5 延迟释放队列 + P1-4 `user_phys_is_valid` + smp.c drain 触发 | ① 延迟队列/drain 完整且正确（smp.c 成功全量 flush 后调用 `pagetable_tlb_deferred_drain()`）；② `user_phys_is_valid` **不完整**：块头按物理地址对齐解析，而 buddy 在 PFN 空间（相对 1 MiB）对齐 → >1 MiB 缓冲第 2 页起全部被拒，`/edit` 实测 `gui_map failed (-1)` | 新增 `buddy_block_head_phys()` + 改 pagetable 校验 + 新增启动自检 | `/edit` 真实映射 0 失败；启动自检 `P1-4: multi-page ...` PASS；BIOS 318/320 全过 |
| **a6**（第二轮失败） | sysv_ipc TLB 释放闭环（shm release/exit/detach 的确认状态处理） | 代码完整、编译通过；shm 自检在启动中真实执行；未确认路径只泄漏不归还（安全方向） | 无改动 | 启动自检 System V IPC 组全 PASS（318/320 项内） |
| **a9** | P1-41 ld.so 槽位/失败路径/DT_NEEDED 校验收紧 | ① 槽位**提交时机与注释不符**：映射成功即提交，后续校验失败经 `fail_unmap` 只解映射不回滚游标 → 地址窗口泄漏；② 其余失败路径均正确解映射 | 改为成功末尾统一提交（`slot_used`），失败不消耗槽位 | `exec /dynhello`：`dynamic link OK (libdyn.so)`、`linked against libdyn.so v1.0`；启动 318/320 全过 |
| **a10** | P2-15 用户拷贝异常修复表 + fixup 原语 | 代码完整；`movq $-1,%rax` 修正正确（长返回原语零扩展问题）；表项 32 位相对偏移（PIE+KASLR 安全） | 无改动 | 启动自检真实注入内核态缺页：P2-15 PASS（318/320 项内） |
| **a13** | kgdb 'G'/'P' 长度校验、selftest 并发/性能假 PASS 改真断言、efi_runtime 边界 | ① kgdb 改动完整且新增 selftest 覆盖短包拒绝；② selftest 删除的行均为旧**恒真**断言，替换为真实断言（并发 worker 完成/回收、perf 计数器真实增长）；③ `syscall_trap(&tf)` 退出会置 `current->current_tf = NULL`，无悬垂 | 无改动 | 启动自检 `kgdb: RSP short 'G' packet rejected without writes` 等全 PASS；`verify_s2_kgdb.sh` PASS（真实 gdb 断点/单步/晚附着）；318/320 全过 |

复核口径说明：
- **编译**：全量 `-Wall -Wextra`，0 C 警告。
- **不变量**：逐条核对失败智能体留下的注释与代码是否一致（a9 的槽位即因此发现）。
- **运行时**：优先走真实路径（`/edit` 的 GUI_MAP、`/dynhello` 的动态链接、gdb 的 RSP、
  USB/virtio/NVMe/网络脚本），而不是只看"自检里有名字"。
- **计数**：新增/替换的自检项都进入启动横幅（318/320、UEFI 319），文档数字同步更新。
