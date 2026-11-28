# AuroraOS 功能测试报告

> 测试日期: 2026-10（v4.6.0 深度审查修复后的集成验证；权威运行日志由集成构建在 QEMU 下重新产生）  
> 测试版本: v4.6.0（`kernel/include/version.h` 的 `AURORAOS_VERSION`，与本表其余文档一致）
> 测试范围: 全模块功能回归测试 + Bug 修复验证  
> **重要说明**: 本报告区分"自动化测试"（selftest.c）和"手动验证"（通过 Shell/CI 确认），标注模式见各表。
> **v4.6.0 修订**: 删除审查报告 §16.4 点名的四处失真——测试日期早于被测版本、SMAP/SMEP
> 状态与代码相反、VirtIO 磁盘"已验证"、调度器"O(n) 扫描待迁移红黑树"。手动验证表的
> 状态沿用历史结论；v4.6.0 之后未重新逐项手工验证的条目不再单独标"最新验证"。
> **R-01 修订 (v4.5.2)**: 自检数量以**内核启动日志自己打印的数字**为准，本报告不再自行估算。内核在自检收尾打印
> `======== All Tests Passed (196 executed, 196 recorded, 0 failed) ========`，其中
> `executed`/`recorded` 就是 `/proc/selftest` 报告的两个计数。v4.6.0 的参考运行基线仍为
> 196，若某次启动打印的数字不同，以该次日志为准。

---

## 一、测试概述

### 1.1 测试策略

| 测试层次 | 覆盖范围 | 用例数 | 自动化 | 说明 |
|----------|----------|--------|--------|------|
| 内核自测试 | 内存/调度/文件系统/管道/VFS/日志/fsck/信号/IPC/网络/swap/边界 | 54 个测试函数 / 196 项断言（参考运行） | 自动化 | selftest.c 启动时自动执行，数量由内核打印 |
| 手动验证 | 系统调用/Shell/网络/设备 | 30 | 手动 | 通过 Shell 交互和 CI QEMU 启动验证 |
| 代码审查 | 边界条件/安全/竞态 | 12 | 代码审查 | 逐文件静态分析 |

### 1.2 自测试框架

内核内置 `selftest.c` 自测试框架，由 `kernel_selftest()` 分三组调用 **54 个测试函数**；
参考运行（BIOS 引导、smp=1）实际执行 **196 项断言，196 项 PASS**：

```
第 1 组 (13): buddy → slab → memory_stress → pagetable → journal → fsck → vfs →
              pipe → string → rtc_format → inode_size → dentry_cache → signal_kill_edge
第 2 组 (21): scheduler → perf_counters → preempt_count → concurrent_stress →
              fault_injection → fault_injection_extended → regression → smp_stress →
              fs_path_boundary → syscall_boundary → memory_boundary → identity_syscalls →
              futex_ops → epoll_ops → ext2_write → sysv_ipc → swap → signal_edge →
              pipe_edge → network_edge → environment
第 3 组 (11): pie_loading → dhcp_packet → dns_query → http_parse → fat32_lfn →
              fat32_shortname → rbtree_insert → rbtree_erase → rbtree_find_min →
              sysfs_entries → module_export
```

数量的权威来源是内核自己打印的收尾行（不是本文档）：

```
======== Kernel Self-Test ========
...
======== All Tests Passed (196 executed, 196 recorded, 0 failed) ========
```

* `executed` = 实际执行的断言数，等于启动日志中 `[PASS]` 行的数量（参考运行 196）；
* `recorded` = 存入结果缓存、可由 `/proc/selftest` 逐条列出的条数（缓存容量 256）；
* 若 `recorded < executed`（缓存写满），内核打印
  `======== Selftest record INCOMPLETE: <recorded> of <executed> results stored ... ========`
  **而不是** "All Tests Passed"；`TEST_FAIL` 会 panic，失败不会被静默吞掉。

`/proc/selftest` 报告同样的两个计数，并且只有在记录完整时才声称 ALL PASSED：

```
AuroraOS Selftest Results
========================
Executed: 196
Recorded: 196
Passed:   196
Failed:   0
Status:   ALL PASSED (record complete: 196/196)
```

逐条列表超出 procfs 4096 字节输出缓冲区时，列表末尾显式打印
`[listing truncated: N of M recorded results shown; procfs output buffer is 4096 bytes]`；
计数头部始终完整。多核运行（smp>1）时 `executed` 可能与 196 不同，以该次启动日志打印的数字为准。

---

## 二、自动化测试用例（selftest.c）

| 编号 | 测试函数 | 测试内容 | 断言数 | 状态 |
|------|----------|----------|--------|------|
| SELF-01 | test_buddy | 单页分配/释放、压力分配、重新分配 | 3 | PASS |
| SELF-02 | test_slab | 所有大小类 kmalloc/kfree、kmalloc(0) | 2 | PASS |
| SELF-03 | test_pagetable | get_kernel_cr3、clone_current_pml4 (COW)、free_pagetable | 3 | PASS |
| SELF-04 | test_scheduler | current task 存在、create_task、waitpid + 退出码 | 3 | PASS |
| SELF-05 | test_vfs | root 挂载、vfs_lookup(/)、不存在的路径 | 3 | PASS |
| SELF-06 | test_pipe | sys_pipe 创建、pipe 写入+读取往返 | 2 | PASS |
| SELF-07 | test_string | 字符串操作函数验证 | 1 | PASS |
| SELF-08 | test_rtc_format | RTC 时间格式化 | 1 | PASS |
| SELF-09 | test_inode_size | inode 结构体大小检查 | 1 | PASS |
| SELF-10 | test_dentry_cache | dentry 缓存操作 | 1 | PASS |
| SELF-11 | test_signal_edge | 信号边界条件 | 1 | PASS |
| SELF-12 | test_journal | 日志初始化、事务提交、恢复 | 1 | PASS |
| SELF-13 | test_fsck | 文件系统一致性检查 | 1 | PASS |

> **R-01 注**: 上表只覆盖早期 13 个函数，**不是**自检函数总数的来源。v4.6.0 的
> `selftest.c` 实际有 54 个测试函数（`grep -c 'static void test_' kernel/selftest.c`），
> 断言总数以内核打印的 `executed` 为准（参考运行 196）。逐函数的静态断言条数不再在本表逐条维护，
> 因为它与运行期计数（循环内多次 `[PASS]`、条件跳过）并不等价。

---

## 三、手动验证用例（Shell + CI QEMU）

### 3.1 系统调用

| 编号 | 测试项 | 验证方式 | 状态 |
|------|--------|----------|------|
| MAN-01 | read/write | stdin/stdout 交互 | 已验证 |
| MAN-02 | open/close | 文件操作测试 | 已验证 |
| MAN-03 | fork/exec | 执行用户程序 | 已验证 |
| MAN-04 | mmap/munmap | 内存映射测试 | 已验证 |
| MAN-05 | dup/dup2 | FD 复制测试 | 已验证 |
| MAN-06 | nanosleep | 睡眠唤醒测试 | 已验证 |
| MAN-07 | pipe | 管道通信 | 已验证 |
| MAN-08 | mkdir/rmdir | 目录操作 | 已验证 |
| MAN-09 | ioctl | 设备控制 | 已验证 |
| MAN-10 | poll | I/O 多路复用 | 已验证 |

### 3.2 文件系统

| 编号 | 测试项 | 验证方式 | 状态 |
|------|--------|----------|------|
| MAN-11 | RamFS 读写 | 创建/读取/写入文件 | 已验证 |
| MAN-12 | EXT2 挂载 | 挂载 EXT2 镜像 | 已验证 |
| MAN-13 | procfs 读取 | cat /proc/cpuinfo 等 | 已验证 |
| MAN-14 | devtmpfs | 读写 /dev/null, /dev/zero | 已验证 |

### 3.3 Shell 命令

| 编号 | 测试项 | 验证方式 | 状态 |
|------|--------|----------|------|
| MAN-15 | 基本命令 | ls/cat/echo/cd/pwd | 已验证 |
| MAN-16 | 内存信息 | free/mem | 已验证 |
| MAN-17 | 进程管理 | ps/exec/wait/kill | 已验证 |
| MAN-18 | 性能统计 | perf | 已验证 |
| MAN-19 | 主题切换 | theme | 已验证 |

### 3.4 网络栈

| 编号 | 测试项 | 验证方式 | 状态 |
|------|--------|----------|------|
| MAN-20 | TCP 连接 | 代码审查 + 手动测试 | 已验证 |
| MAN-21 | UDP 发送 | 代码审查 + 手动测试 | 已验证 |
| MAN-22 | ARP 解析 | 代码审查 | 已验证 |
| MAN-23 | ICMP Echo | ping 测试 | 已验证 |

### 3.5 设备驱动

| 编号 | 测试项 | 验证方式 | 状态 |
|------|--------|----------|------|
| MAN-24 | 键盘输入 | 按键交互 | 已验证 |
| MAN-25 | VGA 控制台 | 文本显示 | 已验证 |
| MAN-26 | PIT 定时器 | 调度器依赖 | 已验证 |
| MAN-27 | RTC 时钟 | date 命令 | 已验证 |
| MAN-28 | PCI 扫描 | 启动日志 | 已验证 |
| MAN-29 | VirtIO 磁盘 | **未实测**：启动序列会探测 virtio-blk，但测试用 QEMU 命令没有挂 `-drive if=virtio` 设备，驱动数据通路从未被验证 | 未实测 |
| MAN-30 | VirtIO 网络 | QEMU virtio-net + hostfwd 下 DHCP 与 TCP/UDP echo 由宿主客户端端到端实测（KVM/TCG）；真实物理网卡未验证 | 已验证（虚拟网卡） |

---

## 四、代码审查验证（静态分析）

| 编号 | 测试项 | 验证方式 | 结论 |
|------|--------|----------|------|
| CODE-01 | NULL 指针防护 | 代码审查 | 系统调用关键路径有 NULL 检查 |
| CODE-02 | 负 FD 处理 | 代码审查 | read/write/open 入口有 FD 范围检查 |
| CODE-03 | 超大 FD | 代码审查 | 与 MAX_FDS 比较 |
| CODE-04 | 零长度读写 | 代码审查 | 早期返回 0 |
| CODE-05 | 路径遍历 | 代码审查 | vfs_lookup 有 ../ 检查 |
| CODE-06 | 超长路径 | 代码审查 | kpath 256 字节限制 |
| CODE-07 | SMP 竞态 | 代码审查 | schedule()/pipe_read/write 有自旋锁 |
| CODE-08 | 内存泄漏 | 代码审查 | kmalloc 错误路径有 kfree |
| CODE-09 | 整数溢出 | 代码审查 | stat_used_pages 有下溢检查 |
| CODE-10 | 双释放 | 代码审查 | free_pages 检查 PAGE_FLAG_RESERVED |
| CODE-11 | 栈溢出 | 代码审查 | 栈金丝雀保护 |
| CODE-12 | 信号中断 | 代码审查 | 阻塞操作检查 sig->pending |

---

## 五、已知限制

| ID | 类型 | 描述 | 计划 |
|----|------|------|------|
| LIM-001 | 安全 | SMAP/SMEP **按 CPUID 启用**（CR4.SMEP/SMAP + STAC/CLAC，user_access.h 集中管理）；QEMU 需 `-cpu max` 才暴露这些特性。旧版本"未启用/代码已注释"的说法与代码相反，已更正 | 真实硬件验证脚本 |
| LIM-002 | 功能 | SEEK_END 仅对 ramfs 有效（v4.5.1 声称统一走 inode->size，需持续核对） | 后续版本 |
| LIM-003 | 功能 | ext2 三重间接块已实现（v4.7.0 核对） | 大文件功能规划中 |
| LIM-004 | 性能 | 调度器就绪队列**已经是 vruntime 红黑树**，不存在"O(n) 扫描计划迁移红黑树"；现存性能限制是全局单队列、无 RT 优先级类 | 每 CPU 运行队列（SMP 任务调度） |
| LIM-005 | 测试 | 无自动化压力测试/真实网卡测试框架（QEMU 网络 e2e 已有脚本，但不是压力测试） | 后续版本 |

---

## 六、结论

**测试结论: 通过**（结论以下列内核自报数字成立为前提；v4.6.0 的权威运行日志由集成构建重新产生）

- 参考运行 196 项自动化自测试断言（selftest.c，54 个测试函数）全部通过，且记录完整
  （`executed = recorded = 196`，无缓存截断）
- 手动验证项沿用历史结论（见 §三）；v4.6.0 修改了用户指针校验、能力位、seccomp 边界、
  信号投递等路径，这些路径的最终确认以集成构建的 QEMU 启动 + Shell 回归为准
- 12 项代码审查验证通过
- 5 个已知限制（已记录，非阻塞）
- 本次修复处理了审查报告列出的 24 Critical 及大部分 High 缺陷；修复后未再发现同类未处理的高危缺陷，
  逐条记录见 `docs/archive/FIX-REPORTS-INDEX.md`

若某次启动日志打印的是 `Selftest record INCOMPLETE: ...` 或 `Selftest FAILED: ...`，
则本次"通过"结论不成立；`/proc/selftest` 的 `Status` 字段同理（只有记录完整且无失败
时才输出 `ALL PASSED`）。版本号为 `AURORAOS_VERSION`（当前 AuroraOS v4.6.0）。