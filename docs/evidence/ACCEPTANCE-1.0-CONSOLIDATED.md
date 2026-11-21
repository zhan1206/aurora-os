# 1.0 全量验收报告（2026-11-21，第三方复跑）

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
