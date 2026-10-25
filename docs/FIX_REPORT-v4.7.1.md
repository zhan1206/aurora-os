# AuroraOS v4.7.1 验证报告修复记录

**来源**：`AuroraOS_v4.7.0_全面真实验证报告.md`（2026-10-24，QEMU 10 + OVMF + 6 路静态深审，
6×P0 / 11×P1 / 26×P2 / 40+×P3）。

**验证环境**：WSL2 Ubuntu 24.04、QEMU 8.2.2（TCG）、OVMF_CODE_4M、GRUB 2.12、mtools、
gcc 13.3。结论全部来自本地串口日志/固件日志，未使用报告方的二进制。

---

## 一、P0（6/6 已修复并实测）

| 编号 | 根因 | 修复 | 实测证据 |
|---|---|---|---|
| P0-1 | `sys_mmap(MAP_FIXED)` **先** unmap **后**校验：用户可对 0x102000 拆掉内核恒等大页并打穿 `page_ref_dec` | `syscall.c` 改为先校验（<1 GiB / 非对齐 / 越界一律 EINVAL），再逐页确认是 **4KB 用户页**，最后 unmap 并 `vma_unmap_range()` 清重叠 VMA | `fault_test`：`MAP_FIXED into kernel identity map rejected` + `kernel alive`，无 underflow 日志 |
| P0-2 | `pf_handler` 只覆盖 `!present(写)`、`present&&write&&user`、`present&&!user` 三个象限；用户**读/取指**落入 `unhandled → panic` | 未归属的用户态缺页统一投递 SIGSEGV（内核态仍 panic）；OOM 路径改 **SIGKILL**（SIGSEGV 可被捕获后无限重试） | `fault_test`：NULL 读、跳转 0x1000 均 `SIGSEGV`，内核存活（报告里是整机 halt） |
| P0-3 | ld.so PLT 蹦床 9 次 push=72 字节，却从 `rsp+80/88` 取 link_map/index | 改回 `rsp+72/80` | `exec /dynhello` → `dynamic link OK (libdyn.so)`（报告里 panic @0x1026） |
| P0-4 | SimpleFileSystem GUID 写成 `0x0964E5B2`（应为 `0x964E5B22`） | 修正常量 | OVMF 下 loader 越过 "Cannot open filesystem" |
| P0-5 | 内核链接在 1 MiB，跨 OVMF 的 ACPI NVS(0x800000-0x900000) 与 BootServicesData(0x900000+)；规范 `AllocatePages` 必然失败 | 链接基址移到 **32 MiB**；multiboot2 头的 `load_addr` 改用 `__kernel_start` 符号；Makefile 增加 `linker.ld` 依赖（否则改了基址也不会重链接——本轮真的踩到了） | EFI loader + GRUB + OVMF 三条路径都能引导 |
| P0-6 | ① `GetMemoryMap` 用裸值 5 比较 `0x8000000000000005`；② 内核入口按 SysV 调用 `ms_abi` 函数 | ① `EFI_BUFFER_TOO_SMALL` 改为编码值；② 函数指针加 `__attribute__((ms_abi))` | EFI loader 通过 `ExitBootServices` 并进入内核（登录界面可见） |

**EFI 启动链实测**：`make uefi` → 32 MB FAT ESP（mtools）→ OVMF → 自研 loader →
`\boot\kernel.elf` → 内核自检结束 → 登录提示（`EFI_BOOT_OK`）。
分配失败时 loader 会打印冲突内存的**类型/起始/页数**（本轮据此定位到 `EfiBootServicesData`）。

---

## 二、P1（11/11 已修复）

| 编号 | 修复 | 验证 |
|---|---|---|
| P1-1 futex | 键从 `(uaddr, 唤醒者 pid)` 改为 **物理页+偏移**（`pagetable_get_pte`）；共享内存跨进程唤醒可匹配 | 静态（未构造跨进程用例） |
| P1-2 管道 | ring 改为**延迟释放**（下一次 `pipe_create` 才 kfree 退休环），消除唤醒者重入已释放锁的 UAF 窗口；fork 的 `vfs_file_dup` 语义原本正确 | 静态 |
| P1-3 swap 槽泄漏 | `free_pagetable` 对 swap PTE 调 `swap_slot_release_pte()`；新增该接口 | 静态 |
| P1-4 COW OOM 活锁 | COW/懒分配 OOM 改投 **SIGKILL** | 静态 |
| P1-5 ls 隐身 | `do_ls` 改为读**目录流**（与 getdents 同一份 ext2_dir_entry 记录）而不是 dentry 链；`which` 增加 `/` 搜索 | `ls /` 12 项（含 fault_test）；`which syscall_test` → `/syscall_test` |
| P1-6 echo TTL | 删除"64 轮"上限；连接在 FIN/RST 或 30 s 空闲 / 300 s 上限时结束 | 空闲 6 s 后再发数据仍回显（`LONG_SESSION_TTL: PASS`） |
| P1-7 单连接楔死 | 改为 **4 槽轮转**，accept 不再被单个客户端独占 | 立即 RST 后重连成功（`RST_RECONNECT: PASS`） |
| P1-8 TCP csum=0 | 零校验和直接丢弃（UDP 才有"0=不校验"特权），并处理 0/0xFFFF 等价 | 静态 |
| P1-9 PS/2 键盘 | `ioapic_init` 后 `ioapic_route(1, 0x21, BSP)`；键盘 stub 补 **LAPIC EOI**（IOAPIC 中断必须发 LAPIC EOI，否则首键后全中断阻塞） | QEMU monitor `sendkey guest ret` → `Welcome, guest!`（`KEYBOARD_OK`） |
| P1-10 journal 环回 | 提交三阶段改用 `journal_pos_add()` 回绕；事务增加 `txn_owner`，禁止跨任务 join | 静态（ext2 自检路径覆盖） |
| P1-11 ext2 元数据 | `ext2_read_inode_sbi` 填 `inode->size`（含高 32 位）与 `mode` | 静态（O_APPEND/SEEK_END/stat 依赖此字段） |

---

## 三、P2（已修复 14 项）

- `swap_in` OOM 不再落入懒分配（原来会用零页覆盖已换出数据并泄漏槽位）
- IRQ stub 去掉多余的 `sub $8`（15 push 后本就 16 字节对齐）
- 默认 IRQ 处理器补 **8259 EOI**（避免 legcay 中断风暴）
- `MAP_FIXED` 清理重叠 VMA（`vma_unmap_range`，支持裁剪/分裂）
- fork 继承父进程 `brk`
- `sbrk` 收缩真正 unmap 页并同步 VMA（原来释放后仍可读写）
- 键盘 stub 的 LAPIC EOI（见 P1-9）
- procfs/sysfs/devtmpfs 的 inode 标记 `heap_allocated`（否则永不释放）
- virtio MMIO 窗口改为**按设备**分配（net 0-3 / blk 4-7），两块同类设备不再互相覆盖
- `virtio_blk` 改用共享 `virtio_map_bar_window()`（v4.7.0 的"已一并修复"声称不成立，本轮补上）
- `exec` 前 detach 旧 VMA（失败可回滚），解释器段注册 VMA（fork 动态链接进程不再 SIGSEGV）
- xHCI 端点上下文三个位域（EP Type→DW1[29:27]、Interval→DW0[23:16]、MaxBurst 显式）
- `linker.ld` 纳入链接依赖（构建可复现性）

**核实为报告误判**：NVMe SQE 布局（`nvme_sqe` 64 字节与 NVMe 1.4 §3.3.1 一致，`rsvd`
DW2-3 本就在规范内，PRP1 在 bytes 24-31）；未改动。

---

## 四、仍未修复（如实列出）

| 项 | 原因 |
|---|---|
| SACK 发送侧选择性重传 | 需要重写发送队列，README 已改为"仅接收侧解析/通告" |
| `tcp_lock` 跨 5 s 忙等发送 | 需要拆分驱动锁与协议锁，风险高于本轮预算 |
| ext2 位图锁不一致 / create 错误路径 / 目录 12 块上限 / 先挂载后重放 / O_TRUNC/O_EXCL | ext2 写路径默认启动不挂载，需专用镜像与断电注入框架验证 |
| fsck 修复可能制造新损坏 | 同上，且需要独立测试矩阵 |
| NVMe / xHCI 关中断忙等、xHCI 热插拔速度映射 | 无 QEMU 设备实测路径（报告也未实测） |
| AF_UNIX fd 引用交换 | 需要重做 socket 生命周期模型 |
| ld.so RWX 映射 / 2 MB 槽距 | 需要按段 mprotect + 槽位分配器，属独立改造 |
| libc vformat 标志/宽度失步 | 影响 `%-5d` 一类格式，未在本轮用户程序路径上暴露 |
| 模块 STB_LOCAL 重定位 | 当前被签名 fail-closed 掩盖，需配合签名流程一起验证 |
| kgdb `M` 任意写、#BP/#MC 共用 IST3、console ANSI 无锁等 P3 | 调试口/异常再入类，低优先级 |

---

## 五、验证记录

| 项目 | 结果 |
|---|---|
| 单核引导 ×10（256 MB） | 10/10 `All Tests Passed (206 executed)` |
| 64 MB 低内存 ×2 | 2/2 通过 |
| SMP 4 核 ×2、8 核 ×2 | 全部通过 |
| OVMF + GRUB(multiboot2) ISO | 通过（`OVMF_ISO_OK`） |
| **自研 EFI loader（OVMF + ESP）** | **通过（`EFI_BOOT_OK`，到登录界面）** |
| `fault_test`（NULL 读/取指/MAP_FIXED） | 4/4 |
| `syscall_test` | 38/38 |
| `exec /dynhello` | `dynamic link OK` |
| PS/2 键盘（sendkey） | `Welcome, guest!` |
| TCP 长会话 / RST 重连 / UDP echo | 全部 PASS |
| 构建（release / debug / WERROR） | 0 警告 |
