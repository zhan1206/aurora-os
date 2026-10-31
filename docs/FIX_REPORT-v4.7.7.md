# AuroraOS v4.7.7 — 假实现（stub）清理记录

**来源**：`AuroraOS_v4.7.5_全面审查与真实验证报告.md` §6.3「假实现/stub 清单」与 §8.4
「接线缺失」。报告统计 40+ 项，其中一部分属于**功能缺失**（sendfile 之外的网络事件
通知、GUI 输入桥接、KGDB RSP、模块投递…），一部分属于**有名无实的系统调用**。

本轮只处理后者中**能从 ring 3 观测验证**的部分：15 个系统调用，全部配套
`userspace/stub_test`（43 项断言）。

---

## 一、变为真实实现（15 项，均有实测）

| # | 系统调用 | 原状 | 现在 | 验证 |
|---|---|---|---|---|
| 1 | `sendfile` | 用 `sys_read/sys_write` 传内核缓冲 → 恒 EFAULT | 内核内 `vfs_read/vfs_write` 64 KiB 分块循环，支持 `offset` 指针、CAP fd 能力校验 | 27 字节整段复制，目标文件逐字节一致 |
| 2 | `getpeername` | 恒 ENOTCONN | TCP 用 `tcp_getpeername()`；AF_UNIX 新增 `unix_getpeername()`；非套接字 ENOTSOCK | AF_UNIX 配对返回 family/path；普通文件 → ENOTSOCK |
| 3 | `arch_prctl` | 任何 code 恒成功、不生效 | **SET_\* → ENOTSUP，GET_\* → 真实基址 0**（见 §二.1） | 三条断言 |
| 4 | `capget` | 恒 0，不填缓冲 | 按 `_LINUX_CAPABILITY_VERSION_3` 填 eff/perm | 版本回填 + eff ⊆ perm |
| 5 | `capset` | 恒 0 | 只允许收窄；越权/越界 → EPERM | 尝试放宽被拒 |
| 6 | `getrusage` | 恒 0，不填缓冲 | utime（tick→timeval）、majflt、nvcsw 真实填充 | 缓冲非哨兵值、nvcsw > 0 |
| 7 | `syslog` | 恒 0 | READ/READ_ALL 经 bounce buffer 读日志环；SIZE_BUFFER 返回容量；写类操作 EPERM | 512 B 读回 17 行可打印日志 |
| 8 | `getgroups` | 恒 0 | 返回 per-task 组列表，size==0 查询、size<count → EINVAL | 3 组往返一致 |
| 9 | `setgroups` | 接受后丢弃 | 需 euid 0；存 `groups[16]`；越界 EINVAL | 设置后 getgroups 读回 |
| 10 | `umask` | 全局变量，无人消费 | per-task 字段；`open(O_CREAT)`、`mkdir` 按掩码收紧 | stat 显示 0600 / 0700 |
| 11 | `getsid` | 忽略参数 | 按 pid 查会话；非法 pid → ESRCH | 自身/1/非法 pid 三例 |
| 12 | `setfsuid/setfsgid` | 只读不写 | 按 real/effective/saved 规则设置并返回旧值 | 往返 + 外来 uid 被忽略 |
| 13 | `set_tid_address` | 只存指针 | 退出时清零该字并 `futex_wake()`（join 语义） | 调用返回 pid |
| 14 | `ioctl(console)` | 任意请求恒成功 | TCGETS/TCSETS(W,SF)/FIONREAD；ECHO 真的控制行回显；其余 ENOTTY | termios cflag=0xBF, lflag 含 ECHO |
| 15 | `alarm/setitimer/getitimer` | 恒 0 | ITIMER_REAL 由 100 Hz tick 倒计时并投递 SIGALRM；虚/档计时器 EINVAL | alarm(2) 返回值与取消 |

附带修好两处**让上面的修复可观测**的问题：

- **`stat`/`fstat` 的 mode 是硬编码的**（`0040755 : 0100755`），所以 chmod/umask 永远
  看不出来。现在报告 `inode->mode` 的真实权限位。
- **`nice/setpriority` 语义**：`setpriority` 原本是"把参数加到 priority 上"且忽略
  which/who。现在 per-task `nice_value`，`priority = 128 - nice*3`（nice 0 仍映射到原来
  的 128 权重），改他人/提权需 euid 0。

---

## 二、做不到 / 只做一半的（如实列出）

### 2.1 `arch_prctl` 的用户 TLS 基址：本内核结构上不支持

尝试过三种实现，前两种都让整机挂死：

1. 在 `schedule()` 里写 `IA32_FS_BASE` → **第一次任务切换后挂死**。原因：内核用
   `-fstack-protector-strong` 编译，栈金丝雀从 `%fs:0x28` 读取；把 FS 基址换成用户
   地址后，下一个函数尾声比对的是用户内存里的值 → `__stack_chk_fail` 路径。
2. 在 `arch_prctl` 里立即写 `IA32_FS_BASE` → 同一个原因，`movq %fs:0` 后立即挂死
   （本轮实测：串口停在 `STUB-TEST: start` 之后）。
3. 写 `IA32_KERNEL_GS_BASE` 保存用户 GS 基址 → 该 MSR 被 `smp_set_gs_bases()` 用于
   保存 per-CPU 指针，覆盖后 `swapgs` 取到 0 → 引导期缺页。

结论已写进代码注释与 LIMITATIONS：**SET_\* 返回 ENOTSUP，GET_\* 返回内核真实基址 0**。
这比"恒成功但什么也没发生"诚实，也是调用方可以据以降级的行为。

### 2.2 其余保留项（需要更大改造，不在本轮）

| 项 | 原因 |
|---|---|
| `capset` 的 inheritable 集 | 本内核没有 exec 期能力模型，继承集无处生效；已接受但不假装生效 |
| `getrusage` 的 stime | tick 计数器不区分用户态/内核态时间，填 0 而不是编造 |
| `syslog` 的 CLEAR/CONSOLE_* | 需要"谁能改控制台日志级别"的权限模型，现返回 EPERM |
| `sendfile` 到 socket/pipe | 需要零拷贝路径；现在明确 EINVAL（不是 EFAULT） |
| `socketpair(AF_INET)` | 仍返回管道（协议栈限制，另计） |
| `getpeername` 的 connected-UDP | 无 connected UDP 支持，ENOTCONN |
| `umask` 对 ext2/fat32 的持久化 | 内存 inode 已生效；落盘权限位需各 fs 的 chmod 支持（ramfs/tmpfs 可用） |

### 2.3 报告中属于"功能缺失"而非 stub 的条目（本轮未动）

`poll/epoll` 网络事件通知、`sendfile` 零拷贝、seccomp prctl ABI、`clear_child_tid`
的完整 pthread 语义、GUI 鼠标桥接、KGDB RSP、模块投递（initrd）、ext2 根镜像装载、
squashfs 设备注册、`tcp_cong` RTT/RTO API、`ipv6_recv`、`g_umask`（已随 umask 重构删除）。
这些需要新的子系统接线或夹具，继续留在 LIMITATIONS / FIX_REPORT 的待办里。

---

## 三、验证

新增 `userspace/stub_test.c`（43 项断言）：

```
STUB-TEST: 43 passed, 0 failed
STUB-TEST: all passed
```

回归（全部通过）：

| 项目 | 结果 |
|---|---|
| BIOS `-smp 1` / `-smp 4` 自检 | PASS |
| OVMF + GRUB `-smp 4` | 208/208 |
| `exec /syscall_test` | 38/38（stat 改动后未回归） |
| `exec /stub_test` | 43/43 |
| 网络（长连接 / RST 重连 / UDP echo） | PASS |
| `WERROR=1` 构建 | 0 警告 |

---

## 四、工程备注（踩坑记录）

- **构建时钟偏移**：Windows 侧写入的文件在 WSL 看来时间戳可能"更新"，导致 `make`
  认为目标已是最新而跳过重建——本轮有三次"改了但没编进去"。可靠做法：
  `touch kernel/*.c userspace/*.c` 或直接删产物，再用 `/mnt/d/xxx.log` 存日志核对
  编译行数。
- `/tmp` 在两次 `wsl.exe` 调用之间会被清理，构建日志要写到 `/mnt/d`。
- `pkill -f qemu-system-x86_64` 会匹配到自己的命令行把 shell 杀掉，用 `pkill -x`。
