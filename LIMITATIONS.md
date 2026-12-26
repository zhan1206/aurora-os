# AuroraOS 已知限制（v0.0.1 首发正式版）

> 只记录**当前版本仍然存在**的限制与未覆盖的验证条件；已修复的条目不再保留（逐版本修复见
> `CHANGELOG.md`，更早的边界登记见 git 历史）。v0.0.1 与开发版 v4.15.1 代码相同。
> 括号里的 (P2-x)/(P3-x) 是历次审查编号，便于在历史里追溯。

## 1. 验证范围

- **未在实体机验证**：全部证据来自 QEMU 8.2（KVM/TCG）+ OVMF/SeaBIOS。实体主板固件、
  真实显卡（VBE / 24bpp / 16bpp 扫描输出）、真实网卡、真实 NVMe/USB 设备、实体主板的
  Secure Boot 链均未验证；NVMe 与 USB 存储只在 QEMU 模拟设备上回归。部分驱动修复
  （NVMe fence-before-free、xHCI 锁内拷贝、virtio-net VLAN 解复用）只有代码与静态门禁，
  没有硬件故障注入/回归脚本。
- 自检基线（`make doc-check` 从启动横幅反查）：**BIOS 单核 324 项**、BIOS 2/4 核 326 项、
  **UEFI 325 项**（自研 loader + FAT ESP；UEFI 4 核 327 项）；ring3 `syscall_test` 52 项断言。
  GRUB/OVMF 与自研 loader 是两条启动链，数字以该次启动横幅为准。
- 多架构：aarch64 / RISC-V64 / LoongArch64 仅占位骨架，不可构建、不可运行；唯一可用架构是 x86_64。
- `make doc-check` 要真实 QEMU/OVMF 启动 4 次；没有 QEMU 的环境只能降级（`--allow-missing-block`）。

## 2. 安全与权限边界

- **仓库内的密钥全是公开测试密钥**：`tools/keys/module_signing_key.hex`（ECDSA P-256 模块签名
  私钥）以及 `tools/keys/sb/{PK,KEK,db}.key`、`aurora_test_signing_key.json` 等同公开；
  任何能读仓库的人都能签出被接受的模块与 loader。自研 EFI loader 自身未由平台密钥签名，
  不构成真实 Secure Boot 链。生产部署必须整套换钥并由固件平台密钥签 loader。
- `root` 口令只是编译进 `kernel/shell.c` 的单个 SHA-256 摘要（默认口令见 README）：没有口令库、
  失败次数限制、审计或用户命名空间。`guest`（uid/euid=1000、零 capability）只约束走 shell/内核
  入口的进程，不是对恶意内核代码、物理访问或固件的安全边界。`lock` 只是屏幕锁（root 的
  `reboot`/`poweroff` 可直接清掉）。
- KASLR 只有 ≤6 bit 熵（最多 64 个 2 MiB slot，RDRAND 只采一次），不对抗侧信道/暴力探测；
  KASLR 目标未对照 E820/Multiboot2 内存地图校验 (P2-2)。
- **完整 W^X 恒等映射未完成** (P2-1)：0..1 GiB 内核恒等映射仍为 RWX（<1 GiB 的 user 映射会被拒）。
- `/dev/random` 与 `/dev/urandom` 同源同流（一次性播种），只是演示级熵 (P3-21)。
- seccomp 只对已安装过滤器的任务生效，无 TSYNC/线程组共享过滤器模型。
  futex 有 `CLOCK_REALTIME` 绝对时钟与 `WAIT_BITSET`/`WAKE_BITSET`；`FUTEX_*_REQUEUE_PI`、
  优先级继承、`FUTEX_FD` 仍返回 `ENOSYS`，requeue 计数经 utime 槽（非标准 ABI）。

## 3. 调度 / SMP / 内存

- 每 CPU 运行队列 + pull 式窃取；运行中的 `TASK_RUNNING` 任务不能迁移（无 stop-the-world
  协议），`sched_setaffinity` 对运行中任务只记掩码、下次阻塞/唤醒才生效。无 NUMA 感知、无
  per-CPU CFS 负载统计、无实时调度类。
- 抢占点只在系统调用返回等安全点；纯内核态长循环不会被时间片抢占（定时器 IRQ 的用户态
  返回检查点只覆盖用户态）。
- TLB shootdown 为“逐核 ACK + 超时降级整刷”：目标核处于长关中断的页表临界区时会打印
  `ACK timeout`（随后整刷重试，正确性不受影响）。延迟释放队列有界（256 项）；惰性/批量
  TLB 失效协议未实现。
- v4.11.0 在约 15 次 `-smp 4` 启动中记录过 1 次启动期 panic；此后多轮复跑未再现，根因未定位。
- `sleep_mutex` 阻塞者不响应信号、持有者死亡不释锁 (P2-9)；pid 锁扫描热路径未优化 (P2-10)。
- 结构性债：fs lookup 的 `inode->dentry` 双写并存 (P2-27)、`fs.h`/`fat32.h` 结构收敛 (P2-40)、
  `emit_dirent` 多份副本、`layout.h` 手写偏移、`elf_resolve_va` 用 0 作哨兵、MB1/MB2 启发式
  判别等 P3 项见 git 历史（v4.11.0/v4.12.0 阶段）。
- 用户拷贝 TOCTOU 修复表只覆盖 `ucopy_from_user/to_user/strncpy_from_user` 三个原语，其它手写
  用户指针路径仍各自校验。

## 4. 文件系统 / 存储

- ext2 `rename()` 仍返回 `ENOSYS`（跨目录 `mv` 降级为 `EXDEV`）；ext2 符号链接可读但 `symlink()`
  创建不支持（`EOPNOTSUPP`）；ext2 超级块 `s_state` 不置脏。
- FAT32 无 uid/gid（属主恒为 root），mode 由只读属性推导；写路径已压测（200 MiB 断电 +
  `tools/fat32_check.py` + 重启读回），但只在 QEMU 磁盘镜像环境。
- `root=ext2` 磁盘根启动时跳过 journal 回放与 fsck（见 CHANGELOG v4.8.0）。
- squashfs 只读，只支持演示镜像（UEFI loader 路径无 MB2 module 列表，如实 skip）。
- xHCI 明确拒绝 CSZ=1（64 字节上下文）控制器；USB BOT 的 STALL 恢复未实现（无 EP0 控制传输
  API）(P2-31)；NVMe/USB 只在 QEMU 上回归。

## 5. 网络

- 仅 virtio-net（QEMU）验证；无真实网卡驱动。DHCP 有 REBIND 但不完整；DNS 有 LRU/TTL 但
  解析流程不完整。
- IPv4：无分片重组、无 IP 选项（发送分片已实现）。
- IPv6：最小实现（NDP + ICMPv6 Echo + `ping6 ::1`），无分片重组、无 SLAAC/DHCPv6。
- TCP：零窗口 persist 已实现但无指数退避（固定 500 ms）；发送队列满时 `tcp_close` 的 FIN 可能
  被丢（由 reaper 兜底）；TIME_WAIT 收到 RST 不拆除（无害）。
- AF_UNIX：不创建真正的 socket inode（`ls -l` 看不到 socket 文件）；只实现有限的 ancillary 语义。
- 性能：轮询式协议栈，每包受一个 tick 支配。L6 基线见 `docs/evidence/L6-network-baseline.md`
  （随加速器/宿主负载变动：TCG 下实测 ~1.3 MiB/s、p95 ~1 ms；KVM 下曾测 ~0.17 MiB/s、
  p95 ~171 ms）。只适合功能验证，不是生产级网络栈。
- KGDB：只在 COM2（0x2F8）、需要 `kgdb` 命令行；不支持 vCont/hardware watchpoint/non-stop；
  没有 SMP stop-the-world（Ctrl-C 在 idle loop 服务）。

## 6. 用户态 / 线程 / GUI

- pthread 没有 `__thread`/%fs 编译期 TLS（`%fs` 由内核栈金丝雀占用，`arch_prctl(ARCH_SET_FS)`
  返回 `ENOTSUP`），只有 key-based `pthread_getspecific/setspecific`；取消是延迟取消（取消点
  生效），无异步取消；`pthread_join` 对非创建者返回 `ESRCH`；可创建线程上限 8（`PTHREAD_MAX`，
  主线程不在池内）；futex 等待按 50 ms 切片（周期性唤醒）；非 leader 线程创建线程的路径
  未完整验证。对外只能称“自研最小 pthread 子集”。
- `errno` 是每进程变量，不是每线程。
- `execve()` 遇同组存活线程时保留旧地址空间（有界泄漏而非 UAF）；POSIX 的“exec 终止同组其它
  线程”未实现。
- 动态链接器 `ld.so`/libc：无 `scanf`、无 `setjmp/longjmp`；`strtok()` 为进程级状态（另有
  `strtok_r`）。
- GUI：合成器每帧全量重绘（无 per-window backing store）、无 GPU 加速；上层应用只有 Aurora
  Edit 与演示窗口。鼠标输入仅在 UEFI/GOP 帧缓冲路径可用；BIOS 默认 VGA 文本控制台，需
  `make iso GFXPAYLOAD=...` 才有图形；UEFI 固件无可用 GOP 模式时只剩串口；实体显卡未验证。

## 7. 构建 / 可复现 / 发布

- 可复现构建要求显式 `SOURCE_DATE_EPOCH=1767229261` 且同一工具链（Ubuntu 24.04 的
  gcc/ld/grub/xorriso/mtools/mksquashfs/e2fsprogs）；不保证跨发行版/跨版本一致（`disk.img`
  随 e2fsprogs 版本变化）。grub-mkrescue 的时间固定依赖 glibc `LD_PRELOAD` 垫片
  （`build/fixed_time.so`）。内核必须串行构建（`.NOTPARALLEL`）。
- `make module-audit` 对过宽私钥权限告警（git 不记录 0600）。
- 开发/验证环境：WSL2 Ubuntu 24.04 + `x86_64-elf-gcc` 13.3 + QEMU 8.2.2 + OVMF（KVM）；
  macOS 未验证。

## 8. 文档数字口径（`make doc-check` 从构建产物反查）

<!-- DOC-NUMBERS: subset checked by `make doc-check`; each value must equal the build artifact -->
bios_smp1=324
uefi_smp1=325
<!-- /DOC-NUMBERS -->

完整机器可读块在 README.md；本文件只放与限制说明直接相关的子集。
内核 Shell 支持 50 个命令条目（含 la/ll 别名）；内核 Shell: 50 个命令条目；
内核 Shell (必须在恢复路径运行；50 个命令条目)；用户态 Shell 约 32 条分派、help 列 22 项。
