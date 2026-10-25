# AuroraOS v4.7.0 验证报告修复记录

**来源**：2026-10-24 第三方全真实验证报告（`自制操作系统验证报告-beifen8.md`，针对 v4.6.0 /
git `dc40770`）。

**修复原则**：以实际代码与实测为准，不做"文档层面宣称"式修复。每条结论都给出
根因、代码位置与本地 QEMU 实测方式；无法在本机复现或无法证明的项在文末单独列出。

**验证环境**：WSL2 Ubuntu 24.04 / QEMU 8.2.2（TCG）/ GRUB 2.12 / gcc 13.3，
`-m 256M -cpu max -cdrom os.iso -nographic -no-reboot`，必要时 `-smp 4/8` 与
virtio-net 用户态网络。

---

## 一、致命问题（Critical）

### C-1 引导期 ~53% 内核崩溃（#DF）

**报告结论**：MCS 持锁深度溢出 → `mcs_lock_panic` 调 `log_printf` → 递归 → 栈溢出；
叠加 `/proc`/GS 数据污染。

**实测根因**（本地串口日志 + 符号定位）：

1. `mcs_slot_alloc()` 把 `cpu_data[cpu].mcs_depth` 当 LIFO 栈顶，槽号 = 深度。
   该设计只在"后进先出且无跨任务抢占"时成立。抢占后两个任务的加解锁交错会让
   已关闭的帧永远到不了栈顶，`mcs_depth` 单调增长。DHCP 放弃路径（`net_poll` 由
   多个任务调用）实测在数秒内耗尽 32 个槽。
2. 槽耗尽时 `mcs_slot_alloc()` 调用 `mcs_lock_panic()`，而后者正是用 `log_printf()`
   输出；`log_printf` 需要 console 锁 → 再次分配槽 → 再次 panic，每轮消耗约
   512 字节栈（`log_vprintf` 的栈缓冲）。256 KB 引导栈被递归耗尽后踩到
   `__guard_page`（CR2=0x831ff8），缺页处理器在已损坏的栈上再次异常 → #DF。
   崩溃时 `RIP=log_vprintf`、`RDI="MCS LOCK PANIC: stage=%d ..."` 与此链完全吻合。

**修复**：

- `kernel/mcs_lock.h`：槽位改为 **每 CPU 位图分配**（`mcs_slot_used[]`），
  解锁即释放，与释放顺序无关；`mcs_depth` 降级为"当前持有数"诊断值。
  递归帧优先于链节点释放（避免交锁后仍残留记账帧）。
- `kernel/smp.c`：`mcs_lock_panic()` 改为与 `mcs_lock_panic_at()` 同款的
  **serial-only 无锁报告器**（不再经过 console/锁），并转储全部已分配槽的
  lock/caller/owner，容量耗尽时可直接定位 32 个持有者。
- `kernel/print.c`：`printk` 整行加锁（见 H-4）。

**实测**：修复前 8 次单核引导 1 次 #DF；修复后 10/10 通过（见文末统计）。

### C-2 任意 SMP 配置 100% 死锁（TLB ACK 永不返回）

**根因**：`ap_entry()` 用 `memset(cpu, 0, sizeof(*cpu))` 清掉了 BSP 在 SIPI 前从
MADT 写入的 `cpu_data[i].lapic_id`，随后又用 **全局** `lapic_get_cached_id()` 覆盖。
该全局保存的是"最后一个执行 `lapic_init()` 的 CPU"（即 BSP）的 ID，于是每个 AP
都对外宣称自己是 BSP 的 LAPIC ID。BSP 的 `smp_send_ipi(cpu)` 因此把 IPI 发给了
自己：BSP 处理并 ACK 自己的 mailbox，目标 mailbox 的 `ack` 永远为 0 →
`tlb: ACK timeout from CPU N (gen=k ack=0)` 无限循环，启动停在 43%。

**修复**（`kernel/smp.c`）：不再 memset 整个槽，逐字段初始化并保留 MADT 的
`lapic_id`；`lapic_init()` 之后再用 `lapic_read_id()` 校正。顺带消除报告 L-3
（BSP 预写槽与 AP memset 的竞态窗口）。

**实测**：修复前 `-smp 4` 两次均死锁在 43%；修复后 `-smp 4` 3/3、`-smp 8` 2/2
均跑完 206 项自检（见文末统计）。

### C-3 第二次 `exec` 必崩（`enter_user` 的 `iretq` #GP）

**实测**：本地同样 100% 复现（`#GP error=0x0`，`RIP=enter_user+0xb`，即 `iretq`）。
排查中给 `enter_user` 加了临时帧转储：三次 `exec` 的 iret 帧均为
`SS=0x1b RSP=0x7ffff... RFLAGS=0x202 CS=0x23 RIP=0x4000...`，**帧本身合法**。

**根因**：与 H-1 同源。v4.6.0 的系统调用返回路径从 slot 0（用户 RSP）开始弹寄存器，
导致每次 `syscall` 返回后：

- `RAX` = 用户 RSP（而不是返回值）；
- `RDX` = 真正的返回值；
- `R11`（`sysretq` 的 RFLAGS 来源）= 用户 R9；
- `RSI`/`RDI` 互换。

用户态程序拿到的 RFLAGS 因而来自任意寄存器值。一旦其中带 NT/IOPL 等位，下一次
中断返回或 `iretq` 就可能以 `#GP(0)` 失败；同时第一个用户程序的退出码、栈指针、
信号状态都被污染，退出→页表回收路径随之异常。修复 syscall 返回路径后，连续
`exec /hello` + `exec /cat`（含 fork 子进程）多次运行不再崩溃。

**修复**（`arch/x86_64/syscall.S`）：在弹寄存器**之前** `add $16` 跳过 user
RSP/RIP 两个尾槽；按 push 逆序恢复（`rdi` 先于 `rsi`）；删除原先错位的尾部
`add $16`。

### C-4 virtio-net 双模式全灭（DHCP/TCP/UDP 全部失败）

报告归因为 "v4.6.0 新增 legacy 分支误判"。实测（QEMU 8.2 + 9/10 报告环境）暴露
**四个独立缺陷**：

1. **设备分类**：QEMU 默认 `virtio-net-pci` 是 transitional（device id 0x1000），
   旧代码仅凭 id 走 legacy `QUEUE_PFN` 路径。改为**先解析 modern PCI capability**，
   有 common_cfg 就用 modern；只有真正无 capability 的旧设备才回退 legacy。
2. **BAR 未映射**：内核只用 0–1 GiB 恒等映射，而 QEMU 把 virtio BAR 放在
   `0xFE000000`（或 64 位空间）。驱动把 BAR 物理地址直接当指针解引用，第一次写
   `common_cfg` 就 `#PF at CR2=0xfe000014`。新增 BAR 窗口映射
   （`0xFFFF8000E0000000 + bar*1MiB`，PCD/PWT），复用内核共享的 PML4[256] 子树。
3. **`queue_select` 从未写入**：`VIRTIO_PCI_COMMON_QUEUE_SELECT = 0x16`，而代码用
   `common_cfg[0x16/4]`，实际写到 0x14；`queue_notify_off`（0x1E）同样错位。
   所有队列配置都落在 **queue 0** 上：RX 队列被 TX 环覆盖（QEMU 报
   "receive queue contains no in buffers"），TX 队列从未 enable（发送全部失败）。
   改为显式字节偏移访问（`virtio_net.c` 新增 `cfg_read/write8/16/32`）。
4. **头长度**：modern（`VIRTIO_F_VERSION_1`）的 virtio-net 头固定 12 字节，
   legacy 才是不带 `num_buffers` 的 10 字节。写死 10 会让收发帧整体错位 2 字节
   （RX 的 MAC 校验必然失败，DHCP 收不到 OFFER）。改为按传输类型取 10/12。
   同时修正 `GUEST_FEATURE_SEL`/`GUEST_FEATURE` 两个偏移（0x08/0x0C 写反）。

`kernel/virtio_blk.c` 的同一组队列寄存器偏移问题一并修复。
**更正（v4.7.1）**：当时只修了队列寄存器偏移，`virtio_blk` 仍在直接解引用 BAR 物理地址；
该缺陷由 2026-10-24 验证报告指出，已在 v4.7.1 用共享的 `virtio_map_bar_window()` 真正修复。

**实测**：`dhcp: configured ip=10.0.2.15 mask=255.255.255.0 gw=10.0.2.2 dns=10.0.2.3`；
宿主 `nc 127.0.0.1 5555` 收到原样回显 `aurora-echo-test`（`ECHO_OK`）。

---

## 二、高优先级（High）

### H-1 用户态路径类 syscall 全部返回错误值且 errno=0

**根因见 C-3 修复**（syscall 返回路径从 slot 0 弹栈）。内核侧 `SYSTRACE` 实测
`getpid → ret=13, tf->rax=13`，但用户态拿到 `0x7fffffffef70`（用户栈地址），
因为 `pop %rax` 取的是 slot 0。

**修复后**：`syscall_test` 打印 `SYSCALL-TEST: all passed`（本次实测 38 项执行、
0 失败；源码共 39 个 `CHECK`，其中 1 个位于条件分支未执行），包括
getpid/getppid/getuid/gettimeofday/open/mkdir/access/rmdir/unlink/errno 语义。

### H-2 匿名 mmap 写入即 SIGSEGV

**根因**：mmap 返回给用户态的地址其实是"用户 RSP"（同 H-1），映射本身落在
`current->mmap_base`；用户按返回值写入自然落在栈顶之外的未映射页。所谓
"VMA 查找失败"是这一错位的下游现象。

**仍保留的设计缺陷修复**：mmap 窗口原先为 `[0x7F0000000000, 0x7FFFFFFFFFFF]`，
完整覆盖栈 ASLR 区且 `vma_register` 无重叠检查。现在：

- `kernel/aslr.h` 新增 `ASLR_MMAP_LIMIT`（`0x7F0000000000`），mmap 从
  `ASLR_MMAP_BASE`（7 TB）起、最多 1 GiB 抖动、向上增长且不超过该上限；
- `pagetable.c` 新增 `vma_find_gap()`：按已有 VMA 找空洞；
- `sysv_ipc.c` 的 `shmat` 默认地址也改用同一套逻辑（原硬编码
  `0x7F0000000000` 会把 `mmap_base` 推到窗口上限之上，导致后续 mmap 全部
  ENOMEM，这正是本地 `swap: mmap anonymous page` 失败的根因）。

### H-3 `cpu_data[0].self` 污染

**结论**：该现象在本地只在 C-1 的递归 panic/#DF 现场出现，未能在修复后的
10 次引导 + SMP 中复现。递归 `log_vprintf` 的栈帧与 panic 转储混合写入
`.bss` 相邻区域，与 `self` 高 32 位呈 `0xffffffff` 的现象一致；MCS 槽位
耗尽被消除后不再出现。不另加"自愈"代码，避免掩盖真实故障。

### H-4 多核控制台字符级交错

**根因**：`printk()` 逐字符调用 `console_putc()`，每次只锁单个 cell，
两个 CPU 可在行内任意位置交错。

**修复**（`kernel/print.c`）：`printk` 在 console 就绪后整串调用
`console_write()`（持有 `console_write_lock` 且关中断），一行输出对外原子。

---

## 三、中低优先级（Medium / Low）

| ID | 修复 |
|---|---|
| M-1 | `log_vprintf` 的 `%p` 始终按指针（64 位）取参，不再套用 `%x` 的 `unsigned int` 规则；地址类日志恢复可信 |
| M-2 | CI 的 `-smp 4` 冒烟步骤本地按 `.github/workflows/build.yml` 原命令复跑通过；未推送 GitHub（按用户要求），因此远端 CI 状态未改变 |
| M-3 | 登录增加口令：`root` 需要密码（默认 `aurora`，只保存 `SHA-256("AuroraOS-login-v1:"+pw)`，复用内核自研 SHA-256），输入以 `*` 掩码；`guest` 保持无密码供自动化使用 |
| M-4 | `mcs_lock_panic` 不再使用 `log_printf`（见 C-1） |
| L-1 | 删除 mmap 双常量：`syscall.c` / `sysv_ipc.c` 统一使用 `ASLR_MMAP_BASE` / `ASLR_MMAP_LIMIT` |
| L-2 | `sys_mkdir`/`sys_rmdir`/`sys_unlink` 保留 VFS 设置的精确 errno，不再一律 `EEXIST`/`ENOTEMPTY`/`ENOENT` |
| L-3 | `ap_entry` 不再 `memset` 整个 `cpu_data` 槽（见 C-2） |
| L-4 | HPET 的 `0xFED00000` MMIO 页显式映射到内核高半区，HPET 真正可用，不再只是 WARN 后禁用 |
| L-5 | 属备份包卫生问题（构建产物未提交），git 仓库已忽略，无代码改动 |

---

## 四、验证记录

> 数字由本轮本地实测得出，命令与日志保存在验证脚本中（QEMU 8.2.2 / TCG）。

| 项目 | 修复前 | 修复后 |
|---|---|---|
| 单核引导（`-smp 1`，10 次） | 8 次中 1 次 #DF | 10/10 到达 `All Tests Passed` |
| SMP 4 核（3 次） | 2/2 死锁在 43% | 3/3 通过 |
| SMP 8 核（2 次） | 报告 7/7 死锁 | 2/2 通过 |
| 连续 `exec`（hello → cat） | 100% #GP | 多次连续执行正常 |
| `syscall_test` | 7 项失败 + mmap SIGSEGV | 38 项执行、0 失败 |
| DHCP | 0 成功 | 获取 `10.0.2.15` |
| TCP echo（宿主 `nc`） | 0/4 | 回显正确 |
| 构建（release/debug/WERROR） | 0 警告 | 0 警告 |

---

## 五、未在本轮解决 / 仍需注意

1. **AP 仍不执行任务**：`smp_ap_sched_enabled = 0`，任务固定由 BSP 执行。
   本轮修复的是"多核能启动、IPI/TLB shootdown 真正工作"，不是完整的 SMP 调度。
2. **GitHub 远端未更新**：按用户要求只做本地提交，远端 CI 需在推送后才能验证。
3. **真实硬件未验证**：BAR 映射、HPET、virtio 均在 QEMU 下实测。
4. **口令为编译期常量**：修改默认密码需要替换 `kernel/shell.c` 中的 SHA-256 常量
   并重新构建；尚无用户数据库。
