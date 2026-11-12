# AuroraOS 已知限制 (v4.8.0)

## L 系列进度（2026-11-11，未打 tag，工作分支）

| 项 | 状态 | 证据 / 说明 |
|---|---|---|
| L1 KASLR | **已完成** | 内核以 PIE 链接（`ld -pie`），`kernel/entry.S` 32 位 stub 把镜像搬到随机 2 MiB 对齐基址、处理 `.rela.dyn`、重建恒等页表；UEFI loader 在 C 里做同样的 C 代码路径。启动日志给出真实 slide / runtime base / 重定位条数（BIOS 与 UEFI 两条路径实测：slide 0x2800000/0x3c00000/0x5e00000…，461 条 RELATIVE，0 skipped）。新增 `kaslr_selftest`（5 项）。`tools/elf_embed_relocs.py` 解决 GRUB 拒绝 SHT_RELA 的问题。 |
| L2 USB 存储 | **已完成（验收 10/10）** | `scripts/verify_l2_usb_storage.sh` 全绿：INQUIRY / READ CAPACITY / READ(10) 扇区 0 签名 0xaa55 / `sd0` 注册 / `/dev/sd0` / FAT32 挂载 `/mnt/usb` / getdents 列出文件与子目录 / `cat` 返回与主机写入完全一致的字节。过程中修掉 10 个真实缺陷，其中 4 个是「USB 栈从未真正枚举过设备」的根因（HCSPARAMS1 位域使 MaxPorts 恒 0、Slot/EP 上下文位域、上下文 64 B 对齐、TRB 环 16 B 对齐），以及 **DMA 目标不得落在内核栈**（13 字节 CSW 写进调用者栈帧，破坏返回地址，数分钟后表现为无关代码的 #UD）。 |
| L3 GUI 应用 | **基本完成（输入链路待复测）** | 新增窗口系统调用 340–347（create/map/text/fill/present/poll/move/destroy），窗口像素缓冲直接映射进用户地址空间，输入经每窗口环形队列投递，进程退出自动回收窗口。`userspace/edit.c` 是真实文本编辑器（行号栏、光标、状态栏、方向键/Home/End/PgUp/PgDn、插入/退格/删除/换行/制表、Ctrl+S 保存、Ctrl+Q 退出）。证据 `docs/evidence/L3-edit-window.ppm`（QEMU QMP 截屏，可见标题栏/行号 1–9/正文/状态栏）。启动自检 3 项全 PASS。**待复测**：QMP 注入按键进应用后进程是否稳定（一次运行出现 QMP 管道断开，尚未判定是应用侧还是注入侧）。 |
| L4 模块签名 | **工具链就绪，CI 未跑** | `tools/module_chain.py`：init/sign/emit/verify/audit/rotate/revoke，基于项目自研 ECDSA P-256 + SHA-256；key id 由公钥派生；manifest 记录明文与签名摘要；`audit` fail-closed（header↔key↔模块↔吊销状态，`--strict` 时校验私钥权限）。`scripts/ci_module_signing.sh` 12 步门禁（含篡改、权限过宽、吊销三种必须失败的情形）。**尚未执行**（沙箱中断）。 |
| L5 Secure Boot 全链 | **已完成（五段验收 RESULT: PASS）** | 工具链 `tools/asn1_der.py` + `tools/secboot.py`：PK/KEK/db 密钥体系、Authenticode、`EFI_SIGNATURE_LIST`、`EFI_VARIABLE_AUTHENTICATION_2`、rotate/revoke/dbx。**本轮定位并修掉五个真缺陷**（全部靠与 efitools `sign-efi-sig-list` 逐字节对拍）：① `.auth` 必须=**描述符+载荷**（固件重建的签名内容是 `Name‖Guid‖Attrs‖TimeStamp‖描述符之后的字节`，漏载荷=让它验空）；② PKCS#7 必须是**裸 SignedData**，不能套 CMS `ContentInfo`；③ 每个变量只放**一张证书**；④ **db/dbx 属于 `EFI_IMAGE_SECURITY_DATABASE_GUID`**（不是全局 GUID，这正是 `EFI_INVALID_PARAMETER` 的根因）；⑤ `aurora_apply_dbx()` 在重构 `aurora_enable_secureboot` 时**丢了调用点**，函数成了死代码。**实测 `scripts/verify_l5_secureboot.sh`（OVMF secboot + 空 VARS）**：A 首启格式化存储 → B **3/3 认证写被固件接受**（PK/KEK/db 均由自研工具生成）→ C `uefi: secureboot=1 policy=1 kernel_sig=1`，内核 303 项自检全过 → D 未签名 loader 被拒（`Access Denied`）→ E dbx 写入 `status=0` 且**下一次启动签名 loader 被拒**。**唯一保留项**：loader 的 PE 签名由 sbsign 产出——自研 `sign-pe` 的签名能被自研 verifier 与 OpenSSL 验证，但摘要与 sbsign 在**含节表空洞**的镜像上不一致（`sbverify` 报 hash 不匹配；已排除 16 种口径组合，含/不含空洞、哈希到 `SizeOfHeaders` 或节表末尾、跳过/清零校验和与证书目录项）；试过把节对齐改 0x200 消除空洞，会破坏转换器「RVA==文件偏移」的设计前提，已回退。 |
| L6 网络压测 | **已完成（基线可复跑）** | `scripts/net_bench.py`：一次启动内测四段——TCP 持续吞吐（4 MiB 流水线回显）、TCP 往返时延（120×64 B，p50/p95/p99/max）、4 路并发（服务端 accept 上限）、UDP 丢包与时延（400×512 B）。结果为机器可读 JSON + Markdown 摘要（`docs/evidence/L6-network-baseline.{json,md}`），`scripts/verify_l6_network.sh` 逐项断言下限，实测通过：吞吐 0.072–0.09 MiB/s、RTT p95 20.3 ms、并发 48.8 rt/s、UDP 400/400 零丢包。**已知特性**（已记录，非缺陷）：RTT 恒为约一个时钟节拍（20 ms），因为 `net_poll()` 只在 idle 循环里、且循环末尾 `hlt` 等到下一次中断才再轮询，所以吞吐被「每拍一个窗口」限住；若需提升应改为接收中断驱动或在有活动连接时跳过 `hlt`，属性能优化，不在本阶段验收范围。 |
| L7 断电注入 + fsck | **已完成（三段验收全绿）** | 新增 `kernel/fsck_fat32.c`（FAT32 在此之前**完全没有**一致性检查）：解析 BPB 校验几何 → 缓存并比对全部 FAT 副本 → 从根目录遍历，校验目录项簇号、探测链环与交叉链、统计孤儿簇 → 修复（截断到环点/交叉点、清掉指向空闲或越界簇的目录项、回收孤儿簇、重算 FSInfo 双计数）。安全规则：扫描未完成（读错误或零目录项）时**拒绝释放**任何簇，避免把健康卷「修」成空卷。新增 `fsck [dev|mountpoint]` shell 命令，按超级块自动分派 ext2/FAT32，输出稳定的 `fsck: RESULT=... fs=...` 摘要。**实测**（`scripts/verify_l7_powerloss.sh`，可用 STAGES=A/B/C 分段）：A ext2 写 6 MiB 途中 SIGKILL 断电 → 重启 fsck `RESULT=ok`（journal 回放），`/etc/hostname` 内容完好；B FAT32 同样断电 → fsck `RESULT=ok`，卷仍可枚举；C 离线注入「孤儿簇 + 一条目录项指向他人簇的交叉链」→ fsck 报 `problems=2 (orphans=1 cross=1) [fixed]` 且卷仍可枚举。顺带修掉一个真 bug：`cmdline_get_option()` 返回的是「值到行尾」，`root=ext2 stress=500` 因此永远匹配不上，ext2 根从没挂载过——新增 `cmdline_get_value()` 按词取值后修复。 |

补充：自检压力循环支持 `stress=N`（内核命令行）把 10 万次 churn 缩到 N 次，
用于 TCG 下快速验证图形/CI；记录的测试名会写明实际次数，不会伪装成满量运行。

## M 系列修订说明（2026-11-07，未打 tag）

`docs/RELEASE-1.0-BACKLOG.md` 的 M1–M10 已逐项实现并实测，证据见
`docs/evidence/M-SERIES.md`。本节只记录**仍然成立**的限制，避免旧文与新实现冲突。

| 项 | 仍存在的限制 |
|---|---|
| M1 | guest 内 127.0.0.1 的 TCP 回环连接能建立，但 `write()` 立即 `ECONNRESET`（SYN-ACK 源地址走了物理网卡地址）。验收改用 QEMU user-net 的真实远端对端 |
| M3 | 用户态每轮 `socketpair+close` 约 10 ms（一次系统调用周转≈一个 tick），10 万次改在内核态完成；用户态做 850 轮（含 50 轮两进程并发关闭同一对） |
| M4 | 无 `CLONE_VM`；SysV `shmget/shmat` 的段是创建者专属（fork 子进程 `shmat` 返回 `EINVAL`），两进程无法共享 futex 字 → **pthread 级双进程压力测试未完成** |
| M6 | 容器内无 dosfstools、mtools 的 `mcheck` 是 `mdir` 软链 → fsck 用自写 `tools/fat32_check.py`（不复用外部工具） |
| M8 | OVMF 的 GOP 只给 32bpp → **24bpp GOP 环境未找到**，改用 GRUB/VBE 真实 24bpp 扫描输出 + 截图；**16bpp 端到端未达成**（GRUB 2.12 无论请求 16bpp 都回落 24bpp），仅像素层 32 项断言覆盖 |
| M9 | 高位窗口固定镜像 0..4 GiB；运行时区若被固件放在 4 GiB 以上仍会如实禁用 |
| M10 | 默认超时已翻倍并保持"见 verdict 即退出"；TCG 下 291 项自检约 60–90 s，仍建议 CI 用 KVM |



## v4.8.0 修订说明（1.0 S 级差距全清）

v4.8.0 完成了 `docs/RELEASE-1.0-BACKLOG.md` 的 10 项 S 级差距，本文件相应更正了
原先"未接线/未实测"的限制项：GUI 鼠标输入（S1）、KGDB 远程调试（S2）、IPv6 收包
（S3）、模块签名与镜像内模块投递（S4）、ext2 磁盘根（S5）、squashfs 实测（S6）、
时区（S7）、`/proc/efi`（S9）、两套 shell 命令对齐（S10）；文档口径新增
`make doc-check` 门禁（S8），本文与 README 的数字由构建产物反查校验。
逐项证据见 `docs/evidence/S1..S10.md`。历史条目（v4.6.0 及更早）保留原貌。

## v4.6.0 审计修订说明

本版按 2026-10 深度审查报告逐条复核了本文档与代码事实，删除了四处被审查报告点名的
不实声明（KASLR 文本/数据随机化、AP 参与调度 + 任务窃取、模块签名默认可用、
多架构可构建），并把安全机制的生效范围写成可核对的口径。v4.6.0 的逐条修复记录见
`docs/FIX_REPORT-v4.6.0.md`。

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
| Shell only 8 commands | "仅 8 命令" | v4.5.1 | 内核 Shell `cmd_table` 45 个条目（含 la/ll 别名，唯一命令 43 个；v4.8.0 计数）；用户态 Shell 32 条表驱动分派（v4.8.0，help 同表） |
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
- 内核自检（v4.8.0 参考：BIOS 单核 278 项、BIOS 4 核 280 项、UEFI 单核 279 项、
  UEFI 4 核 281 项；实际数字以启动横幅为准，`make doc-check` 从构建产物反查的是
  稳定路径 BIOS 278/280 与 UEFI 279，UEFI 4 核因下述 TLB 抖动不作门禁）
- 内存管理 (Buddy + SLAB)
- 挂载读写的 RamFS + ext2/FAT32/sysfs/procfs/devtmpfs（FAT32 以读为主）；ext2 磁盘根
  （`root=ext2` + `build/disk.img`）与 squashfs 只读镜像（MB2 module → `/squashfs`）
  自 v4.8.0 起实测可用
- 内核Shell (必须在恢复路径运行；45 个命令条目；v4.8.0 起 `ping6` 可用)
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
- 内核 Shell 支持 45 个命令条目（含 la/ll 别名；v4.7.11 新增 poweroff/reboot，
  v4.8.0 新增 ping6）；用户态 Shell 32 条表驱动命令（v4.8.0 S10）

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
- KASLR: **未实现**。内核是非 PIE、固定物理地址镜像，没有重定位处理，`kaslr_offset`
  恒为 0，启动日志打印 `KASLR: not applied`；只有用户态 ASLR（栈/mmap/PIE 基址）生效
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
  超时告警（随后整刷+重试成功）。v4.8.0 验收中观测到 UEFI loader `-smp 4` 偶发更严重
  的形态：boot 停在 "CPU N never acknowledged a full flush" 重试环，240 s 内到不了
  自检收尾行（BIOS `-smp 4` 与两种 smp1 路径在同一台机器上稳定通过）。彻底消除需要
  惰性/批量 TLB 失效协议（目标核在安全点自行刷新），列为后续项；发布门禁因此把
  UEFI `-smp 4` 排除在文档数字之外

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
- AF_UNIX: ~800行，STREAM/DGRAM/close 有，引用计数有已知问题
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
- 内核 Shell: 45 个命令条目（含 la/ll 别名，唯一命令 43 个；v4.8.0 新增 ping6）；
  用户态 Shell（v4.8.0 重写为表驱动）32 条命令、help 与分派同一张表（ls/cat/cp/mv/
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
- 用户态程序：hello、shell、syscall_test（38 项断言）、fault_test（NULL 读/取指/MAP_FIXED 回归）、cat、echo、ls、dynhello + libdyn.so + ld.so /* FIXED (v4.7.0) */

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
- UEFI GOP 像素格式（v4.7.9）: 内核 `kernel/fb_format.c` 支持 32bpp BGRX/RGBX、24bpp BitMask（两种字节序）、16bpp RGB565、15bpp XRGB1555、10:10:10:2 与 padded pitch；console 与 DRM 屏幕路径全部改走它。24bpp 等非 32bpp 模式的证明来自内核逐字节自检（QEMU/OVMF 不提供真实 24bpp 模式），未在真实 24bpp 硬件上验证。loader 另把 framebuffer 映射进内核半区 PML4[256] 并交接虚拟地址（修掉 exec() 地址空间只共享 0–1 GiB 恒等子树导致的用户任务缺页）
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


## L5 遗留：自研 PE 签名器的 Authenticode 摘要差异（待收尾）

L5 的功能链已全部通过验收（`scripts/verify_l5_secureboot.sh` 五段 `RESULT: PASS`），
唯一没闭合的是**签名工具本身**：loader 的 PE 签名目前由 sbsign 产出，自研
`tools/secboot.py sign-pe` 产出的签名固件不接受。本节把已知事实固化，便于后续接着做。

### 现象

- 自研 `sign-pe` 的结果：**自研 verifier 通过 + `openssl smime -verify` 通过**，
  但 `sbverify`（与 OVMF `DxeImageVerificationLib` 同规则）报
  `Hash doesn't match image`，随即 OVMF 以 `Access Denied` 拒绝加载。
- 同一证书、同一密钥下，sbsign 产出的签名被 `sbverify` 与 OVMF 接受。
- 差异定位在**PE 镜像摘要**，不在 PKCS#7 结构（两者 66 行 ASN.1 树逐行相同，仅签名值不同）。

### 已排除的口径（全部不匹配 sbsign 的摘要 `4b27e0ef…`）

对同一份 `build/BOOTX64.EFI`（69632 B，`SizeOfHeaders=0x1000`，节表末尾 0x188，
5 个节：`0x1000/0x4E00`、`0x6000/0x2000`、`0x9000/0x200`、`0xA000/0x200`、`0x10000/0x200`）
穷举了 16 种组合，无一命中：

| 维度 | 取值 |
|---|---|
| 头部哈希终点 | `SizeOfHeaders`(0x1000) ／ 节表末尾(0x188) |
| 节间空洞 | 计入 ／ 跳过 |
| 末节之后的数据 | 计入 ／ 不计入 |
| 校验和 + 证书目录项 | 跳过 ／ 清零 |

### 2026-11-12 追加实验（仍未命中，但缩小了范围）

- **差分探测**：对 `build/BOOTX64.EFI` 每 0x200 翻一个字节再让 sbsign 重签，看摘要是否变化。
  0x200 粒度上只有 0x8000 一个点未命中（其余全变），0x1000 粒度同样只有该点；
  说明 sbsign 覆盖了绝大部分字节，个别边界点存在特殊处理。
- **消除空洞实验**：改 `scripts/elf2efi.py`，把每节 `SizeOfRawData` 补到下一节起点，使镜像
  完全连续（已验证每节末尾 == 下一节起点）。**结论：仍不匹配**——同一份连续镜像上
  sbsign 得 `9c88c303…`、自研 `pe_hash()` 得 `5b9f27af…`，故差异**不只是**节间空洞。
  该改动已 `git checkout` 回退（不留未证实风险的布局变更）。
- **sbverify 的量化线索**：验签时报 `data remaining[68920 vs 72504]`，即它只哈希了 68920 字节
  （= 4096 头部 + 61952 节数据 + 2872 证书表），并跳过了末节之后 3584 字节的尾部区。
  这个字节数与「头部+节+尾部」和「头部+节」两种口径都不吻合，疑似其内部计数与哈希范围不完全一致。
- 下一步最有价值的两条：① 拿到 sbsigntool 的 `image.c:imagehash()` 源码逐行照抄
  （Ubuntu 的 pool 里只有 0.6 源码，0.9.4 需要从上游 git 取）；② 直接改用
  `osslsigncode` 之类的另一实现交叉验证，确认是「标准口径」还是「sbsign 特有口径」。

### 2026-11-12 突破：摘要算法已与参考实现逐字节一致

从 kernel.org 取到 sbsigntools 的 `src/image.c`，按 `image_find_regions()` 逐行移植后，
**自研 `pe_hash()` 与 sbsign 对同一镜像算出的摘要完全相同**（`d15679fa…`）。关键点有两个：

1. **尾部 region 的起点不是末节末尾，而是「已哈希字节数」的累加值**
   （`bytes = SizeOfHeaders + Σ SizeOfRawData`）。镜像有节间空洞时两者不等，
   这就是此前所有「头部+节[+尾部]」口径都对不上的根因；
2. 每个节按其 `SizeOfRawData` 原样哈希，**空洞不单独计入**，但会被上面的尾部
   region 顺带覆盖。

顺带确认了两处与本问题无关但同样致命的细节（已一并修正）：

- `sign-pe` 的 PKCS#7 **只放签名证书**（内嵌三级链会让 blob 从 1354 B 涨到 2864 B）；
- Authenticode 的 eContent 是**裸 `SpcIndirectDataContent` 序列**，不套 CMS 要求的
  OCTET STRING（套了 OpenSSL 能过、固件不过；不套则相反——以固件为准）。

### 仍未闭合的最后一层：PKCS#7 里还差内容

`sbverify` 现在**不再报 hash 不匹配**（说明摘要已对），但仍静默失败。结构对比：

| | sbsign | 自研 |
|---|---|---|
| PKCS#7 长度 | 1503 B | 1350 B |
| ASN.1 行数 | 122 | 95 |
| SpcIndirectDataContent | 104 B | 107 B |
| 额外元素 | `spcSpOpusInfo`、更完整的 `SpcPeImageData` | 无 |

下一步非常明确：**照 sbsign 补齐 `spcSpOpusInfo` 等 signed attributes**，并用
`openssl asn1parse` 对两棵树做逐行 diff（现有 95 vs 122 行差异即清单）。

### 两条可行路径（按代价排序）

1. **拿到 sbsign 的 `imagehash` 实现照着写**（最省事）。sbsigntool 是 GPL 源码，
   `image.c` 里 `imagehash()` 就是那几十行；对照它把 `pe_hash()` 改成同一口径即可，
   改完用 `sbverify --cert tools/keys/sb/db.crt <img>` 立刻可验，不需要启动虚拟机。
2. **改造 `scripts/elf2efi.py` 做 RVA→文件偏移映射**，让节在文件里连续，从而消除口径歧义。
   注意：该转换器刻意维持「RVA == 文件偏移」（`SizeOfHeaders == 0x1000`，节按 RVA 落盘），
   直接把节对齐改成 0x200 会被它自己的校验拒绝（headers 需要 0x400，而首节 RVA 只有 0x200），
   所以这条要先解耦「虚拟地址」与「文件偏移」，改动面比路径 1 大。

### 收尾验收标准

- `python3 tools/secboot.py --dir tools/keys/sb sign-pe build/BOOTX64.EFI out.efi`
  之后 `sbverify --cert tools/keys/sb/db.crt out.efi` 输出 `Signature verification OK`；
- `scripts/verify_l5_secureboot.sh` 在 `SBSIGN=/nonexistent` 下仍五段全绿（即强制走自研签名器）。

## 文档数字口径（由 `make doc-check` 从构建产物反查校验）

<!-- DOC-NUMBERS: subset checked by `make doc-check`; each value must equal the build artifact -->
bios_smp1=291
uefi_smp1=292
<!-- /DOC-NUMBERS -->

完整机器可读块在 README.md；本文件只声明与限制说明直接相关的子集。

## 统计

| 状态 | 数量 | 说明 |
|------|------|------|
| CRITICAL (不可用) | 2 | GUI 应用生态（输入/窗口已可用，无应用）、三 RISC 完整移植 |
| PARTIAL (简化/未压测) | 7 | TCP(真实网卡未验证)、virtio_net(真实网卡)、KASLR(未实现)、USB 存储、大文件 EXT2 写入压测、AF_UNIX 引用计数、DHCP/DNS 完整流程；UEFI 运行期服务(仅 OVMF 实测)与签名内核(开发测试密钥)随 v4.8.0 文档口径调整移入下文——它们仍是"简化/未生产化"而非"不可用" |
| 已修复 (v4.6.0, 深度审查批次) | 24 Critical 完成代码级修复；High/Medium 大部分修复 | 详见 docs/FIX_REPORT-v4.6.0.md（含未修复/部分修复/明确限制清单与逐项运行时验证状态）；本文件自检数字以启动横幅 `All Tests Passed (N executed, M recorded, 0 failed)` 为准，并经 `make doc-check` 反查 |
| 1.0 S 级差距（v4.8.0 完成） | S1–S10 全清 | 每项有 `scripts/verify_s*.sh` 验收脚本与 `docs/evidence/S*.md` 证据；清单见 docs/RELEASE-1.0-BACKLOG.md |