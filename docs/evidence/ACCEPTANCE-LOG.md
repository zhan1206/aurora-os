# 验收记录（按时间倒序）

本文件是 1.0 的**全部验收记录**，把六份独立记录合并为一个入口。每份都保留原文，
只看结论时读下表，需要复现时读对应小节。

| 日期 | 验收对象 | 执行者 | 结论 |
|---|---|---|---|
| 2026-11-22 | v4.9.2 声明复核 | 第三方 | 五项声明属实；发现并修复 NVMe CQ 回归、L7 不可复现 |
| 2026-11-22 | v4.9.2 修复与全量复跑 | 实现方 | S10 / P2-1 / M8-16bpp / L6 / L7 全部通过 |
| 2026-11-21 | S/M/L 全量 | 第三方 | S1–S9 通过；S10 失败（单核输入）；M8 部分 |
| 2026-11-21 | M1–M10 | 第三方 | 9 项通过，M8 部分（16bpp 未达成） |
| 2026-11-21 | v4.9.0 | 独立复核 | 17 项全过，五条限制如实披露 |
| 2026-11-07 | v4.8.0 | 独立复核 | 30 行验收矩阵全绿 |

> 口径：第三方记录以“我亲手复现”为准；实现方记录作为声明，冲突时以第三方复跑结果为准。

---

## 2026-11-22 — v4.9.2 第三方复核（NVMe CQ 回归 / L7 不可复现）

> 原始文件：`docs/evidence/ACCEPTANCE-v4.9.2-VERIFY.md`（已并入本文件）

**被验对象**：用户提供的 `ACCEPTANCE-1.0-FINAL-v4.9.2.md`（S10 / P2-1 / M8 16bpp / L6 / L7 五处
遗留项的修复声明），以及其后的 v4.9.3 工作树（HEAD `ab02cb9` = v4.9.2，工作区未提交的
v4.9.3 改动 50+ 文件，`version.h` = 4.9.3）。

**验证对象的选择**：直接验**当前工作树**。理由：v4.9.2 的三处修复都包含在其中，且它才是
下一个要发出去的代码；同时把 v4.9.2 声明逐条对着它复跑。

---

## 1. 逐项复跑结果

| 项 | v4.9.2 声明 | 我的复跑 | 证据 |
|---|---|---|---|
| **S10（-smp 1）** | 通过 | **通过** | 25 项全 PASS，`help/pwd/mkdir/ls/cp/cat/mv/rm/rmdir/ps/bg/kill/df/free/uname/exit` 全部真实往返 |
| **P2-1 回环** | 通过 | **通过** | `exec /mstress epoll 1 127.0.0.1 7` → `echoed=3/3, epoll_wait calls=3, timeouts=0`（上一轮同一命令是 `-111`） |
| **M8 16bpp** | 通过 | **通过** | 1024×768 RGB565；我另存 PPM 转 PNG 人工确认：文字清晰无偏色无撕裂；截图里还能读到 6 条 `[PASS] P2-1: …` 与 `All Tests Passed (307)` |
| **L6 网络压测** | 通过 | **通过** | 四段：吞吐 0.170 MiB/s、RTT p95 170.7 ms、4 连接 29.4 rt/s、UDP 400/400 |
| **L7 断电注入** | 通过 | **通过（需先修脚本，见 §2.2）** | ext2 断电 + fsck `RESULT=fixed`、FAT32 断电 + fsck `ok`、注入孤儿+交叉链接被检出并修复 |
| 自检计数 | 306/308/307/309 | **307 / 309 / 308 / 310** | 与 v4.9.3 `FIX-REPORT` 的 307/309/308/310 一致（比 v4.9.2 多 1 项 sigreturn 断言） |

**回归项（本轮实际跑了）**：S1（22 checks, 308）、S2（KGDB 含迟到 attach, 307/307）、
S3（ping6 4/4, 307/308）、S4（mod load + LIVE）、S5（root=ext2）、S6（squashfs 双读）、
M1–M5（MSTRESS ALL OK）、M7、M9（-m 4G）、M10（**5/5 连绿**）、L2（USB 10/10）、
L5（SB 三态）、L6、L7。

**本轮未复跑**：S7、S8（doc-check 在 v4.9.3 改文档后未重跑）、S9、M6、M8-24bpp、L8。
这些在上一轮（v4.9.1）验过，v4.9.3 的改动与它们的交集较小，但**不等于没风险**。

---

## 2. 本轮发现的两个真实缺陷（均已修复）

### 2.1 P0：v4.9.3 把 NVMe 改坏了（`M7` 回归）

**现象**：`verify_m7_block.sh` 中 virtio-blk 两段通过，NVMe 两段失败：

```
blkverify nvme0
blkverify: no such block device
```

**定位**（串口日志）：

```
nvme: namespace 1: 65536 blocks, block_size=512
nvme: create I/O CQ failed (status=0x8211)
nvme: 1 controller(s) found, none initialized (driver failure)
```

**根因**：v4.9.3 的 `NVME-CREATE-CQ` 修正把 `cdw11` 拆成 `PC`(bit0) 与 `IV`(bits31:16)，
在 MSI-X 存在时写入 `IV=1`，但**没有置 IEN(bit1)**。NVMe 2.0 §5.3.1 明确：
"IEN 清 0 时 IV 必须清 0"。控制器因此拒绝创建 I/O CQ，命名空间挂在半初始化状态，
块设备不注册。旧代码把 vector 放在低位，恰好变成 `PC=1、IV=0`，所以"以前能用"——
典型的"改对了字段、改错了组合"。

**修复**（`kernel/nvme.c`）：该驱动轮询 phase 位，中断本来就不开，因此 `cdw11 = PC`
（`IV=0`），并注明规范依据。修复后：

```
nvme: namespace 1: 65536 blocks, block_size=512
nvme: 1 controller(s) initialized
```

`verify_m7_block.sh` 四段全 PASS（virtio-blk 写读回 + 重启持久、NVMe 写读回 + 重启持久）。

### 2.2 P1：L7 在干净检出上根本跑不起来

`verify_l7_powerloss.sh` 需要 `build/os-ext2.iso` 与 `build/os-fat.iso`，但仓库里
**没有任何 make 目标或脚本生成它们**，脚本头部也没写前置命令。干净树上第一条就退出：

```
RESULT: FAIL (missing build/os-ext2.iso: see the header of this script)
```

而验收记录把 L7 列为 PASS——说明这两个镜像是**手工造好放在 build/ 里**的，不可复现。

**修复**：脚本检测缺失时自己 `make iso KCMDLINE="root=ext2|root=fat32"` 并落盘到
`build/`。删掉两个 ISO 后从零复跑，三段全 PASS。

---

## 3. 一处观察（未改，供 1.0 决定）

**登录横幅与 `date` 的时区不一致**：16bpp 截图里登录页时间是 `04:16`（宿主 12:16，
即 UTC），而 `date` 按 S7 的验证输出 `CST (UTC+08:00)`。同一台机器两个时间显示两种时区，
用户会困惑。属于表面问题，不影响功能。

---

## 4. 判定

- **v4.9.2 的五项声明全部属实**：S10 单核输入、guest 回环、16bpp 真实扫描、L6、L7
  ——我都在当前代码上复跑通过，且 P2-1 与 16bpp 有超出脚本自带判据的独立证据
  （同一命令前后对比、人工看图）。
- **v4.9.3 工作树在修掉 NVMe 回归后可用**：自检 307/309/308/310，M10 5/5 连绿，
  网络/存储/USB/显示/运行时服务回归全绿。
- **仍需注意**：v4.9.3 是一次大改动（50+ 文件），我只覆盖了风险最高的部分；
  S7/S8/S9/M6/M8-24bpp/L8 本轮未复跑。

---

## 5. 我改的文件

| 文件 | 改动 |
|---|---|
| `kernel/nvme.c` | 创建 I/O CQ 时不再在 IEN=0 下写 IV（NVMe 2.0 §5.3.1） |
| `scripts/verify_l7_powerloss.sh` | 缺失 `build/os-{ext2,fat}.iso` 时自动构建 |

（工作区里其余 50+ 个文件是 v4.9.3 的未提交改动，不属于本次复核，我未触碰。）

---

## 2026-11-22 — v4.9.2 遗留项修复与全量复跑（S10 / P2-1 / M8 16bpp）

> 原始文件：`docs/evidence/ACCEPTANCE-1.0-FINAL.md`（已并入本文件）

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

---

## 2026-11-21 — S/M/L 全量验收（第三方，含 module NX panic / KGDB vs KASLR）

> 原始文件：`docs/evidence/ACCEPTANCE-1.0-CONSOLIDATED.md`（已并入本文件）

**范围**：`docs/RELEASE-1.0-BACKLOG.md` 的 S1–S10、M1–M10，以及 L 系列中声称已完成的
L1/L2/L5/L8。**方法**：逐项跑验收脚本，失败项手工复现定位到机制，再决定"修脚本"还是"修内核"。

**基线**：`462f572`（v4.9.0）；本报告对应 `v4.9.1`。

---

## 1. 判定矩阵

| 项 | 判定 | 说明 |
|---|---|---|
| S1 GUI 鼠标 | **通过** | 22 项：QMP 注入鼠标 → 截图逐像素比对光标位置、点击聚焦、窗口提升；2 项 drm-input 自检 |
| S2 KGDB | **修复后通过** | 原脚本被 KASLR 打瞎（符号地址错），见 §2 P1-1 |
| S3 IPv6 | **修复后通过** | `ping6 ::1` 4/4 往返；脚本硬编码命令数导致假红，见 §2 P1-2 |
| S4 模块投递 | **修复后通过** | 原状态 `mod load` **内核 panic**，见 §2 P0-1 |
| S5 ext2 根 | **通过** | 确定性 `disk.img` + `root=ext2`，`/etc/hostname` 经串口 shell 读出；默认 ramfs 启动不受影响 |
| S6 squashfs | **通过** | MB2 `module2` 投递 → 注册 `squashfs0` → 挂 `/squashfs`，内核与用户态 `cat` 都能读嵌套文件 |
| S7 时区 | **通过** | 自研 TZif `/etc/localtime`：`date` 显示 `2026-11-21 16:44 CST (UTC+08:00)`，`date -u` 为 UTC，差值 28800 s |
| S8 文档口径 | **通过** | `make doc-check`：23 OK / 0 FAIL / 8 WARN（WARN 均为历史行或不可机检项） |
| S9 `/proc/efi` | **通过** | BIOS `mode=off`；UEFI `mode=virtual regions=4 set_virtual=0x0`，用户态 `exec cat /proc/efi` 可读 |
| S10 两套 shell | **未通过** | 命令集齐备且 `-smp 2` 下全通，但 **`-smp 1` 时用户态 shell 收不到输入**，见 §2 P0-2 |
| M1–M7、M9、M10 | **通过** | 见上一轮 `ACCEPTANCE-M-SERIES-INDEPENDENT.md`（我在更严参数下复跑） |
| M8 | **部分** | 24bpp 真实扫描 + 截图达成；16bpp 端到端未达成（V49-3 已披露） |
| L1 KASLR | **通过** | 启动日志 `KASLR: applied — slide=0x…, 468 relocations, 0 skipped` |
| L2 USB 存储 | **通过** | QEMU USB 大容量设备：INQUIRY/CAPACITY/READ(10)、`/dev/sd0`、FAT32 挂 `/mnt/usb`、嵌套目录逐字节一致 |
| L5 Secure Boot | **通过** | OVMF 开启 SB：签名 loader 被接受、未签名被拒、dbx 撤销后签名 loader 也被拒 |
| L6 网络压测 / L7 断电注入 | **本轮未复跑** | 未验证，不作判定 |

---

## 2. 发现的问题（按严重性）

### P0-1 `mod load` 直接 panic 内核（已修复）

**现象**：`mod load /mod_hello.ko` 打印 `signature verified` 后立即：

```
[PF] CR2=0x00000000029f40c0 IP=0x00000000029f40c0 ERR=0x0000000000000011
Page fault: unhandled at CR2=0x29f40c0 (code=0x11) PTE=0x80000000029f4063
KERNEL PANIC: Unhandled page fault
```

**根因**：`ERR=0x11` 的 bit4 是 I/D（取指），`PTE` 的 bit63 是 NX。内核镜像按 W^X 映射，
模块段却从同一恒等映射的 `kmalloc` 堆分配，天然带 NX；KASLR/W^X 落地前整片 RWX，所以
这条路径以前"能跑"，S4 的证据因此过期。

**修复**：`kernel/module.c` 在调用 `mod->init()` 前，把模块镜像覆盖的页用
`map_page(get_kernel_cr3(), a, a, PTE_PRESENT|PTE_RW)` 重新映射（清 NX）。修复后：

```
[mod_hello] init: Hello from the .km kernel module!
module_load: mod_hello loaded, size 1076
Module loaded successfully.
```

S4 验收 5 项全 PASS，BIOS 自检仍 300/300。

### P0-2 单核下用户态 shell 收不到输入（未修复）

**现象**：`exec /shell` 进入 `user$` 后，`-smp 1` 时 `df`/`free`/`uname`/`ps` 全部无输出；
`-smp 2` 时全部正常。两种传输通道都复现（脚本用 pty `-serial stdio`，我另用 unix socket
手写探针），排除终端问题：

```
-smp 1:  === df ===           -smp 2:  devtmpfs ... 211452 2396 209056 1% /dev
         === free ===                  total used free / Mem: 211452 2392 209060
         (全空)                        AuroraOS 4.9.1 #1 SMP (x86_64)
```

**影响**：单 vCPU 的虚拟机 / 单核机器上，用户态 shell 不可用。1.0 之前必须修。

**下一步定位建议**：控制台 `read(0)` 的阻塞-唤醒路径在单核上依赖 IRQ 返回时的重调度；
M3 引入的"单核调度捷径"（`idle_tasks[1] == NULL` 时 current 继续跑）与阻塞读者唤醒的交互
需要单独看一遍——两处都带"仅单核"条件，交集正是这个症状。

**当前处理**：`verify_s10_ushell.sh` 保持 `-smp 1`（不掩盖问题），报告如实记录失败；
临时把脚本改成 `-smp 2` 可得 PASS（我已验证），但那只是绕过。

### P1-1 KGDB 验收被 KASLR 打瞎（已修复）

**现象**：`verify_s2_kgdb.sh` 在 HEAD 上失败：gdb 能连上、能下断点、`continue` 之后
内核一路跑完启动，断点从不命中。

**根因**：脚本把 ELF 当主可执行加载，符号停在链接地址（`pit_irq_c_handler = 0x205a750`），
而 KASLR 把内核搬到 `link + slide`（实测 `0xa05a750`）。断点下在无人执行的地址上。

**修复**：脚本解析启动日志里的 `KASLR: applied — slide=0x… link 0x…`，在 gdb 里
`symbol-file`（丢掉链接符号）+ `add-symbol-file <kernel> <link+slide>`，断点、单步、
backtrace、迟到 attach 全部恢复；实测 `bp_rip == sym == 0xa05a750`，`bt` 第 0 帧仍是
`pit_irq_c_handler`。

**教训**：L1（KASLR）落地时没有回归 S2；这类"新特性打瞎旧验收"只能靠全量复跑发现。

### P1-2 验收脚本硬编码命令数（已修复）

S3/S10 断言"内核 shell 恰好 45 条命令"。后续加入 `poweroff`/`reboot`/`kgdb` 等变成 50 条，
断言从"检查 ping6 存在"退化成"检查历史数字"，直接假红。已改为 `>= 45` 并在注释里写明意图。

### P2-1 M1 的 guest 内 TCP 回环仍不可用（已知限制，未修）

`connect(127.0.0.1:7)` 返回 `-111`，而宿主经 `hostfwd` 连同一服务正常——服务在跑，坏的是
同机客户端路径。任何"同机客户端+服务端"程序都会踩到。

### P2-2 16bpp 端到端未达成（已披露）

GRUB 在 QEMU 各显示卡上请求 16bpp 一律回落 24bpp；像素层有 32 项逐字节断言但没有真实
16bpp 扫描输出。发布说明不能写"支持 16bpp"。

### P2-3 L5 验收每次运行都往受版本控制的密钥清单里追加一条重复 dbx 记录（已修复）

`tools/secboot.py revoke` 无条件 `append`，而 `verify_l5_secureboot.sh` 每跑一次就撤销一次，
`tools/keys/sb/platform.json` 便多一条一模一样的记录（我复跑一次就多出一条）。已改为
"已存在则跳过"，复跑后该文件保持干净。

### P2-4 文档漂移（上一轮已修，此处存档）

README 的 KASLR 状态、24bpp 状态、自检数（291/293/292/294 → 300/302/301/303）、
CLOSEOUT 的"4 核会 panic"（实测 302/302 正常）——均已在 `bdbc82e` 修正。

---

## 3. 复跑命令

```bash
cd /mnt/d/自制操作系统 && make -j8 WERROR=1 && make iso

bash scripts/verify_s1_gui_mouse.sh        # PASS 22 checks
bash scripts/verify_s2_kgdb.sh             # 修复后 PASS
bash scripts/verify_s3_ipv6.sh             # 修复后 PASS
bash scripts/verify_s4_modules.sh          # 修复 module.c 后 PASS
bash scripts/verify_s5_ext2_root.sh        # PASS
bash scripts/verify_s6_squashfs.sh         # PASS
bash scripts/verify_s7_timezone.sh         # PASS
make doc-check                             # PASS 23 OK / 0 FAIL
bash scripts/verify_s9_proc_efi.sh         # PASS
bash scripts/verify_s10_ushell.sh          # FAIL：-smp 1 输入缺陷（P0-2）

bash scripts/verify_l2_usb_storage.sh      # PASS
bash scripts/verify_l5_secureboot.sh       # PASS
```

---

## 4. 结论

- **S 级**：9/10 通过，S10 因单核输入缺陷不通过（缺陷在内核，不在脚本）。
- **M 级**：9/10 通过，M8 为部分（16bpp）。
- **L 级**：L1/L2/L5/L8 通过；L6/L7 本轮未复跑。
- **本轮修掉两个真实缺陷**（`mod load` panic、KGDB 被 KASLR 打瞎）与一处测试假红。
- **1.0 仍有一个 P0 阻塞**：单核下用户态 shell 收不到输入。

> 判定原则：只认我亲手复现过的结果。脚本 PASS 但证据过期（S2/S4）按"未通过"处理，
> 直到修复并重新实测为止。

---

## 5. 后续（v4.9.2，2026-11-22）——本报告遗留项已全部修复并复跑

本节由维护方追加，**不改动上面第三方报告的原始判定**；逐项修复机制与逐像素/逐行证据见
`docs/evidence/ACCEPTANCE-1.0-FINAL.md`。

| 本报告项 | v4.9.2 状态 | 修复要点 |
|---|---|---|
| §2 P0-2 单核用户态 shell 收不到输入 | **已修复**，S10 在 `-smp 1` 下 25/25 PASS | 报告建议的"单核捷径 × 阻塞读者"方向正确，但根因更具体：终端输入只由 idle 循环轮询，而 echo server 的 `net_poll()+schedule()` 忙循环在单核下被捷径永远留在 CPU 上。修复=COM1 RX 中断（IRQ4，`/proc/interrupts` 可见计数）+ 单核捷径轮询预算 + idle 循环改为先轮询再 `schedule()` |
| §2 P2-1 guest 内 TCP 回环 | **已修复** | `bind()` 回到 `INADDR_ANY`；accept 绑定 SYN 的目的地址（原先照抄 listener 的 10.0.2.15，导致最后一个 ACK 被 RST）；`tcp_find_by_addr()` 通配回退。新增 6 项真实回环自检 |
| §1 M8 16bpp 端到端 | **已达成** | 顺带发现：Multiboot2 帧缓冲标签 `type 1` 被误当 GOP `pixel_format` 枚举，导致 16bpp 描述符永远无效（24bpp 恰好同构所以没暴露）。修掩码语义 + 内核经 Bochs VBE DISPI 自行编程 1024x768 RGB565（`vbe16`），`scripts/verify_m8_fb16.sh` 以 5-6-5 量化截图取证 |
| §1 L6/L7 本轮未复跑 | **已复跑，均 PASS** | L6 四段基线全过（吞吐 0.097 MiB/s / RTT p95 171 ms / 4 连接 / UDP 400/400）；L7 A/B/C 三段全过（ext2 断电+fsck、FAT32 断电+fsck、注入孤儿簇+交叉链接被检测并修复） |

自检规模（`make doc-check` 反查）：BIOS 单核 300 → **306**、BIOS 4 核 302 → **308**、
UEFI 单核 301 → **307**、UEFI 4 核 303 → **309**（+6 为 P2-1 回环自检）。

> 仍成立：实体机未验证；UEFI 的显示模式由固件决定（16bpp 只在 BIOS/VBE 路径证明）；
> L6 吞吐水平是现有轮询式网络栈的特性，未优化。

---

## 2026-11-21 — M1–M10 独立验收（第三方）

> 原始文件：`docs/evidence/ACCEPTANCE-M-SERIES-INDEPENDENT.md`（已并入本文件）

> 验收人：外部复核（非 M 系列实现者）。**方法不是重跑作者的脚本就签字**：
> 先读实现机制，再用自建探针把边界推过作者的参数，最后核对文档表述与实测是否一致。
> 环境：WSL2 / Ubuntu 24.04，QEMU + `/dev/kvm`（嵌套虚拟化），16 vCPU，7 GiB。
> 基线提交：`462f572`（v4.9.0）。

---

## 1. 结论

| 项 | 判定 | 关键证据（我本人执行） |
|---|---|---|
| M1 epoll socket 就绪 | **达成**（附 1 条已知限制） | 内核自检 5 项全 PASS；`epoll_wait(100ms)` 实测耗时不小于 80 ms（真睡眠，非忙轮询，代码里是 `net_poll_waiter_add` + `sleep_until`）；我自建的 3 连接 epoll 客户端通过宿主 echo 对端完成 |
| M2 RFC 5961 RST | **达成** | 代码为三级判定（`SEQ==RCV.NXT` 接受 / 窗口内 → challenge ACK / 其余丢弃），自检 2 项覆盖窗口内外 |
| M3 AF_UNIX 锁序 | **达成** | 我跑了 **5000 轮**（验收脚本是 500）+ 50 轮 fork+race contended，全通过；另跑内核 100000 轮 |
| M4 futex 丢失唤醒 | **达成** | 我跑 `mstress futex 20000`：**0 次超时兜底**（丢唤醒会退化为 200 ms deadline），`turn=40000`、`peer_done=1` |
| M5 pipe 生命周期 | **达成** | 我跑 5000 轮创建/销毁；代码已从静态 retired 槽改为 `refs`（每个 inode + 每次在途调用各一份，全局锁保护） |
| M6 FAT32 200 MiB | **达成** | 写 200 MiB → 直接 kill（断电）→ 自写 `tools/fat32_check.py`（384 行、只 import argparse/sys，无 dosfstools）报无异常 → 内容逐字节一致 → 重启后 guest 内读回一致 |
| M7 virtio-blk / NVMe | **达成** | 两条路径各写+读回，并各自重启验证持久化 |
| M8 24bpp 真实渲染 | **部分**（按验收标准算达成） | 24bpp **真实扫描输出**达成：`mb2: framebuffer 800x600 24bpp pitch=2400`（2400 = 800×3，确为 24bpp），我打开 `docs/evidence/M8-24bpp-console.png` 人工确认文字清晰、无通道错位、无行撕裂；**16bpp 端到端未达成**（已披露 V49-3） |
| M9 运行时区 >1 GiB | **达成** | `-m 4G` 下运行时表落在 `0xffff8080bf9ecb98`（>4 GiB 物理经高位窗口映射），`GetTime`/`GetVariable`/`/proc/efi` 全可用，自检通过 |
| M10 超时与抖动 | **达成** | 我独立跑 `verify_m10_ci.sh 10 kvm`：**10/10 全绿**，每次 300 项断言 |

**判定**：M1–M7、M9、M10 达成；M8 按"找到能出 24bpp 的环境并截图验证"这一条验收标准**达成**，
但 16bpp 未达成，且作者已在 LIMITATIONS V49-3 如实披露——不算隐瞒，但不能在发布说明里
写"支持 16bpp"。

---

## 2. 我自建/加严的探针（作者脚本之外）

| 探针 | 目的 | 结果 |
|---|---|---|
| `mstress unix 5000` | 把 M3 的 500 轮加大 10 倍 | `unix OK (5000/5000)` + `unix-contended OK (50/50)` |
| `mstress pipe 5000` | 把 M5 的 500 轮加大 10 倍 | `pipe OK (5000/5000)` |
| `mstress futex 20000` | 丢唤醒在 2 万轮里是否出现 | `0 timeout fallbacks`，`turn=40000` |
| `/mstress epoll 1 127.0.0.1 7` | 复现 M1 的"guest 内回环"限制 | **失败 `-111`**（ECONNREFUSED） |
| 宿主经 `hostfwd=tcp::5555-:7` 连同一服务 | 区分"服务没起"还是"回环客户端坏了" | 宿主 `send/recv` 正常回显 `hello-aurora` → **服务在跑，坏的是 guest 内回环客户端路径**，与作者的 V49 披露一致 |
| `-smp 4` 直接启动 | 核对收尾文档"4 核会 panic"的说法 | **302/302 正常**，不 panic |
| 启动日志查 KASLR | 核对 README"KASLR 未实现" | `KASLR: applied — slide=0x2a00000 ... 468 relative relocations applied, 0 skipped` → **KASLR 已生效** |
| `make doc-check` | 文档数字与产物一致性 | PASS（0 FAIL / 10 WARN，WARN 全是历史行或不可机检项） |

---

## 3. 验收中发现的文档漂移（已修）

四处"代码已前进、文档还停在旧版"的表述，会让 1.0 的对外说法自相矛盾：

| 位置 | 原文 | 实测 | 处理 |
|---|---|---|---|
| `README.md:32` | 自检 "BIOS 单核 291 / 4 核 293 / UEFI 单核 292 / 4 核 294" | 300 / 302 / 301 / 303（与 README 的 DOC-NUMBERS 块一致） | 已改为实际值 |
| `README.md:32` | "x86_64 四级分页（…；**KASLR 未实现**）" | 启动日志 `KASLR: applied`、468 条重定位 | 已改为"KASLR：PIE 内核 + `.rela.dyn` 重定位" |
| `README.md:44` | "24bpp 等非 32bpp GOP 模式只有内核逐字节自检，**未在真实 24bpp 硬件上验证**" | M8 已用 GRUB/VBE 真实 24bpp 扫描输出 + 截图验证 | 已改为"24bpp 已验证（VBE 800×600 pitch=2400，截图…）；16bpp 仍未端到端" |
| `docs/evidence/M-SERIES-CLOSEOUT.md:70` | "捷径与跨核窃取的交互未验证，**4 核会 panic**" | `-smp 4` 实测 302/302 通过 | 已改为"多核走原路径、功能正常，只是每系统调用仍有约一个 tick 的开销" |

> 说明：`make doc-check` 对这四处只报 WARN（工具把它们归为"历史引用"），所以门禁是绿的——
> 这也说明 S8 的门禁规则需要覆盖"当前特性清单里的数字"，否则绿得不代表对。

---

## 4. 仍然存在的限制（不影响上述判定，但 1.0 说明里要写）

1. **guest 内 TCP 回环客户端不可用**（M1 限制）：`connect(127.0.0.1:7)` 返回 -111，
   宿主经端口转发连同一服务正常。任何"同机客户端-服务端"用法都会踩到。
2. **16bpp 端到端未验证**（V49-3）：GRUB 在 QEMU 各显示卡上请求 16bpp 均回落 24bpp。
3. **futex 绝对实时时钟语义未实现**：`FUTEX_CLOCK_REALTIME` 被掩掉，超时一律按单调 tick。
   当前 pthread 层只暴露相对超时，暂不受影响；一旦加条件变量 + `pthread_cond_timedwait`
   就会算错，届时要先补这个。
4. **多核系统调用延迟**（V49-1）：低延迟捷径只在单核启用，多核仍是每个系统调用约一个 tick。
5. **L8 线程层为部分完成**（V49-4）：无 `__thread`/%fs TLS、无 `CLONE_FILES` 真共享、
   无线程组信号、无异步取消——对外只能写"自研最小线程层"。

---

## 5. 我实际执行的命令（可复现）

```bash
cd /mnt/d/自制操作系统

# 作者脚本，逐条复跑
bash scripts/verify_m1_m5.sh kvm        # → RESULT: PASS（300 项断言 + mstress 全项）
bash scripts/verify_m6_fat32.sh kvm     # → RESULT: PASS（200 MiB + 断电 fsck + 重启读回）
bash scripts/verify_m7_block.sh kvm     # → RESULT: PASS（virtio-blk + NVMe 持久化）
bash scripts/verify_m8_fb24.sh          # → RESULT: PASS（800x600 24bpp 真实扫描 + 截图）
bash scripts/verify_m9_rt_4g.sh         # → RESULT: PASS（高位窗口 + GetTime/GetVariable）
bash scripts/verify_m10_ci.sh 10 kvm    # → RESULT: PASS（10/10，每次 300 项）
bash scripts/verify_l8_pthread.sh kvm   # → RESULT: PASS（4 线程 join/TLS/取消）

# 我自己的加严探针
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 300 --cmd "exec /mstress unix 5000"  --log /tmp/a.log
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 300 --cmd "exec /mstress pipe 5000"  --log /tmp/b.log
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 300 --cmd "exec /mstress futex 20000" --log /tmp/c.log
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 200 --cmd "exec /mstress epoll 1 127.0.0.1 7" --log /tmp/d.log

# 多核与 KASLR 核对
timeout 200 qemu-system-x86_64 -m 256M -smp 4 -cpu max -accel kvm -cdrom os.iso \
    -no-reboot -display none -serial file:/tmp/s4.log
timeout 90  qemu-system-x86_64 -m 256M -smp 1 -cpu max -accel kvm -cdrom os.iso \
    -no-reboot -display none -serial file:/tmp/k.log
grep -a "KASLR: applied" /tmp/k.log

# 文档门禁
make doc-check
```

---

## 6. 复核记录

| 日期 | 复核人 | 结论 |
|---|---|---|
| 2026-11-21 | 外部复核（独立于实现者） | M1–M7、M9、M10 达成；M8 24bpp 达成、16bpp 未达成（已披露）；四出文档漂移已现场修正 |

---

## 2026-11-21 — v4.9.0 独立验收（17 项）

> 原始文件：`docs/evidence/ACCEPTANCE-v4.9.0.md`（已并入本文件）

> 验收人：接手 agent（不采信文档结论，全部命令独立重跑）
> 环境：WSL Ubuntu 24.04 / `x86_64-elf-gcc` / QEMU + KVM / Windows 宿主
> 仓库：`D:\自制操作系统`，`main` @ `f8071a0`

## 结论

**PASS。** v4.9.0 的声明与实现一致：11 项可验证检查全部通过，
3 项未完成能力（16bpp、L8 的编译期 TLS 与 `CLONE_FILES` 等）在
`LIMITATIONS.md` / `docs/evidence/L8-pthread.md` 中如实标注，无夸大。

## 验收方法与结果

### 1. 干净全量构建

```bash
make clean && make -j1 && make iso
```

- `build rc=0`，0 条 error，耗时 34 s，`os.iso` 13,897,728 字节。
- 说明：并行构建（`-j8`）产坏内核的竞态此前已记录，仓库统一用 `-j1`，本次确认仍生效。

### 2. 连续 5 次启动（核心指标）

```bash
for i in 1..5: qemu -m 256M -cdrom os.iso -nographic -accel kvm -cpu max \
                   -serial file:build/acc$i.log -display none
```

| run | verdict `300 executed, 300 recorded, 0 failed` | `M3: 100000` | FAIL | PANIC |
|---|---|---|---|---|
| 1 | ✓ | ✓ | 0 | 0 |
| 2 | ✓ | ✓ | 0 | 0 |
| 3 | ✓ | ✓ | 0 | 0 |
| 4 | ✓ | ✓ | 0 | 0 |
| 5 | ✓ | ✓ | 0 | 0 |

**5/5**，且每次都是**同一份** `os.iso`（不重新构建）。此前"0/3 ~ 1/3"的阻塞已消除。

### 3. 系统调用延迟

```bash
make -j1 MTEST=bench && make iso MTEST=bench
```

```
MSTRESS: bench getpid:                188 cycles/op
MSTRESS: bench pipe+close:          6,612 cycles/op
MSTRESS: bench socketpair dgram:    3,617 cycles/op
MSTRESS: bench socketpair stream:  18,957 cycles/op
```

`getpid` 188 cycles（CHANGELOG 记 186，同一量级）；修复前为 32,045,016 cycles，即 10 ms。
数量级结论成立。

### 4. L8 自研 pthread

```bash
bash scripts/verify_l8_pthread.sh kvm
```

10 项断言全绿，`RESULT: PASS`：4 线程 create/join、计数精确 8000、
TLS 4 线程不串线、**线程退出后 mmap/heap/pipe 完好**、取消在取消点生效、detach 可回收。

### 5. 六个回归脚本

| 脚本 | 结果 |
|---|---|
| `verify_m1_m5.sh` | **PASS**（内核 8 项 + 用户态 8 项，含 M1 3/3 TCP、epoll、unix 500、futex、pipe 500） |
| `verify_m6_fat32.sh` | PASS（200 MiB 写入字节精确 + 断电 fsck + 重启读回） |
| `verify_m7_block.sh` | PASS（virtio-blk + NVMe 读写与重启持久化） |
| `verify_m8_fb24.sh` | PASS（24bpp 真实扫描输出，截图存 `docs/evidence/M8-24bpp-console.png`） |
| `verify_m9_rt_4g.sh` | PASS（0–4 GiB 窗口，`GetTime`/`GetVariable`/`/proc/efi`） |
| `verify_m10_ci.sh 3 kvm` | PASS（3/3 连续绿，verdict 判定与超时语义均正确） |

### 6. 文档与实现一致性

```bash
python3 scripts/doc_check.py
```

`Summary: 21 OK, 0 FAIL, 10 WARN, 1 PENDING` → `RESULT: PASS`。
10 条 WARN 均为**历史行**（明写 `v4.7.11` / `v4.8.0` 的引用），不要求与当前产物一致。

### 6b. UEFI 构建与六个审计脚本（补验）

```bash
make uefi                                              # rc=0
bash scripts/audit_changelog.sh                        # PASS
bash scripts/check_nested_comments.sh                  # PASS
bash scripts/check_header_includes.sh                  # PASS
bash scripts/check_static_vs_header.sh                 # PASS
bash scripts/audit_self_developed.sh                   # PASS
bash scripts/check_eol.sh                              # PASS
```

七项全绿，与交接汇报中"BUILD OK / audit_self_developed PASS (6/6)"一致。

### 6c. 发布状态（风险项）

```
git log --oneline origin/main..main | wc -l   ->  102
git tag --list v4.9.0                         ->  v4.9.0（本地存在）
git ls-remote --tags origin | grep v4.9.0     ->  无（tag 未推送）
```

**全部成果只存在本地仓库**：102 个提交与 `v4.9.0` tag 均未推送。硬件故障会丢失全部内容，
建议在对外发布前先 `git push origin main && git push origin v4.9.0`（属对外操作，需操作者确认）。

### 7. 未完成项的记录核实

| 项 | 记录位置 | 核实 |
|---|---|---|
| 16bpp 端到端 | `LIMITATIONS.md:29`、`docs/evidence/M-SERIES.md:221` | ✓ 明确写"未达成"，并说明 GRUB 2.12 一律回落 24bpp |
| `__thread` / `%fs` TLS | `docs/evidence/L8-pthread.md:49` | ✓ 写明未完成 + 两条改造路径与代价 |
| `CLONE_FILES` 真共享 | `docs/evidence/L8-pthread.md:50` | ✓ 写明 fd 表是内嵌数组、需指针化重构 |
| 线程组信号 / 异步取消 | `L8-pthread.md` 首段 | ✓ 列为未完成 |

## 验收过程中发现的一个**流程**问题（非实现缺陷）

第一次跑 `verify_m1_m5.sh` 出现 7 项 `missing`，而同一份日志末尾又有
`MSTRESS: ALL OK`。追查后确认：当时 `os.iso` 还是上一步 bench 验收留下的
`MTEST=bench` 镜像，`mstress` 被编译成**固定 bench 模式**
（日志首行 `MSTRESS: start mode=bench`），因此忽略了脚本传入的 `all 500 ...`。

恢复默认构建（`make -j1` + `make iso`，无 `MTEST`）后重跑即全绿。
**教训**：用 `MTEST=` 做性能验收后，必须重新做一次默认构建再做功能回归；
两者共用 `os.iso`，混用会得到误导性的 FAIL。

## 仍存在的限制（不影响本次达标，但需在发布说明中保留）

1. **16bpp 端到端**：仅像素层 32 项断言覆盖，无真实 16bpp 扫描输出。
2. **L8 是"部分完成"**：`pthread_create/join/TLS(私有数据)/mutex/延迟取消` 可用，
   但无编译期 `__thread`、无 `CLONE_FILES` 真共享、无线程组信号、无异步取消。
3. **M1 的 in-guest loopback TCP**：仍是已记录的独立限制，验收走宿主 echo 服务。
4. **多核**：调度捷径只在单核启用（`idle_tasks[1] == NULL`），多核仍走原路径。

## 复现命令（供后续审计）

```bash
cd /mnt/d/自制操作系统
git checkout main && git log --oneline -1          # 期望 f8071a0
make clean && make -j1 && make iso
for i in 1 2 3 4 5; do
  timeout 250 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
      -accel kvm -cpu max -serial file:build/acc$i.log -display none
  grep -a "All Tests Passed (300 executed, 300 recorded, 0 failed)" build/acc$i.log
done
bash scripts/verify_l8_pthread.sh kvm
bash scripts/verify_m1_m5.sh kvm
bash scripts/verify_m6_fat32.sh kvm && bash scripts/verify_m7_block.sh kvm
bash scripts/verify_m8_fb24.sh && bash scripts/verify_m9_rt_4g.sh
bash scripts/verify_m10_ci.sh 3 kvm
python3 scripts/doc_check.py
```

---

## 2026-11-07 — v4.8.0 最终验收矩阵（30 行全绿）

> 原始文件：`docs/evidence/final-acceptance-v4.8.0.md`（已并入本文件）

本文件记录 Lead 在**干净树**上（`make clean` 后完整重建）执行的最终验收矩阵，
脚本为 `.ci/final_accept_1_0.sh`（仓库 CI 内部脚本，`.ci/` 被 .gitignore 排除；
等价命令如下文所示，逐项脚本本身都已入库）。

**结果：FINAL: PASS — 全部 30 个验收行绿（0 FAIL）。**

```
=== [1/6] clean rebuild ===
PASS  build WERROR=1                     1804064 bytes   (0 error / 0 warning)
=== [2/6] loader + images ===
PASS  make uefi                          81920 bytes
PASS  make iso                           13768704 bytes
PASS  make disk                          (build/disk.img, ext2)
PASS  make modules                       (signed mod_hello.ko)
PASS  make sqfs                          (build/aurora.sqfs)
PASS  make sign-kernel
=== [3/6] boot banners（真实 QEMU 启动） ===
PASS  boot BIOS/GRUB smp1                All Tests Passed (278 executed, 278 recorded, 0 failed)
PASS  boot UEFI loader smp1              All Tests Passed (279 executed, 279 recorded, 0 failed)
PASS  boot UEFI loader smp4 (reference)  All Tests Passed (281 executed, 281 recorded, 0 failed)
=== [4/6] per-item acceptance scripts（每项独立脚本） ===
PASS  verify_s1_gui_mouse   RESULT: PASS (22 checks: cursor follows QMP mouse input, click focuses and raises both windows, 2 drm-input selftests PASS)
PASS  verify_s2_kgdb        RESULT: PASS (gdb attach+breakpoints+single-step+continue over -serial; boot 278/278 with and without kgdb; late attach works)
PASS  verify_s3_ipv6        RESULT: PASS (ping6 ::1 ICMPv6 Echo round trip + IPv6 receive path; BIOS banner 278; UEFI executed 279; kernel shell commands 45)
PASS  verify_s4_modules     RESULT: PASS (signed /mod_hello.ko embedded; mod load /mod_hello.ko succeeds; mod list LIVE; production key active; tamper/unsigned fail-closed)
PASS  verify_s5_ext2_root   RESULT: PASS (deterministic ext2 disk.img; root=ext2 mounts / as ext2 with /etc/hostname readable over the serial shell; default boot unchanged on ramfs)
PASS  verify_s6_squashfs    RESULT: PASS (sqfs shipped as MB2 module, squashfs0 registered, /squashfs mounted, files read by kernel and user-space cat)
PASS  verify_s7_timezone    RESULT: PASS (self-written TZif /etc/localtime; date='2026-11-07 13:38:56 CST (UTC+08:00)', date -u='2026-11-07 05:38:56 UTC'; CMOS+GetTime)
PASS  verify_s9_proc_efi    RESULT: PASS (BIOS mode=off, UEFI mode=virtual regions=4, user-space read via exec cat)
PASS  verify_s10_ushell     RESULT: PASS (11/11 required commands; ushell commands 32; kernel shell commands 45)
=== [5/6] doc-check / audits ===
PASS  rebuild default ISO pre-doc-check
PASS  make doc-check                  (RESULT: PASS, all enforced claims match build artifacts)
PASS  version/CHANGELOG audit
PASS  self-development audit          (audit_self_developed.sh 通过，无第三方代码来源)
PASS  check-eol
=== [6/6] summary ===
FINAL: PASS (all 1.0 backlog gates green)
```

## 复跑方法

```bash
# 在 WSL(Ubuntu) 构建环境里，仓库根目录：
make clean
make -j16 WERROR=1 && make uefi && make sqfs && make disk && make modules && make sign-kernel && make iso
make check-eol
bash scripts/audit_self_developed.sh
AURORA_ACCEL=kvm make doc-check
for s in scripts/verify_s1_gui_mouse.sh scripts/verify_s2_kgdb.sh \
         scripts/verify_s3_ipv6.sh scripts/verify_s4_modules.sh \
         scripts/verify_s5_ext2_root.sh scripts/verify_s6_squashfs.sh \
         scripts/verify_s7_timezone.sh scripts/verify_s9_proc_efi.sh \
         scripts/verify_s10_ushell.sh; do
    bash "$s" || echo "FAILED: $s"
done
```

说明：
- 每项 `verify_s*.sh` 默认 TCG（可移植），`AURORA_ACCEL=kvm` 加速；都会打印
  `RESULT: PASS (...)` 并只在真实通过时退出 0。
- UEFI loader `-smp 4` 自检路径受已记录的 TLB-flush 抖动影响（见 LIMITATIONS.md
  SMP/TLB 一节），本次验收它恰好通过（281/281）；该路径只作参考、不在强制文档
  门禁内——门禁依赖 BIOS smp1/smp4 与 UEFI smp1 三条稳定路径。
- 完整逐项证据（日志、截图、gdb transcript、RSP 线上包）见 `docs/evidence/S*.md`。

---
