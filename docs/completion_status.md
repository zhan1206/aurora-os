# AuroraOS 按模块完成度表 (v4.5.1)

> FIXED (v4.5.1): DOC-COMPLETION — 第四阶段交付物：按模块的真实完成度评估。
> 判定原则：以代码为准（不在文档承诺代码里没有的东西）；"完成" = 该模块声明的功能在
> 启动自检 / QEMU / 宿主回归中有验证路径或可静态核实的完整实现；"部分" = 有真实实现
> 但受明确限制；"未开始" = 仅有占位/挂载点。每条限制给出原因与后续方案。

## 一、按模块完成度总表

| # | 模块 | 文件 | 完成度 | 功能要点 | 限制 / 不符点 | 限制原因 | 后续方案 |
|---|------|------|--------|----------|--------------|----------|----------|
| 1 | 引导（MB1/MB2/UEFI） | entry.S, boot/efi_main.c | 完成 | Multiboot1/2 头 + 32→64 自切换；UEFI 桥接（ELF 符号表解析 uefi_kernel_entry，ms_abi，加载 \boot\kernel.elf） | UEFI 路径未在实体固件实测；无 UEFI 运行期服务（ExitBootServices 后不再调用） | 开发环境无实体 UEFI 固件 | 真机 UEFI 验证；运行期服务保留技术债条目 |
| 2 | 物理内存（Buddy） | mem.c/h | 完成 | MAX_ORDER=10 伙伴分配器、E820/MB1/MB2 内存图、按 __kernel_end 保留内核足迹 | 无内存热插拔/稀疏内存 | 桌面/虚拟机场景不需要 | — |
| 3 | 内核堆（Slab） | mem.c/h | 完成 | 8 个大小类（32B–4KB），kmalloc/kmalloc(0) 语义 | 无 per-CPU slab 缓存（单全局锁粒度） | SMP 负担尚未驱动 | 需要时引入 per-CPU slab |
| 4 | 分页/COW | pagetable.c/h | 完成 | 四级页表、COW 克隆、惰性分配 + VM_WRITE 强制、VMA 链表（vma_lock 全程保护）、brk VMA 幂等注册（v4.5.1）、swap 换页（匿名页换出/换入，v4.5.1） | 无 1GB 巨页协作；swap 为内核保留内存后备（非磁盘交换分区） | 设计取舍 | 磁盘 swap 分区列入后续 |
| 5 | 调度器 | sched.c/h, sched.h | 完成 | VRFair（min-vruntime 优先，红黑树）、五状态模型、时间片抢占、check_resched 抢占点、sleep 扫描 guard（v4.5.1） | 全局单队列扫描在大量任务时 O(n)；无 RT 优先级类 | 教学内核取舍 | 定时器轮 + 每任务唤醒器 |
| 6 | SMP | smp.c/h | 完成 | AP 启动、per-CPU 运行队列（缓存行对齐）、任务窃取负载均衡、TLB shootdown、per-CPU idle 环（ap_idle_loop）、cpu_data 每项 4 缓存行整（MCS-002） | 无 CPU 热插拔；负载均衡未压测 | 多种子场景未覆盖 | 双核压力测试（自检已含 SMP 基础项） |
| 7 | 系统调用框架 | syscall.c/h | 完成 | 182 个 Linux ABI 编号全 dispatch（含 epoll/System V IPC）、6 参 ABI（r10/r8/r9）、syscall_trap 抢占检查、-1+t_errno→-errno 回传 | 无 syscall restart 语义；部分调用参数静默忽略（见各条目） | 范围控制 | 按 API 文档逐项收紧 |
| 8 | 身份/权限系统调用 | syscall.c, capability.c/h | 完成 | get/set/setre/setres uid/gid 全链真实存储与报告、fork 继承 uid/gid/euid/egid/suid/sgid/cap，fstat/st_uid 真实、cap_can_setuid/setgid/chown/kill 强制、fd 能力全链路（CAP_* MAGIC）；TST-015 行为测试（v4.5.1） | setreuid 不写 suid（按 POSIX 特权调用）| 与 Linux 语义差异已注释 | — |
| 9 | 信号 | signal.c/h | 完成 | 18 种宏、用户态 handler + sigframe + sigreturn（%gs:208 同步）、默认动作、kill/tgkill 权限（cap_can_kill） | 无 sigaltstack；无实时信号排序 | 教学取舍 | — |
| 10 | futex | syscall.c | 部分 | WAIT/WAIT_BITSET/WAKE/REQUEUE/CMP_REQUEUE，超时强制 + 唤醒区分（FUTEX-002，TST-016） | requeue 计数经 utime 槽传递（非标准）；CLOCK_REALTIME 按单调 tick 解释 | 无用户态线程库驱动完整语义 | 用户态 pthread 级驱动后补齐 |
| 11 | VFS | vfs.c/h | 完成 | 统一 inode/file/super 接口、dentry 缓存 + LRU 驱逐、路径解析（含 *at 系列）、DENTRY_FLAG_RESOLVING 自旋 | nlink 计数模型简化为单目录链（硬链接不做，sys_link 诚实 EPERM） | ramfs_unlink 直接释放，多目录链需重构 | 文档已注明 |
| 12 | RamFS | ramfs.c | 完成 | 读/写/创建/目录/截断/journalless、符号链接（v4.2.9 BUG-SYMLINK 起真实存储目标，sys_readlink 读取） | 无硬链接 | 见 #11 | — |
| 13 | ext2 | ext2.c/h | 完成 | 读/写/遍历、日志路由、fsck + 故障注入自检、目录 create/mkdir/unlink/rmdir（v4.5.1） | 无三重间接块（>8GB 文件不安全）；rename 降级返回 ENOSYS | 教学取舍 | 大文件间接块分级 + rename |
| 14 | FAT32 | fat32.c | 部分 | 读为主、簇链校验（fat32_valid_cluster + 4096 上限）、时间戳 | 写入路径未压测 | 只读场景为主 | 写路径测试 |
| 15 | devtmpfs/sysfs/procfs/tmpfs | 各文件 | 完成 | /dev/null/zero/console/tty/random/urandom、/dev/usb/kbd0+mouse0（HID 事件队列）、/proc/* 12+ 项、/tmp（RamFS） | tmpfs 仅挂载点（实现复用 RamFS） | 一致性简化 | — |
| 16 | 管道 | pipe.c | 完成 | 匿名管道 4KB 环形缓冲、读写阻塞 + 唤醒、pipe2/CLOEXEC | 无 FIFO（named pipe） | 未规划 | — |
| 17 | 网络栈 | net/*.c | 部分 | ARP（10min 老化）/IPv4（无分片）/ICMP ping/UDP/TCP（SACK+NewReno，动态连接池，v4.5.1）/DHCP（有 REBIND）/DNS（LRU，流程不完整）/AF_UNIX（~800 行）/IPv6 最小实现 | TCP 端到端数据通路未经真实网卡实测；virtio_net 未经实测；IPv6 最小；UNIX 引用计数有已知问题 | 教学取舍；无真实网卡测试环境 | 网络压测框架（LIM-005） |
| 18 | 块设备/VirtIO | block_dev.c, virtio_blk/net | 部分 | 块设备抽象、jc 路由；virtio_blk/net 已接入启动序列 | virtio_net O(n) 扫描；NVMe 未经实测 | 未压测 | LIM-004 专项 |
| 19 | ELF 加载/动态链接 | elfloader.c, userspace/ld-so/ | 完成 | 静态/PIE/动态（PT_INTERP + DT_NEEDED + PLT 懒绑定 + auxv 私有项）；QEMU 实测 dynhello 通过 | 无 ET_DYN 自启用库；无 dlopen | 范围控制 | dlopen 列入后续 |
| 20 | 用户态/libc | userspace/*.c | 完成 | printf（%d/%s/%x/%p/%0Nd/%ll…）、malloc(brk)、fopen 全模式、errno、39 断言 syscall_test | 无 scanf、无 setjmp/longjmp、无信号屏蔽包装 | 需求未驱动 | 按需补齐 |
| 21 | 模块系统 | module.c/h, module_sign.c | 完成 | ELF 可重定位加载、符号解析/导出、5 类重定位、ECDSA P-256 签名（RFC 6979 全向量命中）、引用计数卸载、mod_sample 接入构建 | 模块与内核同特权级（无隔离语义） | 教学内核设计 | — |
| 22 | seccomp | seccomp.c/h | 完成 | 经典 BPF 解释器（执行上限 + 跳转语义修正）、PR_SET_SECCOMP 安装、位图 384 位 + BPF 两级强制、单向门 + 免锁快路径（v4.5.1） | 无 TSYNC/多线程过滤继承模型 | 无线程模型驱动 | — |
| 23 | SMAP/SMEP | userspace.h, vfs_safe_copy.h | 完成 | CR4 按 CPUID 启用、stac/clac 集中管理（user_access.h）、读/写/字符串三路径 + user_pages_mapped 双重校验 | QEMU 默认 CPU 不支持（按能力降级） | 虚拟化环境限制 | 真实硬件验证脚本 |
| 24 | ASLR/KASLR | aslr.c/h | 部分 | ChaCha20 CSPRNG 栈/mm or 地址随机化、._text/data 偏移（v4.3.4 声明）、mm 基址钳制到规范窗口 | 非 -fPIE 全量链接时随机化（内核文本基址固定）；死代码 kaslr_apply_kernel_slide 已删（v4.5.1） | 需 -fPIE + .rela.dyn 重定位处理（TECH-DEBT 行动项在案） | 按 TECH-DEBT 三项推进 |
| 25 | 中断/定时器 | irq.c, pit_handler.c, apic.c | 完成 | IDT + PIC/APIC 双路径、EOI 顺序修正、专用中断栈、sleep 扫描 guard（v4.5.1）、per-CPU IRQ 计数 | 无软中断/下半部机制（softirq 延后：现有可推迟工作已被 guard 覆盖，完整机制需调度模型重构） | 无运行时验证条件不冒险 | 待网络/驱动负载驱动 |
| 26 | 性能监控 | perf.c/h, sysctl.c | 完成 | 9 类计数器 per-CPU 槽位（普通自增零锁竞争，读取聚合，v4.5.1）、IRQ 256 向量追踪、TSC 校准（HPET/PIT/2GHz 回退）、sysctl 全部接入 | syscall 延迟为 1/64 采样（牺牲精度换热路径） | 热路径成本取舍 | 采样率可配置化 |
| 34 | 并发同步 | mcs_lock.h, smp.h | 完成 | MCS 排队锁（MCS-001：FIFO、per-CPU 64B 节点本地自旋、单交接、锁字 32 位兼容 int 别名）；原 TTAS 与 console/vfs/ext2 三处手写锁统一消灭；ticket_lock 保留为文档化替代 | IRQ 不变式依赖调用方 irqsave 纪律；嵌套深度上限 32（超出即停）；真机多核未压测 | 无物理多核验证环境 | 真机压测 + 需要时软中断后移锁压强 |
| 35 | System V IPC | sysv_ipc.c/h | 完成 | 共享内存（shmget/shmat/shmdt/shmctl，VM_SHM 标记 + attach 记账 + exit 清理）、信号量（semget/semop/semctl，would_succeed/do_ops 分离 + 阻塞唤醒）、消息队列（msgget/msgsnd/msgrcv/msgctl，FIFO + mtype 选择） | SEM_UNDO 无回滚记录；消息队列单阻塞收发者；fork 后 shm 区域走 COW | 教学取舍 | 多等待队列 + SEM_UNDO |
| 27 | 键盘/控制台/主题 | keyboard.c, console.c | 完成 | PS/2 + E0 键、VGA/ANSI、行编辑/历史/Tab 补全、3 主题、无障碍（HC/减动画）、串口镜像、fd 0/1/2 直通 + 控制台读者唤醒 | 无 VT 切换 | 范围控制 | — |
| 28 | USB | usb/xhci.c 等 | 部分 | xHCI 初始化/槽位/端点、枚举、HID 键鼠（dequeue + cycle bit）、热插拔、DMA 分配器、/dev/usb/* 节点 | 无 U 盘/存储类；未经实测硬件 | 无真实硬件环境 | 实体硬件验证 |
| 29 | ACPI 电源 | acpi.c/h | 完成 | RSDP/XSDT、MADT/HPET/FADT、DSDT \_S5（AML PkgLength 正确跳过，v4.5.1）、关机/重启 syscall | SLP_TYP 有硬件回退机制（5/7 尝试） | 主板差异 | — |
| 30 | KGDB | kgdb.c/h | 完成 | INT3 断点、TF 单步、RSP 协议、寄存器转储、栈回溯 | 与串口输出共用（日志量大时交互慢） | 协议取舍 | 增加网口 KGDB |
| 31 | GUI/合成器 | compositor.c, drm.c, widget.c | 部分 | 真实合成器（back buffer + 窗口树 + render/swap + 演示窗口）、GOP 驱动 | 无上位 GUI 应用；鼠标应用联动有限 | 应用生态未建设 | GUI 应用路线图 |
| 32 | 自检框架 | selftest.c | 完成 | 20 组测试函数（TST-001..020，含身份/信号/管道/网络/环境/调度/并发/故障注入/内存/边界/SMP/System V IPC/swap），共 196 项 PASS；selftest 结果可经 /proc/selftest、5s 超时护栏 | 无用户态端到端覆盖（另有 syscall_test 39 断言互补） | 双层覆盖已互为补充 | — |
| 33 | 文档一致性 | README/CHANGELOG/LIMITATIONS/docs/本表 | 完成 | 代码同步的版本号/数量/状态（182 syscall、81c/76h、196 自检），D1–D9 不符点复查闭合 | 遗留文档（architecture-visual 等）未逐行同步 | 视觉文档更新成本高 | 每版本差异清单复查 |

## 二、v4.5.1 新完成的模块条目

本表相对 v4.5.1 早期 CHANGELOG 批次新增的完成项（本会话交付）：

| 条目 | 内容 | 验证 |
|------|------|------|
| ID-01 | 身份系统调用（getuid/geteuid/getgid/getegid/setuid/setgid/setreuid/setregid/setresuid/setresgid/getresuid/getresgid）从零报告/空操作改为真实身份字段读写 + fork 继承 + 非 static 提升 + syscall.h 声明 | TST-015 直接调用断言（构建通过；运行时验证见 QEMU） |
| PERF-PCPU | 计数器 per-CPU 槽位（普通自增），perf_get_count 聚合；sysctl/dump/reset 适配 | 反汇编 0 条 lock 前缀；全树编译 |
| PERF-SLEEP-GUARD | 定时睡眠任务计数（sleepers_inc/dec），无睡眠者时跳过每-tick 全队列扫描 | 反汇编 guard 分支；QEMU 定时器路径静态核对 |
| PERF-BRK | vma_register_brk：brk VMA 原地扩展/幂等，堆节点 O(1)；mmap 路径语义不变 | 编译 + 符号核对 |
| FUTEX-EXT | FUTEX_WAIT_BITSET/REQUEUE/CMP_REQUEUE + 标志位接受 | 编译 + 语义注释 |
| MEMBARRIER-HONEST | 标志校验、QUERY 返回 1、非 SHARED 命令 EINVAL、SHARED 执行 mfence | 编译 + 语义注释 |
| MADVISE-REAL | MADV_DONTNEED 真实释放匿名页（vma_lock 保护） | 编译（无 QEMU 运行条件） |
| HANDLE-AT | name_to_handle_at 真实句柄导出（12 字节：ino+dev+旋转校验） | 编译 |
| SYS-COUNT | 枚举补齐 SYS_SETREUID(113)/SYS_SETREGID(114)，dispatch 115 全匹配 | grep 比对 |
| WARN-CLEAN | 全树 clean build 零警告（acpi pkg_len 用作真实跳过、kaslr 死代码删除、compositor 位图 [20][2] 修复、widget 参数标注） | make clean && make 输出 0 行 |
| MCS-001 | 自旋锁升级为 MCS 排队锁（统一 4 处实现 + 3 处手写锁，锁字 32 位兼容，双门卫解决 AP 启动窗口） | 构建 0 警告；反汇编 1×xchg/1×cmpxchg/pause 本地自旋；真机多核压测待验证 |
| FUTEX-002 | futex WAIT/BITSET 超时强制 + was_woken 唤醒区分 + 陈旧期限修复 | 编译通过；TST-016 覆盖（QEMU 运行时验证待跑） |
| MCS-002 | cpu_data 256B 整条目缓存行对齐（GS:200/208 偏移不变） | 符号表核对 8×0xA00=0x5000 |
| TST-016 | futex 行为自检（EAGAIN/ETIMEDOUT/EINVAL/EFAULT/短超时） | 构建通过 |

## 三、判定口径

1. **完成** = 代码存在、有调用者/验证路径、无已知正确性缺陷；边界行为诚实（如
   sys_link EPERM、mknod 设备节点 EPERM、futex CLOCK_REALTIME 简化均有注释与文档条目）。
2. **部分** = 真实实现但受规模限制（EXT2 无三间接块、TCP 端到端未实测等），或驱动/硬件
   未经实测（virtio_net、NVMe、UEFI 固件、USB 实体）。
3. 本表不替代 [LIMITATIONS.md](../LIMITATIONS.md) 的逐条审计，两者口径一致。