# AuroraOS v4.7.6 修复记录（针对 v4.7.5 审查报告）

**来源**：`AuroraOS_v4.7.5_全面审查与真实验证报告.md`（2026-10-31，7 路静态审查 + 14 组
QEMU/OVMF 实测）。本轮只处理 **可复现、可验证** 的项；静态清单里涉及生命周期重设计
的条目如实留在 §四。

**环境**：WSL2 Ubuntu 24.04、QEMU 8.2.2（TCG）、OVMF_CODE_4M、GRUB 2.12、gcc 13.3。

---

## 一、P0：UEFI 双路径启动 panic（已修复并实测）

**根因**：`smp_init()` 的三个单核回退分支（无 RSDP / 无 MADT / 单 CPU）在**持有
`smp_init_lock` 期间**执行 `cpu_data[0].current_task = NULL`。v4.7.5 把 `current`
改成 per-CPU（`this_cpu()->current_task`），MCS 锁又用同一个字段做解锁 owner 校验：

```
spin_lock(&smp_init_lock)   -> 记录 frame owner = 0x288e000 (idle)
cpu_data[0].current_task = NULL
spin_unlock(&smp_init_lock) -> owner 读到 NULL ≠ 0x288e000 -> stage=7 panic
```

BIOS 路径解析到多 CPU 的 MADT，走多核分支；UEFI 找不到 RSDP/MADT，**必然**走回退
分支，所以两条 UEFI 路径都在 40% 处崩溃（与报告日志逐字一致）。

**修复**：去掉清空，改为在 GS 生效后调用 `sched_bsp_restore()` 重新发布 BSP 身份。
三处分支（无 RSDP、无 MADT、`num_cpus <= 1`）全部覆盖。

**实测**：

| 路径 | 修复前 | 修复后 |
|---|---|---|
| OVMF + GRUB (multiboot2) | MCS stage-7 panic | **208/208 到登录界面** |
| 自研 EFI loader | MCS stage-7 panic | **206/206 到登录界面** |
| BIOS (SeaBIOS + GRUB) | 206/206 | 206/206（回归无变化） |

---

## 二、P1（8 项）

### 2.1 UEFI 下 SMP 退化成单核

`smp_init()` 会从 Multiboot2 ACPI tag 找到 RSDP，但 `acpi_init()` 只扫描 EBDA/BIOS，
`acpi_get_madt()` 仍为 NULL → 走单核回退。新增 `acpi_adopt_rsdp()`（解析 XSDT/RSDT，
缓存 MADT），`smp_init()` 在拿到 MB2 RSDP 且无 MADT 时调用。

**实测**：OVMF 路径自检从 206（单核）变为 **208（多核）**，`-smp 4` 下 AP 全部上线。

### 2.2 用户态 shell 空回车永久挂死

两个缺陷叠加：

1. `console.c` 的唤醒路径**唤醒即注销**（`g_console_reader = NULL`）；
2. `sys_read(fd=0)` 的循环把 `console_getline() == 0`（空行）当成"无数据"再次阻塞，
   且不再注册。

**修复**：唤醒不再消费注册；新增 `console_unregister_reader(task)` 由读方在退出时注销；
读循环用 `console_has_input()` 区分"队列为空"与"空行"，空行返回 `"\n"`（1 字节），
不再伪装成 EOF。

**实测**：`exec /shell` → 发一次空回车 → `echo alive-2` 正常输出（脚本判定 PASS）。

### 2.3 `ping <域名>` 字节序反转

`dns_resolve()` 大端打包，shell 小端拆包 → `example.com` 被解析成 243.147.66.172。
改用 `dns_query()` 的字节数组接口（http.c 早已使用，两条 API 语义统一）。

**实测**：`ping example.com` → `104.20.23.154`（Cloudflare 真实地址，非反转形态）。

### 2.4 journal_crash_test 栈越界读

512 B 栈缓冲传给按 `block_size`(≥1024) 拷贝的 `journal_write` → 每次启动越界读栈，
读到的栈内容被写进日志区。改 `kmalloc(block_size)`，两条退出路径都 `kfree`。

### 2.5 `vma_unmap_range()` 分裂漏取文件引用

`*right = *v` 复制 `vm_file` 但未 `vfs_file_dup`，而"整段覆盖"分支会 `vfs_close` 一次 →
部分 munmap 后引用下溢（UAF）。补 `vfs_file_dup`（`vma_set_prot_range` 早已正确）。

### 2.6 `sys_shmat` 回滚引用下溢

映射失败回滚对**尚未 inc** 的页调用 `page_ref_dec`（inc 在整循环成功后才补）→
引用下溢 → 段被提前释放（跨进程 UAF）。改为只 `unmap_page`。

### 2.7 ARP 请求分支用"带回退"的接口

`net_if_find_by_ip()` 在精确匹配失败后返回**任意 UP 接口**，ARP 请求分支直接用它判断
"是不是我们的地址" → 只要 NIC UP 就替链路上任意 IP（含 8.8.8.8）回 reply。
改用新增的 `net_if_find_by_ip_exact()`。

### 2.8 纯 ACK 刷新重传门限

`tcp_send_raw()` 无条件写 `last_send_ticks`；对端持续发数据时本端 ACK 不断推开 RTO
期限，未确认数据永远等不到重传。改为仅 `data_len > 0 || SYN || FIN` 时刷新。

### 2.9 xHCI BAR 直接当指针

`hc->mmio_base = (volatile uint32_t *)mmio_phys` —— QEMU 把 xHCI BAR 放在 0xFD000000+
（1 GiB 恒等映射之外），首次读能力寄存器即缺页 panic。改用 v4.7.3 的
`pci_map_bar_mmio()`（默认配置不挂 xHCI，所以项目自己的测试从未触发）。

### 2.10 哈希戳漏 `user/`

`USER_SRC_HASH` 只哈希 `userspace/`；`cat/echo/ls` 的源码在 `user/`，改 `user/ls.c`
后携带新 mtime 的旧二进制可绕过防陈旧机制。已把 `user/*.c user/*.h` 纳入哈希。

### 2.11 冒烟脚本恒过

`scripts/full_smoke.sh` 只 `grep -c` panic 与打印裁决，最后没有判定；内核全程 panic
也"通过"。改为 fail-closed：无 `All Tests Passed` / 有 panic / 自检失败 → exit 1。

---

## 三、P2

- **UEFI 下 canary 误报**：`STACK OVERFLOW DETECTED! canary=0x0` —— canary 只由
  Multiboot 入口写入，0 表示"未初始化"。改为 0 时静默种植，仅真不匹配才报。
- **syscall 口径**：README/docs 统一为「192 个 dispatch case / 183 个编号」，并在
  `docs/api.md` 增加 8 个与 Linux ABI 冲突的编号清单（34/46/47/256/319/320/325）。
- **tmpfs 表述**：`completion_status #15` 的"复用 RamFS"更正为独立实现（628 行）。
- **收包复杂度**：LIMITATIONS / completion_status 的"O(n) 扫描"更正为 O(1) 自由链表。
- **自检计数**：`#32` 的"单核 196"更正为 206（多核 208）。

---

## 四、未修（如实列出）

| 项 | 原因 |
|---|---|
| pipe `retired_ring` 生命周期 / `pipe.c:454` | 需要 ring 引用计数改造，属结构性问题 |
| futex FUTEX_WAIT 丢失唤醒 | 需要入队后重读 uaddr + 唤醒协议改造，缺 pthread 测试夹具 |
| AF_UNIX 关闭路径锁序（AB-BA） | 需要统一地址序加锁，回归面覆盖 socket 全生命周期 |
| TCP RST 序列号校验 | 需要 RFC 5961 窗口判定与测试用例 |
| 全库 40+ 假实现（sendfile/getpeername/arch_prctl/capget…） | 逐项补齐属功能开发，不在本轮修复范围 |
| ext2 根 / squashfs / 模块投递（initrd） | 属于"最后一公里"集成，需要新的镜像装载通路 |
| GUI 输入桥接（drm_input_*）、KGDB RSP、ACPI _S5 调用 | 接线缺失，需逐子系统验收 |
| mb1_mmap_entry packed、map_huge_page_2mb 逐页 shootdown 等 | 静态缺陷，当前引导路径不触发；单独排期 |

> 说明：报告中的静态清单（约 22 项 P0/P1）本轮只选取了**能用 QEMU 复现或用现有
> 测试夹具验证**的部分。其余条目没有对应的运行验证手段，硬改会增加回归风险，
> 因此保留并在此列明，而不是在 CHANGELOG 里声称已修。
