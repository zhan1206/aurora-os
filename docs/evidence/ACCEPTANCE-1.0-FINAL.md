# 1.0 验收遗留项修复与全量复跑（v4.9.2）

**范围**：第三方 2026-11-21 全量验收报告（`docs/evidence/ACCEPTANCE-1.0-CONSOLIDATED.md`）
留下的全部未通过项（S10）、部分项（M8 16bpp）、已知限制（P2-1）与未复跑项（L6/L7）。

**方法**：先复现、再用内核诊断计数器 / QMP RIP 采样 / gdb / 串口原始字节定位到机制，
然后改内核或驱动；每一项都有可复跑的脚本，脚本本身不掩盖问题（S10 固定 `-smp 1`）。

**版本**：`v4.9.1`（第三方报告基线，commit `4c1b9d8`）→ **`v4.9.2`**（本文）。

---

## 1. 判定矩阵（v4.9.2 复跑）

| 项 | 第三方判定 | v4.9.2 判定 | 复跑命令 | 关键证据 |
|---|---|---|---|---|
| S1 GUI 鼠标 | 通过 | **通过** | `scripts/verify_s1_gui_mouse.sh` | 22 项：光标位图定位、点击聚焦、z-order、标题栏激活像素、2 条 drm-input 自检；UEFI `307/307` |
| S2 KGDB | 修复后通过 | **通过** | `scripts/verify_s2_kgdb.sh` | gdb 15.1 attach/断点/stepi/continue/detach + 迟到 attach；含/不含 `kgdb` 两次启动均 `306/306` |
| S3 IPv6 | 修复后通过 | **通过** | `scripts/verify_s3_ipv6.sh` | `ping6 ::1` 4/4；BIOS `306`、UEFI `307`；命令表 50 条 |
| S4 模块投递 | 修复后通过 | **通过** | `scripts/verify_s4_modules.sh` | `mod load /mod_hello.ko` 成功、`mod list` LIVE、篡改/未签名 fail-closed |
| S5 ext2 根 | 通过 | **通过** | `scripts/verify_s5_ext2_root.sh` | `root=ext2` 挂载 `/`、`/etc/hostname` 串口 shell 读出；默认 ramfs 不回归 |
| S6 squashfs | 通过 | **通过** | `scripts/verify_s6_squashfs.sh` | MB2 `module2` → `squashfs0` → `/squashfs`，内核与用户态 `cat` 双读一致 |
| S7 时区 | 通过 | **通过** | `scripts/verify_s7_timezone.sh` | `date` = `2026-11-21 22:53:43 CST (UTC+08:00)`，`date -u` = `14:53:42 UTC`，差 28800 s |
| S8 文档口径 | 通过 | **通过** | `make doc-check` | 见 §3；四个启动配置的真实横幅全部对上 |
| S9 `/proc/efi` | 通过 | **通过** | `scripts/verify_s9_proc_efi.sh` | BIOS `mode=off`；UEFI `mode=virtual regions=4 set_virtual=0x0`；用户态 `exec cat` 可读 |
| **S10 两套 shell** | **未通过（P0-2）** | **通过** | `scripts/verify_s10_ushell.sh` | `-smp 1` 下 25/25 PASS；见 §2.1 |
| M1–M7 | 通过 | **通过** | `scripts/verify_m1_m5.sh`、`verify_m6_fat32.sh`、`verify_m7_block.sh` | MSTRESS ALL OK；FAT32 200 MiB 断电 + fsck + 重启读回；virtio-blk/NVMe 写读回持久 |
| **M8 24bpp/16bpp** | **部分（16bpp 未达成）** | **通过** | `scripts/verify_m8_fb24.sh`、`scripts/verify_m8_fb16.sh` | 24bpp：GRUB/VBE 真实扫描 + 截图；16bpp：内核 DISPI RGB565 + 5-6-5 量化截图证据；见 §2.3 |
| M9 运行时区 >1 GiB | 通过 | **通过** | `scripts/verify_m9_rt_4g.sh` | `-m 4G` 下运行时服务可用、自检全过 |
| M10 超时与抖动 | 通过 | **通过** | `scripts/verify_m10_ci.sh` | 10/10 连续全绿 |
| L1 KASLR | 通过 | **通过** | 启动日志 + `kaslr_selftest` | `KASLR: applied — slide=…, 468 relocations, 0 skipped` |
| L2 USB 存储 | 通过 | **通过** | `scripts/verify_l2_usb_storage.sh` | 10/10：INQUIRY / CAPACITY / READ(10) / `/dev/sd0` / FAT32 挂载 / 嵌套文件逐字节一致 |
| L5 Secure Boot | 通过 | **通过** | `scripts/verify_l5_secureboot.sh` | 签名 loader 被接受 → 未签名被拒 → dbx 撤销后也被拒 |
| **L6 网络压测** | 本轮未复跑 | **通过** | `scripts/verify_l6_network.sh` | 四段全过：吞吐 0.097 MiB/s、RTT p95 171 ms、4 连接 38.7 rt/s、UDP 400/400 |
| **L7 断电注入** | 本轮未复跑 | **通过** | `scripts/verify_l7_powerloss.sh` | ext2 断电 + fsck 无 fatal、`/etc/hostname` 存活；FAT32 断电 + fsck、`README.TXT` 可枚举；注入损坏（孤儿簇 + 交叉链接）被检测并修复 |
| L8 pthread | 通过 | **通过** | `scripts/verify_l8_pthread.sh` | create/join/TLS/mutex/cancel + 线程退出隔离 |

---

## 2. 修复的三个真实缺陷

### 2.1 P0-2：单核下用户态 shell 收不到输入

**现象**（复现）：`scripts/verify_s10_ushell.sh`（脚本固定 `-smp 1`）进入 `user$` 后，
`help`/`df`/`free`/`uname` 全部无输出，连键入回显都没有；把脚本改成 `-smp 2` 则全通。

**定位**（不是按报告的建议改）：

- 临时诊断计数器：`exec /shell` 之后 idle 循环迭代数、`console_poll_serial()` 调用数与
  收字节数 **全部冻结**；`current` 是 guest 内 echo server 任务（pid 4），状态 RUNNING。
- QMP 每 70 ms 采样 `info registers`，40 次采样的 RIP **全部**落在 `net.c`/`sched.c`，
  CS=0x8（内核态），一次用户态样本都没有。
- 结论：终端输入只由 idle 循环里的 `console_poll_serial()` 读取；guest 内 echo server 是
  `net_poll()+schedule()` 忙循环，单核下 `schedule()` 的 M3「保持当前任务」捷径
  （`idle_tasks[1] == NULL` 且无其它可运行任务）让它永不交还 CPU。`-smp 2` 能过，
  只是因为 AP 的 idle 在轮询 COM1。

**修复**（两处独立缺陷）：

1. **输入不再依赖调度**（`kernel/irq.c`、`kernel/print.c`、`kernel/include/print.h`）：
   IRQ4 → 向量 0x24 装门；`console_serial_irq_init()` 经 I/O APIC 路由（无 APIC 时走
   8259 解除屏蔽）并打开 16550 `IER bit0`；中断处理把 FIFO 直接灌进与 PS/2 键盘同一条
   行编辑缓冲，并用 `perf_irq_inc(0x24,"serial")` 计数（`/proc/interrupts` 可见，
   是"真的走了中断"而不是又靠轮询的证据）。
2. **忙任务不能饿死轮询器**（`kernel/sched.c`、`kernel/sched.h`、`kernel/main.c`）：
   单核捷径加每 CPU 预算 `SCHED_SHORTCUT_BUDGET=64`，用尽即把 CPU 交给 idle 一轮；
   idle 循环改为**先跑完全部轮询器再 `schedule()`**（原先反了：有其它可运行任务时
   交还 CPU 会被立刻抢回，轮询器永远执行不到）；`sched_note_poll_run()` 归还预算。

**验证**：

```
console: COM1 RX interrupt IRQ4 routed via I/O APIC (vector 0x24)
RESULT: PASS (userspace shell round trip: help/pwd/mkdir/ls/cp/cat/mv/rm/rmdir/ps/bg/kill/df/free/uname/exit; 11/11 required commands; ushell commands: 32; kernel shell commands: 45)
```

"真的走了中断"而不是又靠轮询，可以直接从内核自己的计数看到——串口终端敲一个命令后
`cat /proc/interrupts`：

```
guest@aurora:/$ cat /proc/interrupts
           CPU0
  32: timer               1276
  36: serial              26
```

向量 0x24（= 十进制 36）就是 COM1 RX；26 次投递对应登录/命令行输入的每一个字节。

`-smp 2` / `-smp 4` 回归：`All Tests Passed (302 executed, 302 recorded, 0 failed)`（当轮基线）。

### 2.2 P2-1：guest 内 TCP 回环（`connect(127.0.0.1:7)` = -111）

**机制**：`tcp_bind()` 自 v4.5.2 起把监听套接字钉在第一个非回环接口地址（10.0.2.15）；
accept 出的新连接又照抄 listener 的 `local_ip`。于是 `connect(127.0.0.1:7)` 的三向握手
能完成（SYN/SYN-ACK 都走 loopback），但客户端最后一个 ACK 的目的地址是 127.0.0.1，
`tcp_find_by_addr()` 匹配不到"自称 10.0.2.15"的服务端套接字，落到"无此连接"分支回 RST，
`sys_connect()` 看到 CLOSED 就返回 `ECONNREFUSED`。宿主经 hostfwd 访问同一服务当然正常——
所以症状看起来像回环设备坏了，实际是地址记账错了。

**修复**（`kernel/net/net.c`）：

- `tcp_bind()` 回到 POSIX `INADDR_ANY`（0.0.0.0），通配监听器可通过任意本机地址到达；
- accept 出的连接绑定 **SYN 的目的地址**（通配监听器由此得知对端访问的是哪个本机地址）；
- `tcp_find_by_addr()` 增加通配回退，地址未知时建立的连接仍能收到后续报文。

**回归测试**（新增自检 `tcp_loopback_selftest()`，6 项，全走真实路径
`ip_send()` → loopback netdev → `ipv4_input()` → `tcp_rx()`，没有注入捷径）：

```
[PASS] P2-1: bind+listen accepts any local address (INADDR_ANY)
[PASS] P2-1: guest TCP loopback handshake to 127.0.0.1
[PASS] P2-1: accepted socket is bound to the reached address (127.0.0.1:port)
[PASS] P2-1: server sees the loopback peer (127.0.0.1:ephemeral)
[PASS] P2-1: client bytes arrive intact at the loopback server
[PASS] P2-1: loopback echo returns to the client intact
```

**负例对照**：把 accept 那行改回 `listener->local_ip` 重新构建启动，
`Selftest FAILED: 306 executed, 305 passed, 1 failed`
（`[FAIL] P2-1: accepted socket is bound to the reached address`）——证明这条断言真的
能抓到回归，不是恒真。

### 2.3 M8：16bpp 端到端（像素层断言 → 真实 RGB565 扫描输出）

**两个真实缺陷**：

1. `kernel/main.c` 把 Multiboot2 帧缓冲标签的 `type 1`（"RGB，带真实通道掩码"）当成
   GOP 的 `pixel_format` 枚举（`1 == PixelBlueGreenRedReserved`）传给 `fb_format_init()`，
   后者据此把固件给的真实掩码改写成固定 8:8:8 布局。24bpp 下两种布局恰好一致（所以
   24bpp 一直正常），16bpp 下 8 位通道放不进 16 位 → `fb_format_valid()` 拒绝描述符 →
   `console_init_fb()` 静默退回 VGA 文本控制台 → 16bpp 图形模式下截图全黑。
   现在按 `FB_PIXEL_BITMASK` 使用固件给的真实掩码。
2. 像素格式属于显示控制器，而不是 loader：新增 `kernel/vbe.c` + `kernel/vbe.h`，
   通过 Bochs VBE DISPI 寄存器（0x1CE/0x1CF）由内核自己编程 1024x768 RGB565 并回读校验；
   内核命令行 `vbe16` 启用（默认仍用 GRUB 给的模式，GUI/截图类验收的固定像素坐标不受影响）。

**验证**（新增 `scripts/verify_m8_fb16.sh`，QMP 截图 + 逐像素判定）：

```
vbe: DISPI mode 1024x768x16 programmed (pitch=2048, RGB565 R5@11 G6@5 B5@0)
console: framebuffer 1024x768 16bpp pitch=2048 fmt=2 (R5@11 G6@5 B5@0), 128x48 text cells
[PASS] scanout is 1024x768 (the DISPI mode really took effect)
[PASS] scanout is not blank (31038 lit pixels, 5 colours)
[PASS] 16bpp quantisation present: light grey 0xAAAAAA -> #adaaad (29179 px)
[PASS] 16bpp quantisation present: dark grey 0x555555 -> #525552 (1224 px)
[PASS] 16bpp quantisation present: yellow 0xFFFF55 -> #ffff52 (397 px)
[PASS] 16bpp quantisation present: brown 0xAA5500 -> #ad5500 (238 px)
[PASS] absent: unquantised 0xAAAAAA (would mean an 8-bit scanout)
[PASS] absent: unquantised 0xFFFF55 (would mean an 8-bit scanout)
[PASS] absent: channel-swapped brown (B/R order wrong)
[PASS] absent: channel-swapped light grey
[PASS] 40 text bands, first deltas [16, 16, 16, 16, 16, 16, 16, 16] (glyph cell is 16 px)
RESULT: PASS
```

这些数值只可能来自真实 16bpp 表面：`0xAAAAAA` 经 RGB565 量化必然是
`(R5=B5=0xAD, G6=0xAA) = #adaaad`；8 位通路会原样输出 `0xAAAAAA`，通道对调则会出现
`0x00A5AA` 一类的值。修复前同一启动配置的截图是 1024x768 全黑（1 种颜色）。

### 2.4 顺带修掉的验收工具缺陷

`scripts/verify_l2_usb_storage.sh` 无条件拼 `"$ACCEL,thread=multi"`；QEMU 8.2 的 KVM
不接受 `thread=multi`（`Property 'kvm-accel.thread' not found`），于是
`AURORA_ACCEL=kvm` 时脚本在启动阶段就失败并报出 11 个假 FAIL。改为按加速器取值
（tcg → `tcg,thread=multi`，kvm → `kvm`）后 L2 10/10 通过。

---

## 3. 全量复跑（v4.9.2）

```
cd /mnt/d/自制操作系统
make -j16 WERROR=1 && make uefi && make iso && make disk && make modules
AURORA_ACCEL=kvm bash scripts/verify_s1_gui_mouse.sh      # PASS 22 项
AURORA_ACCEL=kvm bash scripts/verify_s2_kgdb.sh           # PASS
AURORA_ACCEL=kvm bash scripts/verify_s3_ipv6.sh           # PASS
AURORA_ACCEL=kvm bash scripts/verify_s4_modules.sh        # PASS
AURORA_ACCEL=kvm bash scripts/verify_s5_ext2_root.sh      # PASS
AURORA_ACCEL=kvm bash scripts/verify_s6_squashfs.sh       # PASS
AURORA_ACCEL=kvm bash scripts/verify_s7_timezone.sh       # PASS
AURORA_ACCEL=kvm make doc-check                           # PASS（见下）
AURORA_ACCEL=kvm bash scripts/verify_s9_proc_efi.sh       # PASS
AURORA_ACCEL=kvm bash scripts/verify_s10_ushell.sh        # PASS（-smp 1，25/25）
AURORA_ACCEL=kvm bash scripts/verify_m1_m5.sh             # PASS
AURORA_ACCEL=kvm bash scripts/verify_m6_fat32.sh          # PASS
AURORA_ACCEL=kvm bash scripts/verify_m7_block.sh          # PASS
AURORA_ACCEL=kvm bash scripts/verify_m8_fb24.sh           # PASS
AURORA_ACCEL=kvm bash scripts/verify_m8_fb16.sh           # PASS
AURORA_ACCEL=kvm bash scripts/verify_m9_rt_4g.sh          # PASS
AURORA_ACCEL=kvm bash scripts/verify_m10_ci.sh            # PASS 10/10
AURORA_ACCEL=kvm bash scripts/verify_l2_usb_storage.sh    # PASS 10/10
AURORA_ACCEL=kvm bash scripts/verify_l5_secureboot.sh     # PASS
AURORA_ACCEL=kvm bash scripts/verify_l6_network.sh        # PASS
bash scripts/verify_l7_powerloss.sh                       # PASS（A/B/C 三段）
AURORA_ACCEL=kvm bash scripts/verify_l8_pthread.sh        # PASS
```

**自检规模**（`make doc-check` 从构建产物反查）：

| 配置 | 第三方基线 | v4.9.2 |
|---|---|---|
| BIOS `-smp 1` | 300 | **306** |
| BIOS `-smp 4` | 302 | **308** |
| UEFI `-smp 1` | 301 | **307** |
| UEFI `-smp 4` | 303 | **309** |

增量 = P2-1 的 6 项回环自检（两种架构、两种 CPU 数各 +6）。

**仓库门禁**（全部 PASS）：`make check-eol`（无 CR）、`scripts/check_nested_comments.sh`
（211 文件）、`scripts/check_header_includes.sh`、`scripts/check_static_vs_header.sh`、
`scripts/audit_changelog.sh`（version.h / CHANGELOG / README 徽章均为 v4.9.2）、
`scripts/audit_self_developed.sh`（未发现第三方代码引用）。

---

## 4. 仍然成立的限制（诚实清单）

1. **UEFI 只有固件给的模式**：GOP 由固件决定（OVMF 只给 32bpp），内核的 VBE 模式切换
   仅存在于 BIOS/VBE 路径；16bpp 的证明是 QEMU stdvga 的 DISPI，未在实体 VBE 显卡上验证。
2. **实体机未验证**：全部数据来自 QEMU（KVM/TCG）+ OVMF。
3. **L6 吞吐仍低**：0.097 MiB/s、RTT p95 171 ms——这是"每次调度/中断一个时钟节拍"
   的现有轮询式网络栈特性（见 `docs/evidence/L6-notes.md`），本次只验证框架与基线，未优化。
4. **S10 修复后的输入依赖中断**：若目标机 COM1 无 IRQ4 路由且没有 APIC/8259 可用路径，
   会退回到 idle 轮询（仍可用，但忙任务下响应会变差）。
5. `LIMITATIONS.md` 中其余项（M4 无 CLONE_VM 的 pthread 级压力、L8 的 `__thread`/`CLONE_FILES`
   等）本轮未改，仍然成立。

---

## 5. 本轮提交

| commit | 内容 |
|---|---|
| `04eb867` | `fix(console)`: COM1 RX 中断 + 单核轮询预算（P0-2 / S10） |
| `d1eccb4` | `fix(net)`: INADDR_ANY bind + accept 绑定到达地址 + 回环自检（P2-1） |
| `331ac85` | `feat(fb)`: Bochs VBE DISPI 16bpp + MB2 掩码修复 + `verify_m8_fb16.sh`（M8） |
| `fa91c21` | 文档口径（README/LIMITATIONS/CHANGELOG/backlog/S10 证据/本文档）、L2 加速器修复、`/proc/interrupts` 串口计数 |
