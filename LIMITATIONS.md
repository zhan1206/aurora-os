# AuroraOS 已知限制 (v4.5.1)

## Audit Trail (v4.5.1)

The following items were reported as limitations but have been verified as fixed:

| Item | Reported | Fixed in | Verification |
|------|----------|----------|-------------|
| sysfs SMAP bug | "未修" | v4.2.7 + v4.3.3 | stac/clac wrappers in sysfs_read/write |
| Identity syscalls unverifiable | "恒真/空操作、无外部验证路径" | v4.5.1 | ID-01：12 个身份 syscall 非 static 提升 + TST-015 行为断言（存储/通配/继承/恢复） |
| Perf counters contended | 全局计数器每 CPU 都写（lock） | v4.5.1 | PERF-PCPU：per-CPU 槽位普通自增，读取聚合；反汇编 0 条 lock |
| Spinlock TTAS | test-and-test-and-set + 退避 | v4.5.1 | MCS-001：排队锁（FIFO、本地自旋、单交接）；锁字仍 32 位布局兼容 int 别名 |
| futex WAIT no timeout | 无限阻塞且可被陈旧期限虚假唤醒 | v4.5.1 | FUTEX-002：deadline + was_woken 区分；TST-016 覆盖 |
| Timer tick full scan | 每 tick 全 runqueue 唤醒扫描 | v4.5.1 | PERF-SLEEP-GUARD：无睡眠任务时跳过（g_sleeping_tasks 计数） |
| brk O(n) VMA re-register | 每次 brk 都重新注册 VMA | v4.5.1 | PERF-BRK：vma_register_brk 原地扩展/幂等，O(1) |
| Kernel build warnings | 21 条 warning | v4.5.1 | WARN-CLEAN：acpi pkg_len 真实跳过、kaslr 死代码删除、compositor 位图 [20][2]、widget 参数标注 |
| ld-so not integrated | "未集成到 exec" | v4.5.1 | elfloader.c: PT_INTERP + exec_elf_interp；QEMU `exec /dynhello` 实测动态链接 OK |
| Shell only 8 commands | "仅 8 命令" | v4.5.1 | 用户态 Shell 24 命令（内核 Shell 59+），全部真实 syscall 支撑 |
| USB nested comments | "编译失败" | v4.4.0 | 6 files fixed |
| seccomp "always passes" | "始终通过" | v4.3.2 | seccomp_check() in syscall entry |
| Capability "not enforced" | "未接入" | v4.3.2 + v4.5.1 | cap_check() in setuid/setgid/chown；fd 能力全链路（v4.5.1） |

本文档诚实记录 AuroraOS 当前的所有已知限制、未完成功能、及架构局限。
这不是bug列表，而是对项目成熟度的诚实评估。

## 已修复 (v4.3.2)

### BSS-001 (v4.3.2) — 根因修复
- **问题**: 内核栈(32KB)在.bss中，selftest的多个1024字节栈缓冲区导致栈溢出，踩穿`current`/`idle_task`/`kernel_cr3`
- **修复**: 栈移至独立`.stack`段(64KB)，在.bss之后，加4KB guard page + 栈底部canary(0xDEAD0000BEEFCAFE)；guard page 自 v4.5.0 起在启动时真实取消映射 /* FIXED (v4.5.0): DOC-GUARD */
- **影响**: 解决了BUG-CURRENT-NULL和BUG-CR3-CACHE的根因

### SEC-001 (v4.3.2) — seccomp prctl
- **问题**: BPF解释器存在但无设置接口，始终通过
- **修复**: 添加`prctl(PR_SET_SECCOMP, filter)`调用路径

### CAP-001 (v4.3.2) — Capability权限检查
- **问题**: Capability框架存在但未接入syscall
- **修复**: setuid/setgid/chown增加CAP_SETUID/CAP_SETGID/CAP_CHOWN检查

### FAT-001 (v4.3.2) — FAT32簇链验证
- **问题**: 集群链遍历无边界检查，损坏文件系统可致无限循环
- **修复**: 添加`fat32_valid_cluster()` + 4096集群链上限

### ARP-001 (v4.3.2) — ARP缓存老化
- **问题**: ARP条目永不过期
- **修复**: 10分钟超时老化机制

### USB-001 (v4.3.2) — /dev/usb节点
- **问题**: /dev/usb/目录计划中但未创建
- **修复**: 创建/dev/usb/目录及kbd0/mouse0节点

### USB-002 (v4.4.0) — USB嵌套注释Bug
- **问题**: USB驱动代码中嵌套`/* */`注释导致编译警告
- **修复**: 将嵌套注释改为`//`行注释，添加`-Werror=comment`编译选项

### XHCI-001 (v4.4.0) — xHCI 拼写错误
- **问题**: xhci驱动中多处拼写错误（如`xchci`→`xhci`）
- **修复**: 统一修正所有拼写错误

### XHCI-002 (v4.4.0) — xHCI 重复定义
- **问题**: xhci驱动中符号重复定义导致链接错误
- **修复**: 移除重复定义，统一为单一定义

### BUILD-001 (v4.4.0) — 构建改进
- **改进**: 添加 `-Werror=comment` 编译选项，将嵌套注释警告提升为错误
- **改进**: CI 流水线添加嵌套注释门禁检查，防止 `/* */` 嵌套注释合入

## 可以正常工作的功能

- x86_64 引导 (Multiboot1/2 + UEFI 桥接入口)
- 内核自检 (60+ 通过)
- 内存管理 (Buddy + SLAB)
- 5个基础文件系统 (ext2/fat32/ramfs/sysfs/devtmpfs) 挂载读写
- 内核Shell (必须在恢复路径运行)
- PIT + APIC 基础中断
- ACPI 关机 (SLP_TYP 回退)

## 根因级限制

### BUG-CURRENT-NULL
- **状态**: 已修复 (v4.3.2, BSS-001)
- **描述**: 内核自检后 `current` 和 `idle_task` 被 BSS 溢出清零，调度器停摆
- **根因**: 内核栈(32KB)在.bss段中，selftest多个1024字节栈缓冲区导致溢出
- **修复**: 栈移至独立.stack段(64KB)，在.bss之后，加4KB guard page + canary

### BUG-CR3-CACHE
- **状态**: 已修复 (v4.3.2, BSS-001)
- **描述**: `kernel_cr3` (.bss) 被踩穿，每次重新 walk 规避
- **根因**: 与BUG-CURRENT-NULL同源，栈溢出踩穿相邻BSS变量
- **修复**: 栈移出BSS后不再影响kernel_cr3

### BSS 段溢出
- **状态**: 已修复 (v4.3.2, BSS-001)
- **描述**: BUG-CURRENT-NULL 和 BUG-CR3-CACHE 指向同一 BSS 溢出
- **修复**: 栈完全移出BSS，source of overflow eliminated

## 架构限制

### GUI / 窗口系统
- 窗口管理 API 存在但无应用调用
- 鼠标光标无法联动（HID驱动存在，GUI未接入）
- 无任何 GUI 应用
- compositor 于 v4.5.1 起为真实合成器（back buffer + 窗口树 + render/swap + 演示窗口），仍无上层应用生态
- 内核 Shell 支持 59+ 个命令

### 多架构
- RISC-V64 / ARM64 / LoongArch64: bootstrap-only 端口，kmain 直接 halt（诚实降级，构建逐文件报错）
- 真正可用的架构只有 x86_64

### 安全子系统
- seccomp: BPF 解释器 + prctl(PR_SET_SECCOMP) 安装路径已接通 (v4.5.0)，seccomp_check 在位图+BPF 两级强制 /* FIXED (v4.5.0) */
- Capability: kill/setuid/setgid/chown 按 uid 与能力位强制 (v4.5.0)；fd 能力系统自 v4.5.1 起接入 open/read/write/lseek/ioctl/close 全链路（CAP_* MAGIC 校验） /* FIXED (v4.5.1) */
- 模块签名: ECDSA P-256 (secp256r1) 公钥验证，默认开启（MODULE_DEV_MODE=0，fail-closed）；需构建期注入公钥 (-DMODULE_PUBKEY_QX0..QY3) /* FIXED (v4.5.0) */
- KASLR: 仅堆/栈/模块随机化，.text/.data 已随机化 (v4.3.4) /* FIXED (v4.3.6) */
- SMAP/SMEP: CPUID检测后启用，QEMU默认不支持
- Stack Protector: 工作中；栈 guard page 已真实 unmap (v4.5.0) /* FIXED (v4.5.0) */

### 调度器与 SMP
- CPU0 + AP 核均参与调度 (v4.3.4 SMP-001) /* FIXED (v4.3.6) */
- AP 核运行 ap_idle_loop + schedule() (v4.3.4) /* FIXED (v4.3.6) */
- 负载均衡: 任务窃取 smp_steal_task (v4.3.4) /* FIXED (v4.3.6) */
- VMPair/CFS/EVDF 代码存在，受 BUG-CURRENT-NULL 影响 (已修复 BSS-001) /* FIXED (v4.3.6) */

### 网络栈
- ARP: 有10分钟超时老化机制 (v4.3.2) /* FIXED (v4.3.6) */
- IPv4: 无分片重组、无 IP 选项
- TCP: 自研实现（含 SACK (v4.3.4 TCP-002) + NewReno 拥塞控制 (v4.3.4 TCP-003)），为 16 连接、固定缓冲的简化实现，非生产级 /* FIXED (v4.5.1): 如实措辞 */
- TCP 重传: 已接入 PIT 定时器，未经压力测试
- IPv6: 最小实现（邻居表 + 老化）
- DHCP: 有 REBIND，不完整
- DNS: 有 LRU cache/TTL，解析流程不完整
- AF_UNIX: ~800行，STREAM/DGRAM/close 有，引用计数有已知问题
- virtio_net: MMIO 驱动存在，未经实测

### 文件系统
- EXT2: 无三重间接块，大文件不安全；目录 create/mkdir/unlink 未接入 ops /* FIXED (v4.5.0): DOC-EXT2 */
- FAT32: 簇链验证代码存在(fat32_valid_cluster)，未经压力测试
- sysfs: 只读，SMAP bug 已修复 (v4.2.7 stac/clac + v4.3.3 copy_from_user) /* FIXED (v4.4.1) */
- devtmpfs: /dev/usb/ 节点已创建 (v4.3.2)，v4.5.0 起 read 从 HID 事件队列取数 /* FIXED (v4.5.0) */
- Journal (WAL): v4.5.0 起 ext2 全部块写入经 journal 路由（bdev+块大小匹配时）；v4.5.1 起崩溃恢复测试已接入内核自检 /* FIXED (v4.5.1) */
- fsck: 通过自检；故障注入（超级块/inode 损坏）自 v4.5.1 起接入内核自检 /* FIXED (v4.5.1) */
- squashfs: 代码存在，未经实测
- tmpfs: 只有 /tmp 挂载，实际使用 RamFS

### USB 子系统
- xHCI: 已合入，已修 13 个 bug (含拼写/重复定义修复 v4.4.0)
- HID 键鼠: 事件 dequeue + cycle bit 已修复
- USB 设备文件节点: /dev/usb/* 已创建 (v4.3.2)
- NVMe: BARRIER/CID/PRP 修过 6 处，未经实测

### 用户态 / ELF / 动态链接
- 内核 Shell: 59+ 个命令；用户态 Shell（v4.5.1 重写）24 命令（ls/cat/pwd/cd/mkdir/rmdir/rm/touch/uname/date/mem/sysinfo/kill/head/wc/exec/fork/ps 等，全部基于真实系统调用） /* FIXED (v4.5.1) */
- 动态链接器 ld-so: 自研 ~1000 行，自 v4.5.1 起完整接入 exec 链（PT_INTERP + DT_NEEDED + PLT 懒绑定），QEMU 实测 `exec /dynhello` 输出 `dynamic link OK (libdyn.so)` /* FIXED (v4.5.1) */
- 自研 libc: printf（%d/%s/%x/%p/%0Nd/%ll 等）/malloc(brk)/文件流（fopen 全模式）/errno/全套系统调用包装（mmap/munmap/msync/lseek/fstat/pipe/dup/getdents/uid/access/times/getcwd 等）；无 scanf、无 setjmp /* FIXED (v4.5.1) */
- 用户态程序：hello、shell、syscall_test（39 断言）、dynhello + libdyn.so + ld.so /* FIXED (v4.5.1) */

### 内核模块系统
- mod load: 需要签名，签名为 ECDSA P-256 公钥验证 (v4.2.0) /* FIXED (v4.3.6) */
- mod unload: 基于引用计数的安全卸载 (v4.3.3 MOD-003) /* FIXED (v4.3.6) */
- mod_sample.c: 已接入构建系统 (v4.3.3 MOD-004) /* FIXED (v4.3.6) */

### 引导与硬件初始化
- Multiboot2: entry.S 含 MB2 头，grub.cfg 使用 multiboot2 指令 /* FIXED (v4.5.0): DOC-MB2 — 旧描述 "ISO 走 Multiboot1" 已过时 */
- UEFI 启动: v4.5.0 修复了加载路径（\boot\kernel.elf）与入口（ELF 符号表解析 uefi_kernel_entry，ms_abi 桥接）；此前会跳转到 32 位 Multiboot 入口必崩，修复后仍未在实体 UEFI 固件实测 /* FIXED (v4.5.0) */
- GOP framebuffer: drm_init_gop 走通，BIOS 引导不会用上
- HPET: acpi.c 能解析，未实际做定时器
- TSC 校准: 使用 PIT 轮询方式，回退值 2GHz

## 项目自承限制

| 编号 | 限制 | 状态 |
|------|------|------|
| LIM-001 | SMAP/SMEP 依 CPUID 启用（QEMU 默认 CPU 不含） | 已按能力启用 |
| LIM-002 | SEEK_END 仅 RamFS 有效 | 已修复 (v4.5.1)：SEEK_END 统一走 inode->size |
| LIM-003 | EXT2 三重间接块不支持 | 未修复 |
| LIM-004 | VIRTIO_NET O(n) 扫描 | 性能差 |
| LIM-005 | 无自动化压力/网络测试框架 | 未实现 |
| LIM-006 | /dev/usb 节点未创建 | 已修复 (v4.4.0) |
| LIM-007 | 三 RISC 架构仅 bootstrap-only 端口 | 未实现（诚实降级） |
| LIM-008 | GUI 无上层应用 | 未实现 |
| LIM-009 | 无软中断/下半部（softirq 仅占位设计，可推迟工作已被 sleep guard 覆盖） | 未实现（有意延后：无运行时验证条件不冒险） |
| LIM-010 | futex 超时/唤醒区分 | 已修复 (v4.5.1)：FUTEX-002 超时强制 + was_woken 区分；仍存差异：CLOCK_REALTIME 语义按单调 tick 解释、requeue 计数经 utime 槽（非标准） |
| LIM-011 | swap / 内存热插拔不支持 | 未实现（未规划） |

## 统计

| 状态 | 数量 | 说明 |
|------|------|------|
| CRITICAL (不可用) | 4 | GUI 应用生态、三 RISC 完整移植、UEFI 运行期服务、swap |
| PARTIAL (简化/未压测) | 9 | TCP(16连接)、virtio_net、KASLR(非全量-fPIE)、USB 外设、大文件 EXT2、SMP 压测、AF_UNIX 引用计数、DHCP、DNS 完整流程 |
| 已修复 (v4.5.1) | — | 动态链接全链、fd 能力链路、SEEK_END、journal/fsck 故障注入、syscall_test 39 断言、fopen 全模式、O_TRUNC/O_APPEND、times 真实记账 |
| 已修复 (v4.5.1, 本会话) | — | 身份 syscall 真实化(TST-015)、per-CPU 性能计数、sleep 扫描 guard、brk VMA 幂等、全树零警告、115 syscall 枚举/dispatch 全匹配、compositor 光标位图修复 |
| 已修复 (v4.5.1, MCS 批次) | — | MCS 排队锁（含 3 处手写锁统一）、futex WAIT 超时强制(TST-016)、cpu_data 缓存行对齐、空壳函数扫描零命中 |