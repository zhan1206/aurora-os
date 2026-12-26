# AuroraOS 已知限制 (v0.0.1)

> v0.0.1（2026-12-26）是首个对外正式版，代码与 v4.15.1 相同，下面的边界同样适用；
> 未在实体机验证、`tools/keys/` 是公开测试密钥、网络/调度性能边界三条声明已写进
> `CHANGELOG.md` 的 v0.0.1 节与 `docs/release-notes/v0.0.1.md`。
>
> 最新开发版（v4.15.1，2026-12-25）的边界登记见下节「v4.15.1 状态登记」；
> 更早的 v4.12.0/v4.11.0 等小节保留为历史记录，其中与 v4.15.1 冲突的陈述
> （sticky 位未强制、ext2 不支持符号链接、非零 ftruncate 为仅内存改动等）
> 已按 v4.15.1 的实际实现更新。

## v4.15.1 状态登记（2026-12-25）

v4.15.1 全量修复了 v4.15.0 发布版独立终审报告的 P0×2 / P1×11 / P2×12 / P3×30，
详见 `CHANGELOG.md`。本节只列**本批之后仍成立或新明确的边界**：

| 项 | 状态 |
|---|---|
| 线程组退出 (P0-A) | 已实现「最后一个存活组员才拆进程级资源」；`task_free()` 以 `sched_vm_users(cr3)==0` 判定地址空间释放。仍成立：`execve()` 遇到存活兄弟线程时仍保留旧地址空间（有意泄漏而非 UAF，见下文 exec × 线程组），POSIX 的"exec 终止同组其他线程"仍未实现 |
| ext2 / FAT32 unlink-while-open (P0-B/P1-B) | 已实现 inode/簇链活引用计数与延迟释放（最后 close 才回收 inode/簇链）；open_refs=0 时仍立即释放。`ftruncate` 非零长度在 ext2/FAT32 上已是真实实现（ext2 裁剪块树并清零尾块；FAT32 裁剪/扩展簇链） |
| VFS 权限 | sticky 位（01777 `/tmp`）已在 unlink/rmdir/rename 中强制（P3-20）；路径遍历中间目录检查 X 位（P1-F）；`chmod/chown/ftruncate` 属主判定改用 fsuid；ext2 的 chmod/chown 持久化到磁盘 inode |
| /proc/efi (P3-6) | 非 root 读取时 `table=` 输出 `0x0`，仅 fsuid 0 可见真实固件表物理地址；S9 脚本已按此调整 guest 断言 |
| FAT32 | 空文件不再预分配 1 簇；权限由属性位推导（只读属性去掉写位），chmod 持久化为 READ_ONLY 属性；FAT 无 uid/gid，属主恒为 root |
| 已知残余（未在本批范围） | ext2 `rename()` 仍返回 ENOSYS；ext2 符号链接现可读（fast/slow 目标解析到 `symlink_target`），但 `symlink()` 创建仍受文件系统能力位限制；pthread 仍无 `__thread` TLS/异步取消；exec 线程组终止未实现；完整 W^X 恒等映射、KASLR 对照内存地图等历史项不变 |


## v4.12.0 修订说明（2026-12-13，v4.11.0 核验报告的收尾）

输入是 v4.11.0 的第三方核验报告：它认可 12 项 P0 全部真实修复，但列出 §8 的 16 项
「修复引入/暴露的新问题」、5 项被下调为「部分修复」的条目，以及 P3 里仍成立的债。
本批把这 16 项与 5 项全部处理完，并清掉一批 P3（详见 `CHANGELOG.md`）。
本节只列**修复后仍成立**的限制；下面 v4.11.0 及更早小节保留为历史记录。

| 项 | 仍存在的限制 |
|---|---|
| 结构性重构（未做，明确登记） | **P2-27** `fs` 层 lookup 的 `inode->dentry` 双写并存、**P2-40** `fs.h`/`fat32.h` 结构收敛、**§6.E E2** `emit_dirent` 的七份副本合并——三者的回归面覆盖四个文件系统与全部分区路径，本批不做；保持「成立」状态，不假装已修 |
| 密码学加固（未做） | **D5** ECDSA 模偏差 / low-s 规范化、**D6** ASN.1 高标签号、**D7** `r/s == 0` 时按 RFC 6979 续推（当前实现改的是私钥）、**D8** 口令仅「单轮 SHA-256 + 固定盐前缀」无 KDF。向量检查器 `scripts/rfc6979_check.py` 在仓库内，但**代码本身未加固**，不得用于生产信任链 |
| 其余 P3 债（仍成立） | **D15** `run_pipeline` 竞态、**E5** `layout.h` 手写偏移、**E7** `struct flags` 恒含 USER、**E9** `elf_resolve_va` 用 0 作哨兵、**E10** MB1/MB2 启发式判别、**E12** EFI CRC 原地改写、**E13** mount 重叠未校验、**E14** 掉电测试不落盘 partial 事务、**C1** `mcs_lock` 持有者查表 O(32)、**C7** `min_vruntime` 双向 CAS。这些条目的描述在 v4.11.0 审查报告中依然成立 |
| 用户态 errno | **仍是每进程而非每线程**：本内核的用户态 ABI 没有 TLS 块（`fs` 基址被内核金丝雀占用，`clone` 的 `tls` 参数传 NULL），所以 `errno` 是 `libc.c` 里的一个进程级 `int`。多线程程序必须用返回值判断错误，或自行用互斥量保护 errno 读取。v4.12.0 已补 `strtok_r()`（可重入分词器），`strtok()` 仍是进程级状态 |
| 锁屏（v4.12.0 加强后） | `lock` 现在**需要口令**（默认 `unlock`，`lock <word>` 可改），输入遮蔽回显，错误保持锁定。但它**不是认证边界**：没有口令数据库可校验、没有锁定次数限制、`reboot`/`poweroff` 直接清掉。它是防旁人的屏幕锁，不是安全控制 |
| GUI 重绘 | 合成器**每帧全量重建**：没有 per-window backing store，`drm_window::dirty` 只是写而不读的提示（v4.12.0 删掉了四个从未使用的 `dirty_region_*` 字段并修正了「damage consumed by this frame」的不实注释）。因此鼠标移动必然触发全屏重绘，属架构取舍而非缺陷 |
| TCP 发送路径内存 | v4.11.0 为把发送移出 `tcp_lock`（P1-35）引入了 txq 帧，于是每包两次 kmalloc（txq 帧 + 以太帧）。这是**性能换正确性**的有意取舍，v4.12.0 只是登记，未做 per-CPU 帧池；突发流量下 kmalloc 压力是已知代价 |
| TLB shootdown 与关中断等待 | 目标核在长关中断的临界区里抢 `buddy_lock`/`slab_lock` 等锁时，仍可能打印 ACK timeout（随后整刷 + 延迟释放兜底，不影响正确性）。v4.12.0 把这些锁统一回「先 CLI 再抢」——那是唯一不产生「中断被判为递归、走进临界区」窗口的顺序；ACK 饥饿由延迟队列承担，不靠缩短关中断窗口 |
| 实体机 / 实体固件 | 同前：只有 QEMU（BIOS + OVMF）验证，实体机、实体 Secure Boot 链、真实网卡互传、GUI 逐帧目视均未做 |
| SMP 启动稳定性 | v4.11.0 记录的「约 15 次 `-smp 4` 出现 1 次启动期 panic」在本批的多次复跑中**未再现**，但根因仍未定位；继续保持监视 |

## v4.11.0 修订说明（2026-12-12，第三方深度审查修复）

以第三方 2026-12-12 深度审查（12 P0 / 42 P1 / 65 P2 / ~95 P3）为输入修复并在 QEMU
实跑回归；逐条处置台账见 `docs/AUDIT-FIX-REPORT-v4.11.0.md`。本节只列**修复后仍成立**
的限制（下面的 v4.10.1 及更早小节保留为历史记录，其中 TLB 一节描述的"放弃后仍释放"
缺陷已在 v4.11.0 修复）：

> 自查记录：第二轮集成复核发现并修复了本版自己引入的两处缺陷——P1-4 的 GUI_MAP
> 多页帧缓冲映射回归（PFN 空间对齐错误，已加启动自检 + `/edit` 实跑验证）与 ld.so
> 槽位提交时机导致的失败路径地址窗口泄漏（已改为成功末尾提交 + `dynhello` 实跑验证）。
> 失败/中断子智能体的落盘改动均单独复核，见台账 §8。

| 项 | 仍存在的限制 |
|---|---|
| P0-2 实体机 | **仍未验证**：本环境只有 QEMU（BIOS + OVMF），没有可用的物理机；发布说明仍必须写明"仅 QEMU 验证" |
| 真实网卡 / Secure Boot 实机链路 | 仍只有 QEMU virtio-net / OVMF；实体 NIC、实体主板 Secure Boot 链未验证 |
| TLB shootdown | v4.11.0 已把"放弃无效化后仍释放旧页"改为**有界（256 项）延迟释放队列 + 每 CPU full-flush 确认代数**：未确认时只泄漏、不归还 buddy，泄漏有计数与限流告警；释放侧（munmap/brk/madvise/shm/swap/exec 回收）全部按确认状态处理。仍成立：① 队列的 drain 由"某次成功的全量 shootdown"触发，长期只有单页失效的负载下条目可能有界滞留（安全方向是泄漏而非 UAF）；② COW/mprotect 的**权限收紧**在 flush 未确认时只记录不重试；③ 目标核处于长关中断临界区时仍可能打印一次 ACK timeout（随后整刷恢复） |
| 用户拷贝 TOCTOU | 已用 `__ex_table` 异常修复表覆盖 `ucopy_from_user/to_user/strncpy_from_user`：校验后被并发 munmap 的拷贝返回 EFAULT，不再内核缺页 panic（启动自检真实注入验证）。限制：修复表只覆盖这三个原语，其它手写用户指针路径仍依赖各自校验 |
| SMP 启动稳定性 | 在约 15 次 KVM `-smp 4` 启动中观察到 **1 次**启动期 panic（`kernel not-present` 指令取指于用户地址 `0x7FFFFFFFEF70`，与信号 trampoline 页相邻）；随后 10 次连续复跑 0 复现，根因未定位。属**已知未决问题**，建议以 `-smp 4` 长跑 + panic 帧诊断继续 |
| RLIMIT | RLIMIT_AS（mmap/brk/sbrk）与 RLIMIT_CPU（tick 投递 SIGXCPU/SIGKILL，每秒至多一次）已真实生效；**RLIMIT_DATA/STACK/NOFILE 仍无强制点** |
| 结构性债 | ramfs/tmpfs 双实现合并、帧布局单一来源生成、fs lookup 的 `inode->dentry` 双写竞态（P2-27）、头文件边界收敛（P2-40）——列长期工作。`/proc` 可观测性一项已在 v4.12.0 部分偿还（新增 `/proc/tlb`）；其余见上方 v4.12.0 小节 |

## v4.10.1 修订说明（2026-12-06，验收回归修复）

第三方 2026-12-06 验收（`docs/evidence/ACCEPTANCE-v4.10.0.md`）指出 v4.10.0 的 P0-1
只修好多核一半、并给单核引入了 10 ms 回归。本版按该报告逐条修复，复跑证据见
`docs/evidence/ACCEPTANCE-v4.10.1.md`。与本文其余部分一样，下面只列**修复后仍成立**
的限制，不把"已修"写成"没有"：

| 项 | 仍存在的限制 |
|---|---|
| P0-2 实体机 | **仍未验证**：本环境只有 QEMU（BIOS + OVMF），没有可用的物理机。因此"通用 OS 1.0"档位里"零实机"这一条仍不成立；发布说明必须写明"仅 QEMU 验证"，不能宣称实机可用 |
| TLB shootdown 抖动 | 协议仍是"逐核 ACK + 超时降级整刷"，目标核处于长关中断临界区时仍可能打印一次 `ACK timeout`（随后整刷重试恢复）。v4.10.1 定位并修复了它**最常见的严重形态**：exec 首帧竞态把目标 CPU 永久卡在 `user_trampoline` 的 `hlt`（IF=0）循环里——`-smp 4` 约 1/4 启动会丢一颗 CPU，日志刷 `never acknowledged`，并把启动拖到 150 s 以上。修复后连续 6 次 `-smp 4` 启动无该签名（QEMU monitor 现场与复跑见验收证据）。惰性/批量 TLB 失效协议仍未实现，属后续项 |
| 真实网卡 / Secure Boot 实机链路 | 全部结论来自 QEMU virtio-net / OVMF；实体 NIC、实体主板 Secure Boot 未验证（同 v4.10.0） |

## v4.9.0 已知限制（2026-11-21）

| # | 限制 | 现状 | 影响 / 复现 |
|---|---|---|---|
| V49-1 | **调度捷径（v4.10.0 回归，v4.10.1 已修）** | v4.10.0 把"不把 CPU 让给 idle"的捷径推广到所有 CPU，但加了 `!rq_has_runnable_other()` 门限——单核上 echo 服务常驻 READY，门限恒假，每个 syscall 又等一个 10 ms tick（第三方验收实测 `-smp 1` getpid 31,596,845 cycles、`pipe 300` 8.22 s）。v4.10.1 去掉该门限，改由每 CPU 预算（64 次）+ 每 16 次重键保证公平与设备轮询；实测 `-smp 1/2/4/8` getpid ≈190–200 cycles、`pipe 300` 0.05–0.10 s。 | 回归门禁：`scripts/verify_p01_latency.py`（KVM，4 个配置各启动一次真实 QEMU，断言 getpid ≤1000 cycles、pipe 300 <1 s、自检 verdict、无 panic、无 `[PF]` 噪音）。 |
| V49-2 | **futex 压力测试偶发超时** | `MTEST=futex` 的 3/20000 轮在**宿主高负载**下会触发 200 ms deadline 兜底（此时 `eagain=0`，说明不是良性值竞态）。空闲机器 18 次里 17 次为 0。 | 复现：先并行跑满宿主 CPU（例如 `make -j8` 结束后立刻执行），再 `make iso MTEST=futex`。判读标准是 `timeout fallbacks` 为 0；单次非 0 不代表内核缺陷，连续非 0 才需排查。 |
| V49-3 | **16bpp 端到端（v4.9.2 已达成）** | GRUB 2.12 在 QEMU stdvga/cirrus/vmware 上无论请求 16bpp 都回落 24bpp，所以不靠 GRUB：内核经 Bochs VBE DISPI 寄存器自行编程 1024x768 RGB565（`vbe16` 命令行选项，`kernel/vbe.c`），QMP 截图证明真实 5-6-5 量化与 16 像素字形网格。 | 见 `scripts/verify_m8_fb16.sh` 与 `docs/evidence/ACCEPTANCE-LOG.md`。限制：仅 BIOS/VBE 路径（UEFI GOP 由固件决定，OVMF 只给 32bpp）；仅在 QEMU stdvga 的 DISPI 上验证，实体 VBE 显卡未验证。 |
| V49-4 | **L8 pthread（v4.10.0 更新）** | 有 `create/join/detach/exit/self/equal/kill`、futex 互斥量、**条件变量**、读写锁、自旋锁、once、barrier、`getspecific/setspecific`、清理栈（`cleanup_push/pop`）、`cancelstate/type`、延迟取消、`attr_setstacksize`；内核侧 **CLONE_FILES 真共享 fd 表**与**线程组信号**（kill 按 tgid 投递、tgkill 单线程）已实现。**仍无** `__thread`/`%fs` 编译期 TLS（内核栈金丝雀占用 FS 基址）、异步取消（明确返回 EINVAL）。 | 详见 `docs/evidence/L8-pthread.md`。对外可写"自研 pthread 子集：create/join/mutex/cond/rwlock/once/barrier/TLS(key)/取消"，**不能**写"完整支持 pthread"（`__thread` 与异步取消缺位）。 |
| V49-5 | **1 MiB 镜像预留缺陷的因果强度** | 机制已确证（修复前该窗口有 256 页可被分配，修复后为 0），但 15 次启动中**未抓到**一次实际的重叠分配。 | 文档据此写"最可能的主因"而非"已抓到的现场"。修复本身正确（预留窗口不再进入空闲链表），但不要把"5/5 通过"单独归因于它 —— 同期还有重键降频与测试顺序修正。 |

## L 系列进度（2026-11-11，未打 tag，工作分支）

| 项 | 状态 | 证据 / 说明 |
|---|---|---|
| L1 KASLR | **已完成** | 内核以 PIE 链接（`ld -pie`），`kernel/entry.S` 32 位 stub 把镜像搬到随机 2 MiB 对齐基址、处理 `.rela.dyn`、重建恒等页表；UEFI loader 在 C 里做同样的 C 代码路径。启动日志给出真实 slide / runtime base / 重定位条数（BIOS 与 UEFI 两条路径实测：slide 0x2800000/0x3c00000/0x5e00000…，461 条 RELATIVE，0 skipped）。新增 `kaslr_selftest`（5 项）。`tools/elf_embed_relocs.py` 解决 GRUB 拒绝 SHT_RELA 的问题。 |
| L2 USB 存储 | **已完成（验收 10/10）** | `scripts/verify_l2_usb_storage.sh` 全绿：INQUIRY / READ CAPACITY / READ(10) 扇区 0 签名 0xaa55 / `sd0` 注册 / `/dev/sd0` / FAT32 挂载 `/mnt/usb` / getdents 列出文件与子目录 / `cat` 返回与主机写入完全一致的字节。过程中修掉 10 个真实缺陷，其中 4 个是「USB 栈从未真正枚举过设备」的根因（HCSPARAMS1 位域使 MaxPorts 恒 0、Slot/EP 上下文位域、上下文 64 B 对齐、TRB 环 16 B 对齐），以及 **DMA 目标不得落在内核栈**（13 字节 CSW 写进调用者栈帧，破坏返回地址，数分钟后表现为无关代码的 #UD）。 |
| L3 GUI 应用 | **完成（v4.10.0 更新：鼠标投递接线）** | 新增窗口系统调用 340–347（create/map/text/fill/present/poll/move/destroy），窗口像素缓冲直接映射进用户地址空间，输入经每窗口环形队列投递，进程退出自动回收窗口。`userspace/edit.c` 是真实文本编辑器（行号栏、光标、状态栏、方向键/Home/End/PgUp/PgDn、插入/退格/删除/换行/制表、Ctrl+S 保存、Ctrl+Q 退出）。证据 `docs/evidence/L3-edit-window.ppm`（QEMU QMP 截屏，可见标题栏/行号 1–9/正文/状态栏）。启动自检 3 项全 PASS。v4.10.0 起鼠标移动/按键也经 `drm_input_emit_mouse()` 投递到光标下的窗口（窗口坐标，按下与抬起都投递），`verify_s1_gui_mouse.sh` 22 项全 PASS。 |
| L4 模块签名 | **工具链就绪，CI 未跑** | `tools/module_chain.py`：init/sign/emit/verify/audit/rotate/revoke，基于项目自研 ECDSA P-256 + SHA-256；key id 由公钥派生；manifest 记录明文与签名摘要；`audit` fail-closed（header↔key↔模块↔吊销状态，`--strict` 时校验私钥权限）。`scripts/ci_module_signing.sh` 12 步门禁（含篡改、权限过宽、吊销三种必须失败的情形）。**尚未执行**（沙箱中断）。 |
| L5 Secure Boot 全链 | **已完成（全链自研，五段验收 PASS）** | `tools/asn1_der.py` + `tools/secboot.py` 自研：PK/KEK/db 密钥体系、Authenticode 签 PE32+、`EFI_SIGNATURE_LIST`、`EFI_VARIABLE_AUTHENTICATION_2`、rotate/revoke/dbx；loader 首启注册、dbx 一次性撤销、COM1 trace。**验收**（`scripts/verify_l5_secureboot.sh`，`AURORA_USE_OWN_SIGNER=1` 强制自研签名器）：loader 由自研 `sign-pe` 签名且 `sbverify` 通过 → A 首启格式化存储 → B **3/3 认证写被固件接受** → C `uefi: secureboot=1 policy=1 kernel_sig=1`、内核 303 项自检全过 → D 未签名 loader 被拒 → E dbx 写入后签名 loader 被拒。**RESULT: PASS**。构建期定位的 7 个真实缺陷见下节复盘。 |
| L6 网络压测 | **已完成（基线可复跑）** | `scripts/net_bench.py`：一次启动内测四段——TCP 持续吞吐（4 MiB 流水线回显）、TCP 往返时延（120×64 B，p50/p95/p99/max）、4 路并发（服务端 accept 上限）、UDP 丢包与时延（400×512 B）。结果为机器可读 JSON + Markdown 摘要（`docs/evidence/L6-network-baseline.{json,md}`），`scripts/verify_l6_network.sh` 逐项断言下限，实测通过：吞吐 0.072–0.09 MiB/s、RTT p95 20.3 ms、并发 48.8 rt/s、UDP 400/400 零丢包。**已知特性**（已记录，非缺陷）：RTT 恒为约一个时钟节拍（20 ms），因为 `net_poll()` 只在 idle 循环里、且循环末尾 `hlt` 等到下一次中断才再轮询，所以吞吐被「每拍一个窗口」限住；若需提升应改为接收中断驱动或在有活动连接时跳过 `hlt`，属性能优化，不在本阶段验收范围。 |
| L7 断电注入 + fsck | **已完成（三段验收全绿）** | 新增 `kernel/fsck_fat32.c`（FAT32 在此之前**完全没有**一致性检查）：解析 BPB 校验几何 → 缓存并比对全部 FAT 副本 → 从根目录遍历，校验目录项簇号、探测链环与交叉链、统计孤儿簇 → 修复（截断到环点/交叉点、清掉指向空闲或越界簇的目录项、回收孤儿簇、重算 FSInfo 双计数）。安全规则：扫描未完成（读错误或零目录项）时**拒绝释放**任何簇，避免把健康卷「修」成空卷。新增 `fsck [dev|mountpoint]` shell 命令，按超级块自动分派 ext2/FAT32，输出稳定的 `fsck: RESULT=... fs=...` 摘要。**实测**（`scripts/verify_l7_powerloss.sh`，可用 STAGES=A/B/C 分段）：A ext2 写 6 MiB 途中 SIGKILL 断电 → 重启 fsck `RESULT=ok`（journal 回放），`/etc/hostname` 内容完好；B FAT32 同样断电 → fsck `RESULT=ok`，卷仍可枚举；C 离线注入「孤儿簇 + 一条目录项指向他人簇的交叉链」→ fsck 报 `problems=2 (orphans=1 cross=1) [fixed]` 且卷仍可枚举。顺带修掉一个真 bug：`cmdline_get_option()` 返回的是「值到行尾」，`root=ext2 stress=500` 因此永远匹配不上，ext2 根从没挂载过——新增 `cmdline_get_value()` 按词取值后修复。 |

补充：自检压力循环支持 `stress=N`（内核命令行）把 10 万次 churn 缩到 N 次，
用于 TCG 下快速验证图形/CI；记录的测试名会写明实际次数，不会伪装成满量运行。

## M 系列修订说明（2026-11-07，未打 tag）

`docs/ROADMAP.md` 的 M1–M10 已逐项实现并实测，证据见
`docs/evidence/M-SERIES.md`。本节只记录**仍然成立**的限制，避免旧文与新实现冲突。

| 项 | 仍存在的限制 |
|---|---|
| M1 | v4.9.2 已修：`bind()` 回到 POSIX `INADDR_ANY`，accept 出的连接绑定 SYN 的目的地址（此前照抄 listener 的物理网卡地址，导致 127.0.0.1 连接被 RST）。`tcp_loopback_selftest()` 6 项真实回环往返为回归。**仍成立**：验证仍以 QEMU user-net 的远端对端为主 |
| M3 | v4.10.1 起用户态 `socketpair+close` 已是亚毫秒级（getpid ≈190 cycles、bench 的 pipe+close ≈4–5k cycles/轮），"10 万次改在内核态"的旧限制不再必要；`verify_m1_m5.sh` 的用户态规模仍保持 500 轮（含 50 轮两进程并发关闭同一对），10 万次回归在内核自检里完成 |
| M4 | **已修**：`CLONE_VM` 已实现——`kernel/syscall.c` 的 `sys_fork()` 在 `flags & 0x100` 时让子任务共享调用者的地址空间（`child->cr3 = current->cr3`、`is_thread = 1`、`cr3_owned = 0`，退出时由 `task_free()` 的"只释放自有 CR3"规则跳过释放；`kernel/sched.h` 有对应线程标志）。SysV `shmget/shmat` 的段**不再**是创建者专属：`sys_shmat()` 按 `ipc_check_perm()` 校验读/写权限后把段映射进调用者地址空间，代码里没有 creator 判断。**仍成立**：fork 与 shm 区域的 COW 交互细节仍待修复（以 `kernel/syscall.c` 的 CLONE_VM 实现与 `kernel/sysv_ipc.c` 的 `sys_shmat()` 为准，本表不重复断言）；**pthread 级双进程压力测试仍未完成** |
| M6 | 容器内无 dosfstools、mtools 的 `mcheck` 是 `mdir` 软链 → fsck 用自写 `tools/fat32_check.py`（不复用外部工具） |
| M8 | v4.9.2 已补齐：OVMF 的 GOP 只给 32bpp，24bpp 改用 GRUB/VBE 真实扫描输出 + 截图；16bpp 不再依赖 GRUB（其请求总回落 24bpp），改由内核经 Bochs VBE DISPI 编程 RGB565，`scripts/verify_m8_fb16.sh` 截图取证。**仍成立**：UEFI 路径无 VBE，只有固件给的 32bpp |
| M9 | 高位窗口固定镜像 0..4 GiB；运行时区若被固件放在 4 GiB 以上仍会如实禁用 |
| M10 | 默认超时已翻倍并保持"见 verdict 即退出"；TCG 下 300+ 项自检约 60–90 s，仍建议 CI 用 KVM |

## v4.9.3 修订说明（外部审计确认缺陷修复批次）

本版修复了外部静态审查报告中的确认缺陷（清单与逐条证据见 `CHANGELOG.md` 的
`## v4.9.3` 一节）。与本文其余部分一样，下面只记录**修复后仍然成立**的限制，
不把"已修"写成"没有"：

| 项 | 仍存在的限制 |
|---|---|
| exec × 线程组 | `execve()` 现在**不会**在还有 `CLONE_VM` 兄弟线程时释放旧地址空间（改为保留并告警，见 `kernel/elfloader.c` 的 `sched_vm_users()` 判定）——即 POSIX 要求的"exec 终止同组其他线程"仍未实现，代价是该地址空间被**有界泄漏**而不是被释放造成 UAF。彻底修好需要跨 CPU 的线程拆除握手（`sched.h` 里没有对应原语），属未完成项 |
| futex 语义 | `was_woken`/`WAIT_BITSET`/`WAKE_BITSET` 已能正确区分唤醒与超时；**仍不**支持 `FUTEX_*_REQUEUE_PI`、优先级继承、`FUTEX_FD`，未知 op 仍返回 `ENOSYS` |
| ext2 目录 | 目录枚举（`ext2_readdir` 接入 `dir_ops.read`）与 12 KiB 之后（间接块）的查找/删除/非空判断已修；**v4.15.1**：符号链接 inode 现解析 fast/slow 目标到 `symlink_target`（P3-11）；`rename()` 仍为 `ENOSYS`（`mv` 由 `sys_rename` 降级为 `EXDEV` 提示）、超级块 `s_state` 不置脏 |
| ftruncate | 放大文件不再越界读（ramfs 用 `capacity` 记账，洞读为零）；v4.15.1 起 ext2/FAT32 的任意长度 `truncate_size` 为真实实现（ext2 扩容仍为稀疏文件，不预先分配块） |
| AF_UNIX | dup/fork 后的引用计数与 `shutdown(2)` 半关闭已实现并接到 `sys_shutdown()`；**仍**不支持 `SO_PEERCRED`/SCM_RIGHTS 以外的 ancillary data 语义 |
| KGDB | 用户态 `int3`/`#DB` 不再能劫持内核（改为投递 SIGTRAP）；**仍**不支持 vCont、硬件观察点、non-stop，gdb 必须接 COM2 |
| 网络驱动 | IPv4 发送分片、RX 大帧、xHCI 速度表/DMA bounce、NVMe CAP.TO/cdw11、virtio-blk modern 探测已修；**仍**未经真实硬件验证（全部结论来自 QEMU），TCP 零窗口探测与 `CLOSING` 状态仍缺 |
| swap | 仍是 RAM-backed 256 KiB 占位（OOM 减压阀），不是磁盘交换 |



## v4.8.0 修订说明（1.0 S 级差距全清）

v4.8.0 完成了 `docs/ROADMAP.md` 的 10 项 S 级差距，本文件相应更正了
原先"未接线/未实测"的限制项：GUI 鼠标输入（S1）、KGDB 远程调试（S2）、IPv6 收包
（S3）、模块签名与镜像内模块投递（S4）、ext2 磁盘根（S5）、squashfs 实测（S6）、
时区（S7）、`/proc/efi`（S9）、两套 shell 命令对齐（S10）；文档口径新增
`make doc-check` 门禁（S8），本文与 README 的数字由构建产物反查校验。
逐项证据见 `docs/evidence/S-SERIES.md`。历史条目（v4.6.0 及更早）保留原貌。

## v4.6.0 审计修订说明

本版按 2026-10 深度审查报告逐条复核了本文档与代码事实，删除了四处被审查报告点名的
不实声明（KASLR 文本/数据随机化、AP 参与调度 + 任务窃取、模块签名默认可用、
多架构可构建），并把安全机制的生效范围写成可核对的口径。v4.6.0 的逐条修复记录见
`docs/archive/FIX-REPORTS-INDEX.md`。

## Audit Trail (v4.5.1，历史记录)

The following items were reported as limitations but have been verified as fixed:

| Item | Reported | Fixed in | Verification |
|------|----------|----------|-------------|
| sysfs SMAP bug | "未修" | v4.2.7 + v4.3.3 | stac/clac wrappers in sysfs_read/write |
| Identity syscalls unverifiable | "恒真/空操作、无外部验证路径" | v4.5.1 | ID-01：12 个身份 syscall 非 static 提升 + TST-015 行为断言（存储/通配/继承/恢复） |
| Perf counters contended | 全局计数器每 CPU 都写（lock） | v4.5.1 | PERF-PCPU：per-CPU 槽位普通自增，读取聚合；反汇编 0 条 lock |
| Spinlock TTAS | test-and-test-and-set + 退避 | v4.5.1 | MCS-001：排队锁（FIFO、本地自旋、单交接）；锁字仍 32 位布局兼容 int 别名 |
| futex WAIT no timeout | 无限阻塞且可被陈旧期限虚假唤醒 | v4.5.1 | FUTEX-002：deadline + was_woken 区分；TST-016 覆盖 |
| Timer tick full scan | 每 tick 全 runqueue 唤醒扫描 | v4.5.1 | PERF-SLEEP-GUARD：无睡眠任务时跳过（g_sleeping_tasks 计数） |
| brk O(n) VMA re-register | 每次 brk 都重新注册 VMA | v4.5.1 | PERF-BRK：vma_register_brk 原地扩展/幂等，O(1) |
| Kernel build warnings | 21 条 warning | v4.5.1 | WARN-CLEAN：acpi pkg_len 真实跳过、kaslr 死代码删除、compositor 位图 [20][2]、widget 参数标注 |
| ld-so not integrated | "未集成到 exec" | v4.5.1 | elfloader.c: PT_INTERP + exec_elf_interp；QEMU `exec /dynhello` 实测动态链接 OK |
| Shell only 8 commands | "仅 8 命令" | v4.5.1 | 内核 Shell `cmd_table` 50 个条目（含 la/ll 别名，唯一命令 48 个；v4.9.3 按 `kernel/shell.c` 重新核对）；用户态 Shell 32 条表驱动分派（v4.8.0，help 同表） |
| USB nested comments | "编译失败" | v4.4.0 | 6 files fixed |
| seccomp "always passes" | "始终通过" | v4.3.2 | seccomp_check() in syscall entry |
| Capability "not enforced" | "未接入" | v4.3.2 + v4.5.1 | cap_check() in setuid/setgid/chown；fd 能力全链路（v4.5.1） |

本文档诚实记录 AuroraOS 当前的所有已知限制、未完成功能、及架构局限。
这不是bug列表，而是对项目成熟度的诚实评估。

## 已修复 (v4.3.2)

### BSS-001 (v4.3.2) — 根因修复
- **问题**: 内核栈(32KB)在.bss中，selftest的多个1024字节栈缓冲区导致栈溢出，踩穿`current`/`idle_task`/`kernel_cr3`
- **修复**: 栈移至独立`.stack`段(256KB，v4.6.0 起)，在.bss之后，加4KB guard page + 栈底部canary(0xDEAD0000BEEFCAFE)；guard page 自 v4.5.0 起在启动时真实取消映射 /* FIXED (v4.5.0): DOC-GUARD */
- **影响**: 解决了BUG-CURRENT-NULL和BUG-CR3-CACHE的根因

### SEC-001 (v4.3.2) — seccomp prctl
- **问题**: BPF解释器存在但无设置接口，始终通过
- **修复**: 添加`prctl(PR_SET_SECCOMP, filter)`调用路径

### CAP-001 (v4.3.2) — Capability权限检查
- **问题**: Capability框架存在但未接入syscall
- **修复**: setuid/setgid/chown增加CAP_SETUID/CAP_SETGID/CAP_CHOWN检查

### FAT-001 (v4.3.2) — FAT32簇链验证
- **问题**: 集群链遍历无边界检查，损坏文件系统可致无限循环
- **修复**: 添加`fat32_valid_cluster()`；v4.6.0 起去掉了 4096 集群链硬上限（改用循环检测），v4.7.0 核对文档

### ARP-001 (v4.3.2) — ARP缓存老化
- **问题**: ARP条目永不过期
- **修复**: 10分钟超时老化机制

### USB-001 (v4.3.2) — /dev/usb节点
- **问题**: /dev/usb/目录计划中但未创建
- **修复**: 创建/dev/usb/目录及kbd0/mouse0节点

### USB-002 (v4.4.0) — USB嵌套注释Bug
- **问题**: USB驱动代码中嵌套`/* */`注释导致编译警告
- **修复**: 将嵌套注释改为`//`行注释，添加`-Werror=comment`编译选项

### XHCI-001 (v4.4.0) — xHCI 拼写错误
- **问题**: xhci驱动中多处拼写错误（如`xchci`→`xhci`）
- **修复**: 统一修正所有拼写错误

### XHCI-002 (v4.4.0) — xHCI 重复定义
- **问题**: xhci驱动中符号重复定义导致链接错误
- **修复**: 移除重复定义，统一为单一定义

### BUILD-001 (v4.4.0) — 构建改进
- **改进**: 添加 `-Werror=comment` 编译选项，将嵌套注释警告提升为错误
- **改进**: CI 流水线添加嵌套注释门禁检查，防止 `/* */` 嵌套注释合入

## 可以正常工作的功能

- x86_64 引导 (Multiboot1/2 + UEFI 桥接入口；UEFI 实测路径是 GRUB→multiboot2→kernel)
- 内核自检（v4.14.0 基线：BIOS 单核 324 项、BIOS 2/4 核 326 项、UEFI loader 单核 325 项（自研 loader + FAT ESP）、
  UEFI loader 4 核 327 项；历史参考 v4.12.0：320/322/321/323，v4.11.0：318/320/319/321，
  v4.10.1：307/309/308/310，v4.8.0：300/302/301/303。
  UEFI 325 项即自研 loader + FAT ESP 路径的实测横幅，BIOS 324 项为 GRUB/multiboot2 路径。
  实际数字以启动横幅为准，`make doc-check` 从构建产物反查 DOC-NUMBERS 声称的
  BIOS 单核/四核与 UEFI 单核路径）
- 内存管理 (Buddy + SLAB)
- 挂载读写的 RamFS + ext2/FAT32/sysfs/procfs/devtmpfs（FAT32 以读为主）；ext2 磁盘根
  （`root=ext2` + `build/disk.img`）与 squashfs 只读镜像（MB2 module → `/squashfs`）
  自 v4.8.0 起实测可用
- 内核Shell (必须在恢复路径运行；50 个命令条目；v4.8.0 起 `ping6` 可用)
- PIT + APIC 基础中断
- ACPI 关机 (SLP_TYP 回退)
- GUI 合成器与鼠标输入（v4.8.0）：UEFI/GOP 路径下光标跟随、点击提升/聚焦窗口

## 根因级限制

### BUG-CURRENT-NULL
- **状态**: 已修复 (v4.3.2, BSS-001)
- **描述**: 内核自检后 `current` 和 `idle_task` 被 BSS 溢出清零，调度器停摆
- **根因**: 内核栈(32KB)在.bss段中，selftest多个1024字节栈缓冲区导致溢出
- **修复**: 栈移至独立.stack段(256KB，v4.6.0 起)，在.bss之后，加4KB guard page + canary

### BUG-CR3-CACHE
- **状态**: 已修复 (v4.3.2, BSS-001)
- **描述**: `kernel_cr3` (.bss) 被踩穿，每次重新 walk 规避
- **根因**: 与BUG-CURRENT-NULL同源，栈溢出踩穿相邻BSS变量
- **修复**: 栈移出BSS后不再影响kernel_cr3

### BSS 段溢出
- **状态**: 已修复 (v4.3.2, BSS-001)
- **描述**: BUG-CURRENT-NULL 和 BUG-CR3-CACHE 指向同一 BSS 溢出
- **修复**: 栈完全移出BSS，source of overflow eliminated

## 架构限制

### GUI / 窗口系统
- 窗口管理 API 存在但无应用调用
- 鼠标输入自 v4.8.0 起真实接线：PS/2 辅助口（IRQ12）+ USB HID 事件队列 →
  `drm_input_handle_mouse_move/button()`，光标跟随、点击提升/聚焦窗口、
  Alt+Tab 切换焦点；仅 UEFI/GOP 帧缓冲路径可用（BIOS/GRUB 无 framebuffer）
- 无任何 GUI 应用（L3 项，仍在 1.0 backlog 的 L 级清单里）
- compositor 于 v4.5.1 起为真实合成器（back buffer + 窗口树 + render/swap + 演示窗口），
  v4.8.0 起鼠标/点击可交互，仍无上层应用生态
- 内核 Shell 支持 50 个命令条目（含 la/ll 别名；v4.7.11 新增 poweroff/reboot，
  v4.8.0 新增 ping6；v4.9.3 按 `kernel/shell.c` 重新核对）；用户态 Shell 32 条表驱动命令（v4.8.0 S10）

### 多架构
- aarch64 / RISC-V64 / LoongArch64：**占位骨架**（仅有少量启动/上下文/页表头文件），
  不可构建、不可运行；`ARCH=` 不是受支持的构建入口，真正可用的架构只有 x86_64
  <!-- TODO(Lead): boot-arch 模块将给出多架构最终结论；若与本段不同，以 boot-arch 结论为准 -->

### 安全子系统
- seccomp: BPF 解释器 + prctl(PR_SET_SECCOMP) 安装路径已接通；位图 384 位 + BPF 两级
  强制，边界比较为 64 位（v4.6.0 修复 32 位回绕）。仅对已安装过滤器的任务生效，
  无 TSYNC/多线程过滤继承模型
- Capability: 满能力仅 init 进程；其余进程从 0 能力起步，fork/exec 不继承；
  kill/setuid/setgid/chown 按 uid 与能力位强制；fd 表六类标签分离（FILE/CAP/
  CONSOLE/UNIX/UDP/TCP），不再把标签当 cap_entry* 解引用（v4.6.0）
- 模块签名: ECDSA P-256 验证路径真实（RFC 6979 向量通过）。v4.8.0 起内核嵌入的
  是自研工具生成的**发布测试密钥**（`tools/keys/module_pubkey.h`；私钥在仓库里、
  没有安全性，仅用于演示完整链路），默认构建把签名后的 `/mod_hello.ko` 嵌进镜像，
  `mod load /mod_hello.ko` 实测成功；未签名/篡改模块仍 fail-closed。生产部署需
  `tools/module_sign.py --gen-key` + `--emit-header` 换成不在仓库里的密钥对
- 时区（v4.8.0）: 自研 TZif v1/v2 解析真实（`kernel/tz.c`），发行镜像自带
  Asia/Shanghai 固定 +08（`/etc/localtime`，TZif v2）。POSIX TZ 的规则日期（DST 规则）
  解析但不求值，DST 切换以 TZif 转换表为准；目前只发布一个固定偏移时区
- KASLR: **已实现（v4.8.0 L1）**。内核以 PIE 链接，`entry.S` 的 32 位 stub 把镜像搬到
  随机 2 MiB 对齐基址、处理 `.rela.dyn` 并重建恒等页表；启动日志打印真实
  slide / runtime base / 重定位条数（`tools/elf_embed_relocs.py` 把 RELA 转成
  PROGBITS，否则 GRUB 拒绝加载），`kaslr_selftest` 复核。用户态 ASLR 另有
  栈/mmap/PIE 基址随机化。
  <!-- FIXED (1.0): DOC-KASLR — 本条此前写"未实现、kaslr_offset 恒为 0、日志打印
       not applied"，与本文件第 17 行、代码和真实启动日志直接矛盾，属于自认未实现
       同一项已完成能力。 -->
- SMAP/SMEP: 按 CPUID 能力启用（CR4.SMEP/SMAP + STAC/CLAC）；QEMU 需 `-cpu max` 才能
  暴露这些特性，不支持时按能力降级（文档不再写"QEMU 默认不支持"）
- Stack Protector: 工作中；栈 guard page 已真实 unmap (v4.5.0)

### 调度器与 SMP
- v4.7.5 起为**真实 per-CPU 调度**：每个在线 CPU 拥有独立运行队列（vruntime 红黑树）
  和自己的调度循环（BSP 在 `kernel_main()` 空闲循环，AP 在 `ap_idle_loop()`）；`current`
  是 GS 相对 per-CPU 变量，AP 拥有自己的 idle 任务、内核栈与 TSS.RSP0
- 任务放置：`create_task()` 按 `pid % 在线CPU数` 分散到在线且允许的 CPU；跨 CPU 唤醒
  走 `task_wakeup()` + `IPI_RESCHED`（重调度标志改为每 CPU 独立）
- 负载均衡：`schedule()` 在即将转入 idle 前调用 `smp_schedule()` 做 pull 式窃取，
  只窃 `TASK_READY`、`on_cpu==0`（未在别的 CPU 上执行）且亲和性允许的任务，并保留
  源 CPU 至少一个可运行任务（避免两核互窃同一任务造成活锁）；双队列按 CPU id 顺序加锁
- 已知边界：`TASK_RUNNING` 的任务不能被迁移（没有 stop-the-world 协议），
  `sched_setaffinity` 对运行中的任务只记录掩码，实际迁移发生在它下次阻塞/唤醒时；
  无 NUMA 感知、无 per-CPU CFS 负载统计、无实时优先级类
- 抢占点不变：定时器只置每 CPU 的 `resched_pending`，实际切换发生在系统调用返回
  （`check_resched()`）等安全点；纯内核态长循环仍不会被时间片抢占
- 调度器就绪队列为 vruntime 红黑树（min-vruntime 优先），不存在"O(n) 扫描并计划迁移
  红黑树"的现状（v4.6.0 更正）
- 实测（QEMU）：`-smp 1/2/4/8` 均 `All Tests Passed`（上述为 v4.7.5 实测的单核 206 项、
  多核 208 项；v4.8.0 参考值为 BIOS 单核 278 / BIOS 4 核 280 / UEFI 单核 279 /
  UEFI 4 核 281 项。`make doc-check` 从真实启动横幅反查的是 BIOS 278/280 与
  UEFI 279 三条稳定路径；UEFI `-smp 4` 存在下述 TLB 抖动，偶发 boot 停在 flush
  重试环超过 240 s，因此**只作为参考数字、不作文档门禁**）；
  `smp stress` 4 个 worker 分别在 2/3/4 个 CPU 上被观测到执行，窃取在 -smp 4 实测发生

- TLB shootdown 采用“逐核 ACK + 超时降级整刷”的协议；目标核若正处于长时间关中断的
  页表临界区（如 fork 克隆页表），发送方会打印
  `tlb: ACK timeout ... retrying as full flush`。v4.7.5 已把克隆期逐页广播改为本地
  `invlpg`、把 2MB 拆分/回收/COW 的 512 次逐页 shootdown 合并为一次整刷、让 `pt_lock`
  等待方在开中断状态下排队，并在 ACK 等待期间强制开中断；自检在多核下仍可能看到一次
  超时告警（随后整刷+重试成功）。
- **v4.10.1 定位并修复了上述抖动最常见的严重形态**：`create_user_task_from_entry()` 先
  `create_task(user_trampoline)` 就把任务挂进目标 CPU 的就绪队列并 IPI，然后才改写
  `frame[6..8]`/cr3/VMA；多核下目标 CPU 可能在这段窗口里用占位帧执行子任务，`ret` 到
  `user_trampoline` 的 `hlt` 循环（继承 IF=0），该 CPU 从此不再响应任何 IPI/tick。后果：
  `-smp 4` 约 1/4 启动丢一颗 CPU，日志反复出现 "CPU N never acknowledged a full flush"，
  启动墙钟拖到 150 s 以上（QEMU monitor 现场：RIP=user_trampoline+9、RFLAGS.IF=0、
  HLT=1）。修复方式与 v4.10.0 给 fork 的契约一致：`create_task(NULL)` 创建为
  TASK_BLOCKED、不入队，帧/cr3/VMA 全部完成后再 `sched_start_task()` 发布。修复后连续
  6 次 `-smp 4` 启动无该风暴（见 `docs/evidence/ACCEPTANCE-v4.10.1.md`）。
- **仍存在单次、可恢复的形态**：修复后的 `-smp 4` 启动仍会稳定看到约 1 次
  "CPU N never acknowledged a full flush"（发生在自检的页表用例附近，gen≈279）：目标 CPU
  正在 `map_page()` 里等 `pt_lock`，而它进入等待时 IF=0，发送方 CPU 的 TLB 请求因此
  等满一次重试预算（~2-4 s 启动墙钟）后降级整刷并继续，自检与延迟均不受影响。v4.10.1
  顺带修掉了页错误处理路径上同类窗口（`#PF` 是中断门，handler 先 `irq_enable()` 再按
  `spin_lock → irq_save` 顺序拿 `pt_lock`），但上面这个 `map_page()` 调用方仍是
  IF=0——彻底消除需要惰性/批量 TLB 失效协议（目标核在安全点自行刷新），列为后续项。

### 网络栈
- ARP: 有10分钟超时老化机制 (v4.3.2) /* FIXED (v4.3.6) */
- IPv4: 无分片重组、无 IP 选项
- TCP: 自研实现（含 SACK (v4.3.4 TCP-002) + NewReno 拥塞控制 (v4.3.4 TCP-003)），为动态连接池、固定缓冲的简化实现，端到端数据通路未经真实网卡实测，非生产级 /* FIXED (v4.5.1): TCP 连接池已动态化（原 16 连接上限已移除） */
- TCP 重传: 已接入 PIT 定时器，未经压力测试
- IPv6: v4.8.0 起收包路径真实接线：`ipv6_input()` 本地投递 → ICMPv6 Echo Reply
  （伪首部校验和自研）→ `ipv6_recv()` 队列；内核 shell `ping6 ::1` 环回 4/4 回包实测。
  仍无 IPv6 无状态地址自动配置（SLAAC）/DHCPv6/分片重组，邻居表只做最小老化；
  IPv6 端到端只在环回验证（真实链路未验证）
- DHCP: 有 REBIND，不完整
- DNS: 有 LRU cache/TTL，解析流程不完整
- AF_UNIX: 1226 行（`wc -l kernel/net/unix.c`，v4.9.3 核对；旧文档写 ~800 行），STREAM/DGRAM/close 有，引用计数有已知问题
- virtio_net: virtio-net-pci 驱动；DHCP 与 TCP/UDP echo 已在 QEMU virtio-net 下用宿主
  客户端端到端实测（KVM/TCG），真实物理网卡未验证；收包自 v4.6.0 起为 O(1) 自由链表（v4.7.6 更正旧表述）

### 文件系统
- EXT2: 单/双/三重间接块均已实现（v4.7.0 核对 ext2.c 的读/写/分配路径）；目录 create/mkdir/unlink/rmdir 已接入 VFS ops（v4.5.1）；EXT2 自身的 rename 仍降级返回 ENOSYS（v4.8.0 为 ramfs/tmpfs 真实实现了 rename，用户态 `mv` 依赖；ext2 根下跨目录 mv 仍受限） /* FIXED (v4.5.1): DOC-EXT2-WRITE */
- FAT32: 簇链验证代码存在(fat32_valid_cluster)，未经压力测试
- sysfs: 只读，SMAP bug 已修复 (v4.2.7 stac/clac + v4.3.3 copy_from_user) /* FIXED (v4.4.1) */
- devtmpfs: /dev/usb/ 节点已创建 (v4.3.2)，v4.5.0 起 read 从 HID 事件队列取数 /* FIXED (v4.5.0) */
- Journal (WAL): v4.5.0 起 ext2 全部块写入经 journal 路由（bdev+块大小匹配时）；v4.5.1 起崩溃恢复测试已接入内核自检 /* FIXED (v4.5.1) */
- fsck: 通过自检；故障注入（超级块/inode 损坏）自 v4.5.1 起接入内核自检 /* FIXED (v4.5.1) */
- squashfs: v4.8.0 起实测可用：`make sqfs` 生成 `build/aurora.sqfs`，ISO 用
  Multiboot2 `module2` 投递，内核注册只读块设备 `"squashfs0"` 并挂到 `/squashfs`，
  两个演示文件经内核/用户态 cat 字节一致读取（UEFI loader 路径无 MB2 module 列表，
  如实 skip）。只读、只支持演示镜像；读取器三个真实格式 bug（目录起始偏移/填充长度、
  header count、entry size）在 v4.8.0 修复
- ext2 磁盘根（v4.8.0）: `root=ext2[:设备]` 从 virtio-blk 盘挂 `/`；磁盘根跳过
  journal/fsck（日志说明原因），默认启动仍是 ramfs；磁盘镜像由 `make disk` 确定性生成
- tmpfs: /tmp 挂载的是真正的 tmpfs（fs.c 调用 tmpfs_init()，v4.7.0 核对）；此前文档误称回退 RamFS

### USB 子系统
- xHCI: 已合入，已修 13 个 bug (含拼写/重复定义修复 v4.4.0)
- HID 键鼠: 事件 dequeue + cycle bit 已修复
- USB 设备文件节点: /dev/usb/* 已创建 (v4.3.2)
- NVMe: BARRIER/CID/PRP 修过 6 处，未经实测

### 用户态 / ELF / 动态链接
- **用户态 TLS 基址（arch_prctl）不支持**（v4.7.7 核实）：内核栈保护依赖
  `%fs:0x28`，FS 基址必须固定；两个 GS MSR 也被 per-CPU 状态占用。`ARCH_SET_FS/GS`
  返回 ENOTSUP，`ARCH_GET_*` 返回真实基址 0。要做真正的线程局部存储，需要先把内核
  金丝雀改到 GS 段或关闭 `-fstack-protector`。
- 内核 Shell: 50 个命令条目（含 la/ll 别名；v4.8.0 新增 ping6，L7 新增 fsck）；
  用户态 Shell（v4.8.0 重写为表驱动）约 32 条分派、help 与分派同一张表（ls/cat/cp/mv/
  rm/mkdir/rmdir/touch/ps/kill/df/free/uname/bg/exec/... 全部基于真实系统调用，
  验收见 scripts/verify_s10_ushell.sh）
- KGDB 远程调试（v4.8.0）: RSP 走**第二个串口 COM2(0x2F8)**（QEMU 第二个 `-serial`），
  COM1 控制台保持轮询；需要内核命令行 `kgdb`/`kgdb=1` 触发，gdb 15.x 实测可下断点/
  单步/continue/detach。不支持硬件 watchpoint/vCont/non-stop/target XML，也没有 SMP
  stop-the-world（Ctrl-C 在 idle loop 服务）；GDB 需接 COM2 而非 COM1
- 运行时服务可见性（v4.8.0 S9）: `/proc/efi` 暴露 `mode=virtual|physical|off`、
  `regions=<n>`、`set_virtual=0x<status>`、`table/revision`，用户态可读；
  BIOS 下如实 `mode=off`
- 动态链接器 ld-so: 自研 ~1350 行，自 v4.5.1 起完整接入 exec 链（PT_INTERP + DT_NEEDED + PLT 懒绑定）；v4.6.0 曾把 PLT 蹦床栈偏移写错（差 8 字节），v4.7.0 修复后 `exec /dynhello` 实测输出 `dynamic link OK (libdyn.so)`
- 自研 libc: printf（%d/%s/%x/%p/%0Nd/%ll 等）/malloc(brk)/文件流（fopen 全模式）/errno/全套系统调用包装（mmap/munmap/msync/lseek/fstat/pipe/dup/getdents/uid/access/times/getcwd 等）；无 scanf、无 setjmp /* FIXED (v4.5.1) */
- 用户态程序：hello、shell、syscall_test（52 项断言，含 P0-1/2/3/4、seccomp ABI/fork 继承与 v4.15.0 fork+read 回填回归）、fault_test（NULL 读/取指/MAP_FIXED 回归）、cat、echo、ls、dynhello + libdyn.so + ld.so /* FIXED (v4.7.0) */

### 内核模块系统
- mod load: 需要签名，签名为 ECDSA P-256 公钥验证 (v4.2.0) /* FIXED (v4.3.6) */
- mod unload: 基于引用计数的安全卸载 (v4.3.3 MOD-003) /* FIXED (v4.3.6) */
- 示例模块: `modules/mod_hello.c`，`make modules` 构建 + 签名，默认 `make`/`make iso`
  把签名后的 `/mod_hello.ko` 嵌进镜像（v4.8.0），可在串口 shell `mod load /mod_hello.ko`；
  签名密钥是仓库内的发布测试密钥（私钥公开、无安全性），生产需替换密钥对

### 引导与硬件初始化
- Multiboot2: entry.S 含 MB2 头，grub.cfg 使用 multiboot2 指令 /* FIXED (v4.5.0): DOC-MB2 — 旧描述 "ISO 走 Multiboot1" 已过时 */
- UEFI 启动: 自研 EFI loader 已在 OVMF（OVMF_CODE_4M）+ FAT ESP 下实测启动到内核登录界面（v4.7.1；v4.8.0 实测 279/279 项自检）；修复了 SFS GUID 笔误、内核链接基址与固件保留内存冲突（改为 32 MiB）、GetMemoryMap 状态码比较、内核入口 ms_abi 调用约定。未在实体主板固件上验证 /* FIXED (v4.7.1) */
- UEFI 运行期服务（v4.7.9）: loader 在 `ExitBootServices` 后以恒等虚拟映射调用 `SetVirtualAddressMap()` 并交接 runtime 表（boot_info v3）；内核 `kernel/efi_runtime.c` 以 ms_abi 调用层实现 `GetTime`（RTC 时间源）、`GetVariable`、`ResetSystem`（关机/重启）。OVMF 实测虚拟模式生效（`set-virtual status 0x0`）；runtime 区段必须落在 0–1 GiB 内核恒等子树内，越界时 loader 如实在日志里降级为不可用。实体固件未验证
- UEFI 签名内核（v4.7.9）: loader 用自写 SHA-256 + RSA-2048 PKCS#1 v1.5 校验 312 字节 `AURSIG1` 分离签名（`make sign-kernel`）；固件 `SecureBoot=1` 或 `make uefi SB_FORCE=1` 时强制，失败打印 `SECURITY VIOLATION` 并拒绝交接。**签名密钥是仓库里的开发测试密钥（私钥公开，没有安全性），loader 自身未由固件平台密钥签名**，不构成真实 Secure Boot 链
- UEFI GOP 像素格式（v4.7.9）: 内核 `kernel/fb_format.c` 支持 32bpp BGRX/RGBX、24bpp BitMask（两种字节序）、16bpp RGB565、15bpp XRGB1555、10:10:10:2 与 padded pitch；console 与 DRM 屏幕路径全部改走它。v4.9.2 起 24bpp 与 16bpp 都有真实扫描输出证据（GRUB/VBE 24bpp；内核 DISPI 编程的 RGB565 16bpp，见 `scripts/verify_m8_fb16.sh`），仍未在实体显卡上验证。loader 另把 framebuffer 映射进内核半区 PML4[256] 并交接虚拟地址（修掉 exec() 地址空间只共享 0–1 GiB 恒等子树导致的用户任务缺页）
- 多 ESP / 多路径（v4.7.9）: loader 枚举所有 SimpleFileSystem 卷并尝试 loader 同目录、`\boot\kernel.elf`、`\kernel.elf`、`\EFI\AURORA\...`、`\EFI\BOOT\...`、`\aurora\...` 及大写变体；全部失败时明确报 `kernel image not found on any SimpleFileSystem volume` 并拒绝交接。没有 `LocateHandleBuffer` 的固件回退到只用 loader 自身卷
- GOP framebuffer: drm_init_gop 走通，BIOS 引导不会用上；v4.7.9 起固件非 32bpp 模式也走 `fb_format` 打包，不再假设 32bpp BGRA
- HPET: acpi.c 能解析，未实际做定时器
- TSC 校准: 使用 PIT 轮询方式，回退值 2GHz

## 项目自承限制

| 编号 | 限制 | 状态 |
|------|------|------|
| LIM-001 | SMAP/SMEP 依 CPUID 启用（QEMU 需 `-cpu max` 才暴露） | 已按能力启用 |
| LIM-002 | SEEK_END 仅 RamFS 有效 | 已修复 (v4.5.1)：SEEK_END 统一走 inode->size |
| LIM-003 | EXT2 三重间接块不支持 | 已修复（v4.7.0 核对：读/写/分配三条路径均实现） |
| LIM-004 | VIRTIO_NET O(n) 扫描 | 性能差 |
| LIM-005 | 无自动化压力/网络测试框架 | 已实现（L6）：`scripts/net_bench.py` 吞吐/时延/并发/丢包四段基线 + `scripts/verify_l6_network.sh` 断言，基线落在 `docs/evidence/L6-network-baseline.{json,md}` |
| LIM-006 | /dev/usb 节点未创建 | 已修复 (v4.4.0) |
| LIM-007 | 三 RISC 架构仅 bootstrap-only 端口 | 未实现（诚实降级） |
| LIM-008 | GUI 无上层应用 | 已实现（L3）：Aurora Edit 文本编辑器跑在合成器上，PS/2 键盘经 `drm_keyboard_focus_owned()` 路由到焦点窗口，QMP 注入按键可见文本、脏标记与光标移动（证据 `docs/evidence/L3-edit-window.png`） |
| LIM-009 | 无软中断/下半部（softirq 仅占位设计，可推迟工作已被 sleep guard 覆盖） | 未实现（有意延后：无运行时验证条件不冒险） |
| LIM-010 | futex 超时/唤醒区分 | 已修复 (v4.5.1)：FUTEX-002 超时强制 + was_woken 区分；仍存差异：CLOCK_REALTIME 语义按单调 tick 解释、requeue 计数经 utime 槽（非标准） |
| LIM-011 | swap 换页（内存热插拔仍不支持） | 已实现 (v4.5.1)：匿名页换出/换入，内核保留内存后备（非磁盘交换分区） |
| LIM-012 | doc-check 依赖真实 QEMU/OVMF 启动（约 4 次），无 QEMU 的环境只能跑 `--allow-missing-block` 的降级模式 | 设计如此（S8 要求从构建产物反查） |
| LIM-013 | KGDB 需要第二个串口 COM2 与 `kgdb` 内核命令行；gdb 不支持 vCont/非 stop 模式 | v4.8.0 设计边界（见 S2 证据） |


## L5 复盘：七个编码陷阱（全部已修复，留作参考）

L5 曾经的最大障碍是「签名自研工具产出的 blob 被固件拒绝，但 OpenSSL 验得过」。
逐个与参考实现（efitools `sign-efi-sig-list`、sbsigntools `image.c`/`idc.c`）逐字节对拍，
一共挖出 7 个真实缺陷——都不是算法错，而是**编码形态**错：

| # | 位置 | 错误 | 正确 |
|---|---|---|---|
| 1 | `.auth` 文件 | 只写认证描述符 | 描述符 **+ 载荷本身**（固件重建签名内容时取描述符之后的字节） |
| 2 | PKCS#7 外层 | 套 CMS `ContentInfo` | **裸 SignedData** |
| 3 | 证书集合 | 内嵌三级链 | **只放签名证书**（链由固件用已存 PK/KEK 自建） |
| 4 | 变量 GUID | db/dbx 用全局 GUID | **`EFI_IMAGE_SECURITY_DATABASE_GUID`** |
| 5 | dbx 调用点 | 重构时被覆盖成死代码 | 恢复调用（验收脚本靠「下一轮必须被拒」抓到） |
| 6 | PE 摘要 | 尾部 region 从末节末尾算起 | 从**已哈希字节数累加值**算起（sbsigntools `image_find_regions`） |
| 7 | `messageDigest` 属性 | 对完整 IDC TLV 求哈希 | 对 **IDC 的值**（去掉 `30 xx` 头）求哈希——`IDC_get()` 会先剥掉 TLV 头 |

第 6、7 条是最后两块拼图，都属于「文档没说、只能看实现」的细节：
第 6 条让镜像摘要与 sbsign 逐字节一致；第 7 条是 `PKCS7_verify` 静默失败的真凶
（此时镜像哈希检查已通过，所以不会报 hash mismatch，最难定位）。

结论：`tools/secboot.py` 产出的 loader 签名现在**被 sbverify 与 OVMF 同时接受**，
L5 不再依赖任何外部签名工具（sbsign 仅作为可选的交叉验证手段保留）。

## 文档数字口径（由 `make doc-check` 从构建产物反查校验）

<!-- DOC-NUMBERS: subset checked by `make doc-check`; each value must equal the build artifact -->
bios_smp1=324
uefi_smp1=325
<!-- /DOC-NUMBERS -->

完整机器可读块在 README.md；本文件只声明与限制说明直接相关的子集。

## 统计

| 状态 | 数量 | 说明 |
|------|------|------|
| CRITICAL (不可用) | 2 | GUI 应用生态（输入/窗口已可用，无应用）、三 RISC 完整移植 |
| PARTIAL (简化/未压测) | 7 | TCP(真实网卡未验证)、virtio_net(真实网卡)、USB 存储、大文件 EXT2 写入压测、AF_UNIX 引用计数、DHCP/DNS 完整流程、SMP 实机；UEFI 运行期服务(仅 OVMF 实测)与签名内核(开发测试密钥)随 v4.8.0 文档口径调整移入下文——它们仍是"简化/未生产化"而非"不可用" |
| 已修复 (v4.6.0, 深度审查批次) | 24 Critical 完成代码级修复；High/Medium 大部分修复 | 详见 docs/archive/FIX-REPORTS-INDEX.md（含未修复/部分修复/明确限制清单与逐项运行时验证状态）；本文件自检数字以启动横幅 `All Tests Passed (N executed, M recorded, 0 failed)` 为准，并经 `make doc-check` 反查 |
| 1.0 S 级差距（v4.8.0 完成） | S1–S10 全清 | 每项有 `scripts/verify_s*.sh` 验收脚本与 `docs/evidence/S*.md` 证据；清单见 docs/ROADMAP.md |

---

## v4.13.0（2026-12-19）状态登记

### 已补齐的边界声明

- **shell `guest` 与 root 不再能力等价**：`mod` / `blktest` / `blkverify` /
  `fsck` / `kill` / `poweroff` / `reboot` 为 root-only（guest 执行返回
  `permission denied (root only)`）。`guest` 仍是 **无口令的受限账号**，日常
  命令（文件查看/exec 用户程序等）可用；VFS 权限检查已对目录修改类操作生效
  （`mkdir/rmdir/unlink/rename/symlink/open(O_CREAT)` 需父目录 W|X，
  `chmod/fchmod` 仅 root 或 owner）。
- **默认内核 shell 任务仍以 euid 0 运行**：权限分级只针对上述 shell 内建命令；
  用户态进程的 uid/euid 由用户程序自行设置（内核不强制降权）。

### v4.13.0 仍未做 / 已知残留（如实登记）

以下条目来自 2026-12-13 深度审计报告（P2/P3）与核验报告 §7，本批未改代码：

- **P2-1** 完整 W^X 恒等映射（0..1GiB 仍为 RWX 直接映射；仅拒绝<1GiB的 user 映射）；
  0 页拆分未做。
- **P2-2** KASLR 目标未对照 E820/MB2 内存地图校验（仅看 mem_upper/kernel_end）。
- **P2-3** COW 快路径不校验叶 PTE_USER；**P2-4** `pt_lock` 保留「先锁后 CLI」
  （P0-5 有意设计，注释在案）；**P2-5** `user_page_present` 无锁遍历页表。
- **P2-8** shmat 显式地址重叠检查；**P2-9** sleep_mutex 不响应信号/持有者死亡不释锁；
  **P2-10** pid_lock 扫描热路径。
- **P2-15** syscall 层 STAC 窗口仍覆盖整个 VFS 调用（VFS 内部已有 staging buffer）。
- **P2-19** procfs 分页读每页重生成（procfs.c 无稳定游标）。
- **P2-21** fsck_fat32 目录扫描栈固定 256 项；**P2-22/23/24/26** ext2/journal 写失败检查、
  悬空目录项与 journal 兜底分类。
- **P2-28** UDP 收包 >2048 字节截断且无 MSG_TRUNC。
- **P2-29** AF_UNIX 引用计数已在 v4.13.0 拆分 owner/op（P0-4）；本条关闭。
- **P2-30/31/32** xHCI CSZ=1、USB BOT STALL 恢复、xHCI Interval 速度换算（实机项）。
- **P2-35** KGDB `Z0/z0/b/d` 地址校验；**P2-36** 模块依赖缓存 UAF；
  **P2-37** sh_spawn 重定向 fd 安装时序；**P2-39** pthread_cancel 唤不醒阻塞等待者；
  **P2-40** ld-so 主程序 dynamic 表校验。
- **P2-43/44** 分发包内历史产物与 `kernel/ext2_image.c` 入库形态。
- **P3 全量**：× 号清单见深度审计报告 §6；本批仅顺带修正与改动面直接相关的
  项（guest 权限、P2-11 停止态、P2-38 libc 堆锁、P2-42 .dockerignore、P2-45 门禁
  CI、P2-46 architecture.md 旧口径）。
- **核验报告 §7**：#1 组杀截断/EPERM、#2 `g_create_task_errno` 全局变量、#3
  `tlb_defer_lock` 两种序、#4 CHANGELOG 笔误、#5 mem.h 注释、#6 recv 错误归一、
  #7 FIONREAD 计入编辑行、#8 /dev/random 20-tick 降级、#9 §11.2 盖章撕裂读。

### v4.13.0 第二批已关闭（2026-12-19）

P2-8 / P2-19 / P2-21 / P2-22 / P2-23 / P2-24 / P2-25 / P2-26 / P2-27 / P2-28 /
P2-33 / P2-34 / P2-35 / P2-36 / P2-37 / P2-38 / P2-39 / P2-40 / P2-41 / P2-42 /
P2-45 / P2-46，以及核验报告 §7 #2/#3/#4/#5/#7。**仍未修**只剩：P2-1（完整 W^X
恒等映射）、P2-2（KASLR 对照 E820/MB 地图）、P2-3（COW 快路径 PTE_USER 校验）、
P2-4（pt_lock 有意例外）、P2-5（user_page_present 无锁遍历）、P2-9（sleep_mutex
信号/死亡处理）、P2-10（pid 扫描性能）、P2-15（STAC 宽窗口）、P2-30/31/32
（xHCI/USB 实机项）、P2-43/44（分发形态/大生成物入库）与 P3 §6 全量。

### v4.13.0 第三批关闭（2026-12-19）

P2-3 / P2-5 / P2-15 / P2-30 / P2-32 与 P3 #2/#3/#4/#6/#9/#13/#14/#16/#18/#42/#44/#47；
P2-4 为已论证的有意例外（`pagetable.c` 注释，配合 P0-5 的 TLB ACK 饥饿设计）。
**仍未修**：P2-1（完整 W^X 恒等映射）、P2-2（KASLR 对照 E820/MB 地图）、
P2-9（sleep_mutex 信号/持有者死亡）、P2-10（pid 扫描性能）、P2-31（USB BOT
STALL 恢复——驱动无 EP0 控制传输 API）、P2-43/44（分发形态/大生成物入库），
以及 P3 §6 其余条目（约 42 条，主要是实机驱动、性能与测试工程）。


---

## v4.14.0（2026-12-19）状态登记

输入是 2026-12-19 的《AuroraOS 首发正式版·终极审查报告》（审查对象为 v4.13.0
快照；4 项 P0、10 项 P1、P2 全表与发布流程项）。本节只登记**修复后仍成立**的
限制与边界；逐条修复明细见 `CHANGELOG.md` 的 v4.14.0 小节。最终自检计数与
仍未关闭的条目以主代理实机回归后的清单为准。

### 已关闭、不再作为限制（避免旧文误导）

- **P0-1 journal 提交记录栈越界读**：commit 记录改由按块大小分配的清零缓冲
  承载，不再从 32 字节栈对象按 block_size 越界读。
- **P0-2 journal 崩溃恢复 / 启动期 fsck**：dirty 分支的恢复路径可达，启动期
  WAL 回放与 fsck 不再因初始化标志时序被跳过。**同批根因**：descriptor/commit
  的 CRC 把 checksum 字段本身算进去，导致所有回放校验必失败——已修复；P1-5
  改为 commit 记录落盘后先推进 head 再 checkpoint（已提交事务在毒化路径可达）；
  P2-12 自测改为隔离句柄、不再抢占全局 journal 单例；新增「dirty journal 重启
  回放」自检（自检 +1）。
- **P0-4 首跑任务 FPU 残值**：三个首跑 trampoline 在进入任务前恢复
  `current->fpu_state`（fxrstor64）；新任务首次上 CPU 不再继承同一 CPU 上一个
  任务的 XMM/YMM 状态。
- **P2-19 `.bootstub` 永久 RWX**：`.bootstub` 改为独立的 2 MiB 对齐 R E 段；
  启动后由 `entry.S` / EFI loader 改为 RW+NX 并启用 `EFER.NXE`，链接器
  `LOAD segment with RWX permissions` 警告消失。`gdt_descriptor`、kgdb 两条
  `movabs` 与 `.bootstub` 的绝对指针表（`__lma_* = ABSOLUTE(...)`、GDTR 基址
  运行时填写）已消除真实 textrel：最终 ELF 的 `.rela.dyn` 中指向 `.bootstub`
  的重定位为 0（用 ELF 解析脚本核验）。GNU ld 仍对 `.bootstub` 打印一条
  `relocation against __lma_* ... creating DT_TEXTREL` 的保守诊断——这是
  bootstub 引导期自重定位布局触发的链接器告警，最终产物里没有对应的动态
  重定位，也不影响运行期 NX。该页必须保留可写（内含引导页表），所以结果是
  RW+NX 而非 RO+NX；其余 2 MiB 恒等大页的旧债见下。
- **P2-10 symlink 持久化口径**：ramfs/tmpfs 的内存 symlink 仍支持；ext2/FAT32
  不支持持久 symlink，`vfs_symlink` 改为返回 `EOPNOTSUPP`（不再在磁盘上留下
  空普通文件）；squashfs 只读镜像里的 symlink 可解析。
- **P2-7 / P2-15 / P2-20**：sleep_mutex 阻塞者收到 SIGKILL 可退出；`fd_send`
  先清槽再释放（关闭 UAF 窗口）；`lock` 改为 root_only。
- **P2-17 UEFI ISO 无显示** 与 **P2-21 squashfs/ISO 时间戳漂移**：见下方边界；
  两者都**不是**无条件承诺。

### 账号与权限边界（P0-3 修复后仍成立）

- **guest 已真实降权**：`guest` 会话固定 uid/euid/suid/fsuid=1000、
  gid/egid/sgid/fsgid=1000、零 capabilities。内核 shell 的所有内置命令（包括
  重定向、Tab 枚举、/tmp pipeline 临时文件与 root_only 表）都在会话凭据下执行
  并真实走 VFS 的 DAC：guest 无法删除/改写 root 拥有的文件，也不能在根目录
  创建条目；`sh_spawn`（动态/静态两路）在发布子任务前把完整凭据写入子任务；
  `/tmp` 为 01777，其中新建文件的属主为当前 fsuid/fsgid。`root` 会话保持 uid 0。
- **仍不是多用户安全系统**：`root` 口令只是编译进 `kernel/shell.c` 的单个
  SHA-256 摘要（默认口令见 README/代码注释）；没有口令数据库、没有失败次数
  限制、没有审计、没有用户命名空间。能修改内核镜像或已经拿到 root 会话的人
  不受这套边界约束；`guest` 降权只约束经过 shell/内核入口创建的进程，**不是**
  针对恶意内核代码、物理访问或固件层的安全边界。
- `lock` 自 v4.14.0 起为 root_only（guest 调用返回权限拒绝）；它仍只是屏幕锁，
  不是认证边界：没有口令数据库，`reboot`/`poweroff` 为 root-only，可清掉锁屏。
- root-only 命令集合（v4.14.0）：`lock`/`mod`/`blktest`/`blkverify`/`fsck`/
  `kill`/`poweroff`/`reboot`；其余文件类命令的权限由 euid/uid 与 VFS 的 DAC
  判定。
- 设备与 /proc 权限（v4.14.0）：`/dev/sd0`、`/dev/usb/kbd0`、`/dev/usb/mouse0`
  为 0600；其余伪设备 0666；`/proc/kmsg` 的读请求对 guest 返回权限拒绝。
- ~~**sticky 位尚未在 VFS 强制（v4.14.0 新登记）**~~ **已在 v4.15.1 修复（P3-20）**：
  VFS 的 unlink/rmdir/rename 现在对 mode 含 01000 的目录执行“仅文件属主/目录属主/
  root 可删除/改名”的限制。

### 模块签名与 Secure Boot 的演示性质（未变）

- `tools/keys/module_signing_key.hex` 是**仓库内公开的测试私钥**，内核嵌入其
  对应公钥。签名验证（ECDSA P-256 + SHA-256、RFC 6979 向量通过）真实，未签名/
  篡改模块仍然 fail-closed；但**任何拿到仓库的人都能签出被接受的模块**，因此
  它不构成对恶意模块的信任边界。正式部署用 `make module-rotate` 或
  `tools/module_sign.py gen-key` + `emit-header` 换入不在仓库里的密钥对。
- 自研 EFI loader 的 Secure Boot 测试密钥（`tools/keys/aurora_test_signing_key.json`
  等）同样是公开的开发测试材料：loader 自身未由平台密钥签名，**不构成真实
  Secure Boot 信任链**；实体固件/实体 Secure Boot 链未验证。

### KASLR 熵（P3，登记保留）

- 内核 KASLR 的 slide 候选最多 64 个 2 MiB slot（`kernel/entry.S` 的上限），
  即 **≤6 bit 熵**；RDRAND 只采一次、失败不重试。它能抬高盲目定位内核的门槛，
  但**不是**针对本地信息泄露/侧信道/暴力探测的防护。
- KASLR 目标仍未对照 E820/Multiboot2 内存地图校验（v4.13.0 P2-2 仍开）。

### UEFI ISO 的显示 / serial 边界（P2-17 修复后）

- ISO 的 UEFI 启动走 GRUB→multiboot2→kernel。v4.14.0 的 grub.cfg 增加 EFI
  分支：先启用 COM1 串口并保留 console+serial 输出，`insmod all_video`（UEFI
  上即 efi_gop），按 `1024x768x32,800x600x32,640x480x32,auto` 选择固件支持的
  模式，仅在 `terminal_output --append gfxterm` 成功时 `set gfxpayload=keep`
  把 framebuffer tag 交给内核。
- **v4.14.0 实测（OVMF + GRUB ISO）**：不再出现 `no suitable video mode
  found`；GRUB 从候选列表选中 800×600、24bpp 的 GOP 模式，内核打印
  `drm: GOP framebuffer 800x600 24bpp initialized` 与
  `drm: compositor initialized`，自检 **324/324 PASS**（与 BIOS 单核同数）。
  注意这是固件 GOP 提供的 24bpp 帧缓冲，不是 BIOS 的 VBE 模式。
- **仍成立**：若固件没有可用的 GOP 视频模式（或 QEMU 以 `-vga none`/
  `-nographic` 之类启动而没有 VGA 设备），gfxterm 初始化失败，菜单与内核输出
  只剩串口/固件控制台，GUI 不可用；串口自检仍应通过。物理主板固件未验证，
  只测了 OVMF（QEMU）。
- BIOS 默认路径仍是 VGA 文本控制台（不向内核传 framebuffer tag）；需要 BIOS
  图形输出时仍用 `make iso GFXPAYLOAD=...`（VBE），与之前一致。
- 自研 loader 路径（`make uefi` + FAT ESP）与 ISO 的 GRUB 路径是两条独立
  启动链，自检计数不同（以启动横幅为准）。

### 可复现构建的范围（P2-21 修复后）

- `build/aurora.sqfs`：staging mtime 固定为 2026-01-01 01:01:01 UTC
  （`SOURCE_DATE_EPOCH` 可覆盖），`umask 022`、`-all-root`；mksquashfs 传
  `-mkfs-time`（必需；squashfs-tools < 4.4 直接失败）、`-all-time` 与
  `-processors 1`（本机支持时）。脚本读取 `SOURCE_DATE_EPOCH` 后即 `unset`，
  **不**把它和命令行时间选项同时交给 mksquashfs（4.6+ 视为致命冲突）。同一
  mksquashfs 版本 + 同一输入 → 字节一致。
- `os.iso`：`iso/` 暂存树 mtime 固定到同一 epoch，`SOURCE_DATE_EPOCH` 传给
  `grub-mkrescue`，并以 `TZ=UTC` + 仅构建期的 `build/fixed_time.so`（LD_PRELOAD
  垫片，自写 `scripts/fixed_time.c`，不链接进内核）让 grub-mkrescue 的 `time()`
  返回固定 epoch。原因：上游 GRUB 2.12 的 grub-mkrescue 不认 `SOURCE_DATE_EPOCH`，
  会把 `time(NULL)` 写进卷日期与时间戳 UUID（EFI core 内嵌 + `.disk/<uuid>.uuid`
  文件名）。**该垫片依赖 glibc 的 LD_PRELOAD（本项目支持的 Ubuntu/Debian/WSL
  构建环境）**；在其它 libc/静态 grub-mkrescue 环境下不保证 ISO 字节一致。此外
  内核二进制必须未变（同一提交/工具链，并**显式导出** `SOURCE_DATE_EPOCH`；
  该条件在 v4.15.0 更正：原文"同一 UTC 日期"不成立，见下文 v4.15.0 小节）。
- `scripts/normalize_iso.py`（v4.14.0 追加，仍是自写工具）：grub-mkrescue
  自己创建的 `/.disk/...`、`/System` 等目录的 mtime 取自构建时钟，且
  mformat/mcopy 生成的 `efi.img` 空闲簇与 ISO 中 `efi.img` 后的未引用填充
  区带有进程内存残值——只靠 fixed_time.so 仍会漂移。脚本把 ISO9660 目录
  记录与 Rock Ridge `TF` 时间戳钉到 `ISO_EPOCH`（只改日期字段），只清零
  FAT 项为 0 的空闲簇和目录树/引导目录/CE 均未引用的填充扇区。本机
  （Ubuntu 24.04 工具链）实测连续两次 `make iso`：`build/aurora.sqfs`
  与 `os.iso` 的 sha256 两次均逐字节一致；归一化后的 ISO 仍通过
  OVMF+GRUB 实机启动（324/324，GOP 800x600 24bpp）。
- 不保证跨编译器/链接器/binutils/squashfs-tools/grub/xorriso/mtools 版本、
  跨源码路径、跨 locale 的一致；`GIT_HASH` 随提交变化，`git` 不可用时为
  `unknown`；构建整体串行（`.NOTPARALLEL:`），`-j` 不会加速。

### 已知限制 / 未覆盖验证条件（v4.14.0 最终清单；不是未修 P0/P1/P2）

以下均**不是**本批未修的发布阻塞或 P1/P2 缺陷，而是保留的已知限制或尚未覆盖的
验证条件（主代理回归后的最终清单）：

- **TCP 关闭**：`tcp_close` 在发送队列满时 FIN 可能被丢弃，而状态仍进入
  FIN_WAIT1（由 reaper 兜底回收）；TIME_WAIT 收到 RST 不拆除（无害）。
- **futex / pthread 取消粒度**：futex 等待按 50 ms 切片、每片调用
  `pthread_testcancel`，N 线程锁竞争时存在周期性唤醒；取消路径可能泄漏
  `PTHREAD_MAX` 槽位。**用户态 pthread 由非 leader 线程创建线程的路径未完整
  验证**。
- ~~**sticky 位**：`/tmp` 的 01777 已设置，但 VFS 的 unlink/rename 尚未执行
  sticky 的删除限制~~ → **v4.15.1 已强制（P3-20）**。
- **真机 / 外设未覆盖**：除 QEMU（BIOS + OVMF）外，实体机、真实 NVMe/USB
  设备、实体网卡互传、实体主板固件与实体 Secure Boot 链、GUI 逐帧目视均未
  验证；NVMe 与 USB 存储只在 QEMU 模拟设备上回归。真实硬件上仍可能暴露
  virtio/NVMe DMA 超时或 xHCI 兼容性问题。
- **旧债（v4.13.0 及更早小节登记的未做项）**：完整 W^X 恒等映射、KASLR 对照
  E820/Multiboot2 内存地图等长期项**仍按 v4.13.0 小节原文保留**（它们不属于
  本批终极审查报告 §3/§4/§5 的 P0/P1/P2 清单，未在本批宣称关闭）；审查报告
  §6 的其余 P3 备忘（`tcp_close`、futex、W^X 恒等映射、ld.so/libc 细项等）同样
  继续登记为后续工作。

---

## v4.15.0（2026-12-19）状态登记（v4.14.0 终极发布审查报告修复后）

输入：2026-12-19《AuroraOS v4.14.0 首发正式版 · 终极发布审查报告》(审查对象
`ce05360` / `v4.14.0`)。全部 P0×3、P1×11、P2×19、P3×24 与发布工程项已按源码
逐条修复（逐条说明见 CHANGELOG v4.15.0 与源码 `FIXED (v4.15.0)` 标注）；
`make doc-check` 实测 32 OK / 0 FAIL / 0 WARN / 0 PENDING。

### 已关闭（不再作为限制）

- **P0-1 COW/SMAP**：#PF 的内核态写故障在「present + PTE_USER + PTE_RW 已清」
  时按 COW 解析（与用户态同路径）；已是可写用户页的内核态写仍判 SMAP 违例。
  新增 ring3 回归（fork 后 `read()` 回填 fork 前触碰过的缓冲，2 条断言）。
- **P0-2 / P0-3**：ext2 三个目录遍历器有块级前进保证；`ext2_create` 出错回滚
  作用于 journal 队列里的内存块拷贝（不再直读磁盘）。
- **P1-A / P1-B / P1-C / P1-E / P1-F / P1-G / P1-H / P1-I / P1-J**：见 CHANGELOG。
- **P2 全表 / P3 全表**：见 CHANGELOG；其中 P3-21 仅为"登记"项，见下。
- **可复现构建条件（P1-D3）**：唯一成立的充分条件是显式导出
  `SOURCE_DATE_EPOCH`（发布固定 `1767229261`）。未导出时 `BUILD_TIME` 回退
  `__TIME__`，同一 UTC 日期的两次 clean 构建 `kernel.elf` 哈希不同（v4.14.0
  README 写的"同一 UTC 日期或显式 SOURCE_DATE_EPOCH"已删除）。`build.yml`
  新增门禁：两次 clean 构建的 `os.iso` 与 `build/aurora.sqfs` 必须逐字节一致。
- **发布工件（P1-D1/D2）**：发布包内模块改为已签名
  `build/modules/signed/mod_hello.ko`（`module_chain.py audit` 通过）；
  `build/disk.img` 在当前环境（Ubuntu 24.04 / e2fsprogs mke2fs）实测 sha256 =
  `37095a9d655eb37de189f7ba50092cae2a6a6b209fd049513b830f4ab9b61c56`，与 v4.14.0
  RELEASE-NOTES 原值一致。**v4.15.1 复核（P2-6）**：从干净树重新 `make disk` 得到
  的 `build/disk.img` 即为此哈希，且两次独立运行逐字节一致；v4.15.0 发布包中随附的
  `disk.img`（`7f2fc239…`）是打包时带入的旧产物，v4.15.1 发布包已由两次 clean
  构建重新生成并核对（见 `release/RELEASE-NOTES-v4.15.1.md`）。外部审查报告中出现的 `9ceb5436…` 来自另一发行版的
  mke2fs：**该哈希只对"同一脚本 + 同一 e2fsprogs 版本"可复现**，跨发行版
  mke2fs 会改变空闲块/inode 表填充字节，脚本层面无法归一化；发布说明已如实
  标注这一环境依赖，不再声称"跨环境确定性不变"。

### P3-21 登记（未改行为）

- 熵源一次性播种（`kernel/aslr.c`），`/dev/random` 与 `/dev/urandom` 同源同流；
  ASLR/KASLR 与随机数只适合作为演示级熵，不构成密码学强度（与 KASLR ≤6 bit
  上限一同保留在 LIMITATIONS）。

### 已知限制 / 未覆盖验证条件（v4.15.0 最终清单；不是未修 P0/P1/P2）

- **未新增实体机验证**：NVMe/USB/xHCI/物理网卡/实体 Secure Boot 只在 QEMU 覆盖；
  本批新增的 NVMe fence-before-free、xHCI 锁内拷贝、virtio-net VLAN 解复用
  仅在代码与静态门禁层面验证，无对应故障注入/硬件回归脚本。
- **IPv6 无分片重组**：P3-17 之后非首片/待重组分片被明确丢弃（不再误当完整
  报文交付）；完整重组仍未实现。
- **TCP 零窗口 persist**：实现了 500 ms 周期的零窗口探测（纯 ACK，seq=SND.UNA-1）；
  未实现指数退避（RFC 1122 允许 5 s..60 s 的增长曲线）。
- **用户态 pthread**：`pthread_cond_wait` 取消会先重新持有互斥锁再执行清理；
  `pthread_join` 对非创建者返回 ESRCH。主线程槽已移出 `PTHREAD_MAX` 池
  （8 个可创建线程）。取消仍是延迟式（无异步取消）。
- **AF_UNIX**：bind 对绝对路径检查父目录写+搜索权限（父目录不存在时按抽象
  命名空间放行）；connect/sendto 按 owner/group/other 的写权限检查；不创建
  真正的 socket inode，因此 `ls -l` 看不到 socket 文件。
- **RTC 世纪寄存器**：仅当 0x32 读出 19..29 的合理值才采用，否则沿用 2000+。
- **测试密钥**：`tools/keys/sb/PK.key|KEK.key|db.key`、`module_signing_key.hex`
  与 `aurora_test_signing_key.json` 均为公开测试材料（等同已泄露），正式部署
  必须整套换钥；仓库无法用 git 记录 0600 权限（检出后为 umask 结果），
  `make module-audit` 会对过宽权限告警。
- **既有长期项**仍按 v4.13.0/v4.14.0 小节原文保留（完整 W^X 恒等映射、KASLR
  对照 E820/Multiboot2 内存地图、sticky 位在 unlink/rename 的强制、futex
  50 ms 切片、ld.so/libc 细项等）。
