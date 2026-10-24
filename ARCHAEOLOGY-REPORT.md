# AuroraOS 逆向工程考古报告（v4.4.5, commit 6470046）

> **历史快照声明（v4.6.0 追加）**: 本报告是 **v4.4.5 / commit 6470046** 时点的静态
> 代码考古结果，v4.5/v4.6 之后未再更新。文中的文件数、行数、系统调用个数、测试方式
> 等数字均为当时状态，不代表当前仓库（例如当前为 81 个内核 `.c`、182 个系统调用、
> 自检以启动横幅 `All Tests Passed (N executed, M recorded, 0 failed)` 为准）。
> 保留本文件是为了追溯历史，不作为现行实现依据。

> 分析方法：纯静态代码考古 + gcc 14.2.0 编译实证（MinGW，需将 C:\MinGW64\bin 加入 PATH）。
> 所有结论均可追溯到具体 `file:line`。带 ✅ 的为逐字节/编译实证验证；带 ⚠️ 的来自子代理报告、仅部分复核。

---

## 一、项目地图

| 维度 | 数据 |
|---|---|
| 总规模 | 209 个代码文件，约 61,762 行 |
| 核心内核 | `kernel/` 147 文件 / 53,423 行 |
| 架构 | x86_64（完整）+ riscv64/aarch64/loongarch64（存根） |
| 最大文件 | syscall.c 3422 / shell.c 2318 / net.c 2009 / fat32.c 1718 / selftest.c 1698 / pagetable.c 1507 / sched.c 1215 / elfloader.c 1275 / xhci.c 1200 |
| 构建 | `x86_64-elf-gcc` 自动探测回退 `gcc`；`-ffreestanding -fno-pic -fstack-protector-strong -Werror=*`；make debug/release/uefi/iso/run |
| 内存布局 | `linker.ld`: ENTRY(start)@0x100000；.data 4KiB 对齐（页表）；guard page + 64KB 内核栈 `.stack` |
| 引导 | Multiboot1 (0x1BADB002) + Multiboot2 (0xE85250D6)，`kernel/entry.S` 32→64 位切换 |
| 测试 | `scripts/smoke_test.py`（串口交互+30s 超时）、`run_qemu_test.py`（grep PASS/FAIL）、`kernel/selftest.c`（内核态 60+ 测试） |

## 二、架构图

```
┌─────────────────────────────── 用户态（/hello, fork 子进程） ───────────────────────────────┐
│  syscall 指令 ──> LSTAR=syscall_entry ──> swapgs → GS:192/200 ──> push 15 字段 trapframe     │
│  enter_user (iretq 路径, start_user.S)         sysretq 返回                                   │
└──────────────────────────────┬─────────────────────────────────────────────────────────────┘
┌──────────────────────────────┴──── 内核态 ────────────────────────────────────────────────┐
│ syscall_trap → handle_syscall → 170+ 系统调用 (SYS_* 枚举 syscall.h:38)                    │
│ scheduler: CFS/EEVDF vruntime rbtree → context_switch (arch/x86_64/context.S)             │
│ VFS (vfs.c 全局锁+LRU inode cache) → ramfs/ext2/fat32/squashfs/tmpfs + procfs/devtmpfs/sysfs│
│ 网络: virtio_net + DHCP/TCP/UDP/ARP (net.c 2009 行)                                        │
│ 驱动: PIT/LAPIC/IOAPIC/键盘PS2/USB(xhci)/virtio-blk/NVMe/DRM-GUI                            │
│ 内存: 4级页表 + NX + COW + lazy alloc + VMA + ASLR                                         │
│ 其他: 信号/定时器/seccomp(无用户接口)/capability/module_sign/kgdb(存根)                    │
└──────────────────────────────────────────────────────────────────────────────────────────┘
```

## 三、关键路径（均逐字节验证 ✅）

### 3.1 启动路径
`entry.S` (Multiboot → long mode → 页表在 .data) → `kernel/main.c` Phase 3：
`scheduler_init()` (390) → `syscall_init()` (397) → `irq_init()` (403, 首次 STI) → `smp_init()` (414, 覆盖 MSR) → PIT → fs_init → bootstrap task → idle loop。

注意：`kernel_selftest()` 在 main.c:164 提前运行，**直接调用 `handle_syscall()`（selftest.c:1295），从不经过 syscall.S 硬件路径** —— 这是 selftest 全绿而真实 syscall 全坏的根本原因。

### 3.2 用户态 syscall 路径（三条独立缺陷，叠加后彻底不可用）

**缺陷 A：trapframe 结构体字段顺序与汇编内存布局完全镜像 ✅**
- `arch/x86_64/syscall.S:29-52` 压栈顺序：r15,r14,...,rax（13 个），再 push rcx(=用户RIP)、push gs:200(=用户RSP)。
- 内存布局（低→高）：`[0]=RSP, [8]=RIP, [16]=rax, [24]=rcx, [32]=rdx, [40]=rdi, [48]=rsi, [56]=r8, [64]=r9, [72]=r10, [80]=r11, [88]=r12, [96]=r13, [104]=r14, [112]=r15`
- `kernel/include/trapframe.h:7-23` 结构体：r15@0, r14@8, ..., rax@96, rip@104, rsp@112 —— **与内存完全颠倒**。
- 后果：`syscall_trap`（syscall.c:3785-3791）`num=tf->rax` 读到的实际是 r13 槽；`a1=tf->rdi` 读到 r10；`a2=tf->rsi` 读到 r9；`a3=tf->rdx` 读到 r11；`a4=tf->r10` 读到 rdi；`a5=tf->r8` 恰好正确；`a6=tf->r9` 读到 rsi。**系统调用号和参数全部错乱。**
- 返回时 `tf->rax=ret`（syscall.c:3818）写入 mem[96]=r13 槽；而 `sysretq` 前 `pop %rax`（syscall.S:67）从 mem[16] 恢复 —— **用户拿到 rax=原 syscall 号，返回值进了 r13**。

**缺陷 B：GS:192/200 偏移与 cpu_data 实际布局错位 8 字节 ✅**
- `smp.h:35-46` 布局：self@0, cpu_id@8, lapic_id@12, current_task@16, tsc_freq@24, online@32, gdt[7]@40..95, tss[104]@96..199, **kernel_stack@200, user_rsp_save@208**。
- `syscall.S:25-26`：`mov %rsp,%gs:200`（写入的是 kernel_stack 槽！）、`mov %gs:192,%rsp`（读的是 tss[96..103] = I/O map base 区，从未初始化 = 0）。
- 全库 grep：`kernel_stack`/`user_rsp_save` **只有声明+注释，无任何赋值**（4 处命中：smp.h:44-45 + syscall.S:19-20）。
- 后果：首次真实 syscall 时 `RSP=0` → 第一次 push 即内核态 #PF → `pf_handler_c`（pagetable.c:1272-1277）`!user` → `panic("Kernel page fault")`。**第一条用户 syscall 指令就会让内核崩溃。**

**缺陷 C：exec_elf 用户任务首帧 ret 到 0x0 ✅**
- `sched.c:437-445` create_task 帧：`frame[0..5]=0, frame[6]=fn`，`t->rsp=&frame[0]`；context_switch（context.S:32-40）弹 r15,r14,r13,r12,rbx,rbp 后 ret 弹 frame[6]。
- `user.c:62-67`：`sp=t->rsp; *(--sp)=entry; *(--sp)=USER_STACK_TOP; *(--sp)=start_user; t->rsp=sp` —— 3 个值压在 **7 槽帧之下**（frame[-1..-3]）。
- 后果：context_switch 把 start_user/USER_STACK_TOP/entry 当作 r15/r14/r13 弹出，`ret` 弹 frame[3]=**0x0** → 用户任务首次调度即跳 0x0 → 内核态 #PF → panic。start_user.S 注释声称的布局（ret→start_user，之后 rsp 指向 USER_STACK_TOP）与 user.c 实际构造的布局**不符**。
- 触发点：`fs.c:142/186` 开机 `exec_elf("/hello")`（embedded_files.c:107-109 确实把静态 ELF 注入 ramfs，`vfs_lookup("/hello")` 会命中）→ `elfloader.c:1370-1377`（DEPRECATED 但仍在用）→ create_user_task_from_entry。

### 3.3 其他已验证路径
- **fork**：`syscall.c:836-847` 手工构造子帧 `child_sp[9..20]=parent_tf->r15..rcx`，基于错位的 trapframe 读取 → 继承的寄存器值也是错的；`syscall_return_point`（syscall.S:60）`add $16` 后从 mem[16] 开始弹，与 A 缺陷叠加语义全乱。
- **execve 新路径**：`exec_elf_replace`（elfloader.c:1238）→ `exec_elf_interp`/`elf_load_core`（ET_DYN→ASLR 或 0x555555554000）；PT_GNU_RELRO（elf.h:118）定义但从不应用；ld-so（~900 行）v4.3.3 才接入，实际用户程序全是 `-static`，ld-so 仍是死代码 ⚠️。
- **信号**：signal.c 全部经 `current_tf`（错位结构）读写 → 信号帧恢复的也是错误寄存器 ⚠️。

## 四、问题清单

### P0（用户态完全不可用，三条均已编译器实证 ✅ gcc 14.2.0 实测）
1. **trapframe 结构体与汇编内存布局镜像颠倒**（trapframe.h:7-23 vs syscall.S:29-52）——syscall 号、6 个参数、返回值全部错位。
2. **GS:192/200 偏移错位 + kernel_stack/user_rsp_save 从未初始化**（smp.h:35-46, syscall.S:25-26）——首次 syscall 内核栈=0，必 panic。
3. **exec_elf 用户任务首帧 ret 到 0x0**（user.c:62-67 vs sched.c:437-445）——开机 /hello 任务首次调度即内核 #PF。

### P1（功能损坏/死代码，多数 ⚠️ 未逐条复核）
4. DHCP 双重字节序：net.c:870 存 host 序 → 发出时未转换 → dhcp.c:644/692 再 ntohs → 端口 67 变 17152，OFFER/ACK 恒被拒。
5. tcp_connect 吞掉 SYN 失败（net.c:1175 返回值未捕获、1177 无条件 return 0）。
6. 重传定时器每 PIT tick 无条件触发（pit_handler.c:107 → net.c:2080-2104），无 RTO 判断。
7. virtio_net_init 无调用者；USB 全死：xhci_interrupt_handler（xhci.c:954）未注册 IDT、hid_poll（hid.c:352）无调用者；virtio_blk_init（virtio_blk.c:776）未接入启动（grep 证实）。
8. IOAPIC：ioapic_route（apic.c:393）定义但无调用者；ioapic_init 屏蔽全部重定向 → 键盘/PIT IRQ 依赖 PIC 分支；LAPIC 定时器与 PIT 共用 vector 32 且只对 PIC EOI。
9. DRM GUI 需 UEFI/GOP（drm_compositor_init 检查 gop_available），`make run`（BIOS+grub）下 GUI 静默失败；compositor.c/widget.c 为编译进镜像的死代码。
10. UDP socket 用 fd 魔法数（syscall.c:1025-1030）；ARP 失败即丢包（net.c:123-125）；virtio_net TX 忙等 10 万次后永久泄漏（virtio_net.c:427-454）。
11. seccomp 框架完整但无用户接口（seccomp.c:21-26 自述 STUB）——handle_syscall 里的检查恒通过。
12. vfs_read/write 用户指针以 `<0x800000000000` 判定（非 canonical 上限 0x7FFF...），语义可疑 ⚠️。

### P2（文档/代码声明不一致，已验证 ✅）
13. `DRIVER_INIT` 宏（main.c:56-59）无条件打 "OK"；`g_driver_init_errors/skipped` 声明后**从未递增**——启动摘要恒为 0 errors。
14. syscall_init（syscall_entry.c，KERNEL_GS_BASE=0）先于 smp_init 执行，smp.c:911-929 将 0xC0000101/0xC0000102 都设为 cpu_data —— 两个 MSR 最终相同，swapgs 成 no-op（掩盖了 swapgs 语义问题）。
15. sched.c:40-44 "STUB" 注释（仅 CPU0）与 smp.c:478 ap_idle_loop 的 steal 实现矛盾。

### P3（清理项）
16. fat32.c 1718 行 / shell.c 2318 行，建议拆分；`-Werror=*` 已挡下多数隐患。
17. `scripts/run_qemu_test.py` 只 grep PASS/FAIL 计数，覆盖极弱；smoke_test 依赖串口时序。

## 五、开发指南

1. **必须先修 P0-1/2/3**：把 trapframe.h 字段顺序改为与 syscall.S 内存布局一致（或改 push 顺序，二选一）；为 cpu_data.kernel_stack/user_rsp_save 在 syscall_init/任务切换时赋值并修正 GS 偏移（192→200, 200→208）；重写 user.c 首帧构造（entry/USER_STACK_TOP/start_user 应位于帧 ret 槽之后而非之前）。
2. **测试基建**：selftest 直接调 handle_syscall 绕过硬件路径是最大盲区——补一条"真实 syscall 指令"的集成测试（syscall 后检查 rax/r13）。
3. 网络修复顺序：DHCP 字节序 → tcp_connect 错误传播 → RTO 定时器 → virtio_net 收包索引。
4. 接入被跳过驱动：ioapic_route/virtio_net_init/virtio_blk_init/xhci IDT 注册/hid_poll 调用。
5. 维护纪律：删除 DEPRECATED exec_elf 的全部调用（fs.c:142/186, shell.c:797/2380/2471）；声明"修复"的注释（v4.1.4 BUG-003 等）须与代码一致，防止考古者误判。

---
*报告基于 commit 6470046（v4.4.5）静态分析 + 编译实证。P0 缺陷为确定性结论（trapframe/cpu_data 布局经 gcc 编译打印实证，user.c 首帧经模拟 context_switch 弹出序列实证）；P1 部分为子代理报告，引用前建议逐条复核。*
*实证方法：以与源码逐字节一致的结构体/栈帧在 MinGW 编译运行，验证实体：C:\probe\trapframe_probe.c / cpudata.c / userframe.c（probe.exe/cpudata.exe/userframe.exe）。*
