# AuroraOS 后续开发路线图 (v4.6.0+)

> 制定日期: 2026-10-11
> 依据: `docs/archive/completion_status.md`（35 模块完成度）、`LIMITATIONS.md`（审计清单）、阶段 1 网络证据链成果
> 口径: "完成" = 有运行时验证路径的真实实现；"部分" = 真实实现但受限；"未开始" = 仅占位

---

## 零、总体目标

把 AuroraOS 从"教学级完成"提升到"生产级质量"，四条主线并行推进：

1. **完善提升** — 把 9 个"部分"模块补齐到"完成"
2. **清除屎山/伪代码** — 消除 ENOSYS stub、降级包装、死代码、重复实现
3. **统一代码逻辑** — 风格、锁、错误处理、命名全局一致
4. **测试验收** — 每项改动有运行时证据（QEMU ✅ / 真机 ⬜），杜绝"编译通过即完成"

---

## 一、阶段 2：网络栈收尾（原定义阶段 2）

> 前置：阶段 1 已完成（DHCP DORA + UDP + TCP 主动/被动全通，commit 310a89e）

| # | 任务 | 内容 | 验收标准 |
|---|------|------|----------|
| 2.1 | UDP socket 动态化 | 固定 `udp_sockets[MAX_UDP_SOCKETS]` 数组 → 动态分配（链表/池），消除上限 | 并发多 socket 压测无泄漏；`-Wall -Wextra` 零警告 |
| 2.2 | RX 队列深度评估 | 评估 virtio-net RX 队列 8 vs 更大（第 14 条） | 吞吐对比数据；结论文档化 |
| 2.3 | 网络压测框架 | 建立 LIM-005 自动化压力/网络测试 | host 侧脚本 + pcap 断言，可复现 |

---

## 二、阶段 3：硬件矩阵验证（原定义阶段 3）

> 目标：把"编译通过"升级为"运行时证据"

| # | 任务 | 验收 |
|---|------|------|
| 3.1 | NVMe 写压力 | 顺序/随机写压测，验证 BARRIER/CID/PRP 六处修复 |
| 3.2 | xHCI QMP 注入 | QEMU QMP 注入 USB 设备，验证枚举 + HID 热插拔 |
| 3.3 | SMP 8 压测 | `-smp 8` 压 MCS 锁公平性 + 任务窃取负载均衡 |

每项验收后在 `completion_status.md` 加一列 **验证状态：QEMU ✅ / 真机 ⬜**。

---

## 三、阶段 4：代码质量专项（清除屎山 / 伪代码 / 统一逻辑）

### 4.1 清除伪代码 / stub（诚实降级 → 真实实现或明确保留）

| 位置 | 现状 | 方案 |
|------|------|------|
| ext2 rename (`ext2.c:1670`) | ENOSYS stub | 实现 rename（inode 重命名 + 目录链接调整） |
| syscall stub 组 (`syscall.c:4928`) | 降级包装 / 安全默认值 | 逐项审计：能实现的实现，不能的保留诚实降级 + 文档 |
| arch bootstrap (`arch.h:215`) | RISC-V/ARM64/LoongArch 仅 halt | 明确标记为"诚实降级"（保留，不伪装） |

### 4.2 清除死代码 / 重复代码

- 全树扫描未使用的 static 函数 / 全局变量（`-Wunused-function` 等）
- 定位重复实现（如手写锁已统一为 MCS，继续查其他重复模式）
- 删除已确认的死路径（如 kaslr 死代码已删，继续排查）

### 4.3 统一代码逻辑

- 全量 `clang-format`（项目已有 format.sh，跑一遍并固化为 CI 门禁）
- 错误处理统一（`-EXXX` 回传 + `t_errno` 语义）
- 命名 / 注释风格统一（FIXED 标记格式、函数命名）
- 锁纪律统一（MCS 锁 + irqsave 纪律）

---

## 四、阶段 5：模块完善提升（部分 → 完成）

| # | 模块 | 现状 | 提升目标 |
|---|------|------|----------|
| 5.1 | FAT32 (`fat32.c`) | 读为主，写未压测 | 写路径实现 + 压测 |
| 5.2 | ASLR (`aslr.c`) | 非全量 -fPIE | -fPIE + .rela.dyn 重定位（TECH-DEBT 三项） |
| 5.3 | USB (`usb/xhci.c`) | 无存储类 | U 盘 mass-storage 类 |
| 5.4 | GUI (`compositor.c`) | 无上位应用 | 窗口应用路线图 + 鼠标联动 |
| 5.5 | futex (`syscall.c`) | requeue/REALTIME 简化 | pthread 级完整语义 |
| 5.6 | AF_UNIX (`net/unix.c`) | 引用计数已知问题 | 修复引用计数泄漏 |
| 5.7 | EXT2 大文件 | 无三间接块 | 三间接块分级（>8GB 安全） |

---

## 五、阶段 6：测试验收

| # | 任务 | 内容 |
|---|------|------|
| 6.1 | 内核自检扩充 | 196 项 → 覆盖新模块（网络压测、FAT32 写、rename 等） |
| 6.2 | 用户态测试扩充 | **v4.11.0 已完成第一步**：syscall_test 38 → 46 项（新增 P0-1/2/3/4 回归断言：pipe EFAULT 回滚/半失败、symlinkat/fstatat 用户指针）；后续继续覆盖新 syscall |
| 6.3 | 自动化测试框架 | CI 门禁：`make clean && make` 零警告 + selftest 全绿 + 用户态断言 |
| 6.4 | 真机验证矩阵 | 逐项标记 QEMU ✅ / 真机 ⬜，诚实记录 |

---

## 六、执行原则

1. **一个阶段慢慢来**（用户偏好），每阶段含验证关卡，绿灯才进下一阶段。
2. **code is truth**：以实际代码为准，不套用 Linux/Windows 设计模式；缺失上下文主动问。
3. **诚实汇报**：明确列出未验证 / 简化 / 不完整项，不伪装完成。
4. **高风险先审批**：破坏性重构、删代码前先列出影响范围等确认。
5. **每阶段结束**：更新 `completion_status.md` + `LIMITATIONS.md` + `CHANGELOG.md`，保持文档与代码同步。

---

## 七、当前进度锚点

- 阶段 1 ✅ 完成（网络证据链：DHCP + UDP + TCP 主动/被动，196 PASS）
- 下一步：**阶段 2.1（UDP socket 动态化）** 或按需调整优先级

---

# 附录：1.0 发布前差距清单（原 RELEASE-1.0-BACKLOG.md，v4.8.0 口径）

## AuroraOS 1.0 发布前差距清单（2026-11-07；v4.8.0 更新）

**口径**：本清单只收录"用户能碰到、但当前不完整或不可用"的项。判断标准三条：
① 有调用入口但行为不完整；② 实现了但没有任何调用者（死代码）；③ 文档宣称 vs 实际不符。
纯内部优化（无用户可见影响）不计入。

**等级**：S = 半天内、低风险；M = 数天、需要测试夹具；L = 数周、涉及设计；
XL = 需要硬件/长期投入。**每项都给了"完成标准"**，便于直接当验收条件用。

---

## 0. 已完成：S1–S10 全部清零（v4.8.0，2026-11-07）

下面 10 项 S 级差距在 v4.8.0 全部落地并**逐项实测**；每项都有可复跑的
`scripts/verify_s*.sh` 验收脚本与 `docs/evidence/S*.md` 证据（真实 QEMU 启动日志、
QMP 截图、gdb transcript），主线回归 BIOS 278/280、UEFI 279/281 项自检全 PASS。

| # | 项 | 完成情况（一句话） | 验收 |
|---|----|-------------------|------|
| S1 | GUI 鼠标接线 | PS/2 辅助口驱动（IRQ12）+ USB HID 事件队列 → 光标跟随/点击提升聚焦；`gui` 打开两窗口 | `scripts/verify_s1_gui_mouse.sh` |
| S2 | KGDB RSP 接线 | COM2 上的真实 GDB RSP 目标端：attach/断点/stepi/continue/detach + 迟到 attach；`kgdb` cmdline | `scripts/verify_s2_kgdb.sh` |
| S3 | IPv6 收包接线 | `ipv6_input()` 本地投递 + ICMPv6 Echo Reply + `ipv6_recv()` 队列 + 内核 shell `ping6 ::1` | `scripts/verify_s3_ipv6.sh` |
| S4 | 模块投递 | 发布测试密钥签名、默认构建把签名后的 `/mod_hello.ko` 嵌进镜像，`mod load` 成功；未签名/篡改仍拒绝 | `scripts/verify_s4_modules.sh` |
| S5 | ext2 根 | `make disk` 生成确定性 `build/disk.img`；`make iso KCMDLINE="root=ext2"` + virtio-blk 启动，`/` 挂 ext2 | `scripts/verify_s5_ext2_root.sh` |
| S6 | squashfs | `make sqfs` 生成镜像，ISO 以 MB2 `module2` 投递，注册 `squashfs0` 并挂 `/squashfs` 真实读文件 | `scripts/verify_s6_squashfs.sh` |
| S7 | 时间时区 | 自研 TZif/POSIX-TZ + `/etc/localtime`（Asia/Shanghai）；`date` 带 TZ 标识、`date -u` UTC；CMOS/EFI 两路径 | `scripts/verify_s7_timezone.sh` |
| S8 | 文档口径 | `make doc-check` 从构建产物反查断言数/命令数/特性/版本，与 README/LIMITATIONS 比对，漂移即失败 | `make doc-check` |
| S9 | `/proc/efi` | 暴露 `mode=virtual\|physical\|off`、regions、set-virtual 状态，用户态可读（BIOS `off` / UEFI `virtual`） | `scripts/verify_s9_proc_efi.sh` |
| S10 | 两套 shell | 用户态 shell 重写为表驱动 32 命令（ls/cat/cp/mv/rm/mkdir/ps/kill/df/free/uname 全部可用） | `scripts/verify_s10_ushell.sh` |

后续档位（M / L / XL）保持不变，见下文；它们不在本轮范围内。

---

## 0b. 上一轮已修（v4.7.11，不在此清单内）

| 项 | 结果 |
|---|---|
| `poweroff`/`reboot` 无入口 | 加进内核 shell（44 条命令），UEFI 走 `ResetSystem` 实测断电 |
| ACPI S5 在 BIOS 上从未成功 | 补 SCI_EN 使能 + SLP_TYP 5→7→0 探测，实测断电 |
| 签名校验晚于内核装载 | 前移到段拷贝之前，三个对抗用例结果不变 |
| 测试脚本 90 s 超时临界 | 默认改 180 s（自检已涨到 240+ 项） |

---

## 1. S 级：小时级，改完即可验（建议 1.0 必做）

> **v4.8.0 状态：以下 10 项已全部完成并逐项实测（见 §0 与 docs/evidence/S*.md）；
> 下表保留原始"现状/完成标准"作为验收口径存档。**

| # | 项 | 现状（已核实） | 完成标准 |
|---|---|---|---|
| S1 | **GUI 鼠标接线** | `drm_input_handle_mouse_move/button()` 在 `drm.c` 里实现完整，`grep` 全树**零调用者**；PS/2 与 HID 事件队列都没接过来 | `gui` 里移动鼠标光标跟随、点击能提升/聚焦窗口；自检加 2 项 |
| S2 | **KGDB RSP 接线** | `kgdb_handle_remote()` 实现了 GDB RSP 状态机，**零调用者**；串口中断没有把字节喂给它 | 宿主机 `gdb` 通过 `-serial` 连上可下断点、单步、continue |
| S3 | **IPv6 收包接线** | `ipv6_recv()` 在 `net/ipv6.c` 里，**零调用者**；`ipv6_input()` 不走它 | `ping6 ::1`（回环）与至少一条 ICMPv6 Echo 往返 |
| S4 | **模块投递** | `make modules` 只产出 `build/modules/mod_hello.ko`，**不进镜像**；且默认内嵌开发公钥（`0xDEADBEEF`），`mod load` 一律 fail-closed | 镜像内自带 `mod_hello.ko` 且 `mod load /mod_hello.ko` 成功（用生产公钥重签内核） |
| S5 | **ext2 根** | `fs.c` 有 ext2 挂载分支，但 ISO 里没有 ext2 磁盘镜像，实际永远落到 ramfs | 提供 `disk.img`（ext2）并支持 `root=ext2` 启动参数；开机挂 `/` 为 ext2 |
| S6 | **squashfs** | `fs.c` 只在存在 `block_dev("squashfs0")` 时挂载，但没有驱动注册这个设备 → 分支永远不执行 | 提供 `.sqfs` 镜像 + 设备注册；`mount` 后能读文件 |
| S7 | **时间时区** | EFI `GetTime` 按 UTC 解释，`date` 只印年月日时分，不标时区；CMOS 路径同样无 TZ | `date -u`/`date` 区分，或读 `/etc/localtime`；输出带 TZ 标识 |
| S8 | **文档口径** | 断言数（237/239/242）、命令数（44）、特性表每版要手改，容易漂 | `make doc-check` 从构建产物反查并比对 README/LIMITATIONS |
| S9 | **`/proc/efi`(或 /sys)** | 运行时服务状态只在自检日志里可见，用户态查不到 | `/proc/efi` 输出 `mode=virtual|physical|off`、区段数、`set-virtual` 状态 |
| S10 | **两套 shell 命令不一致** | 内核 shell 44 条，用户态 shell ~25 条分派 | 常用命令（ls/cat/cp/mv/rm/mkdir/ps/kill/df/free/uname）在用户态 shell 全部可用 |

---

## 2. M 级：数天，需要夹具（1.0 强烈建议）

> **v4.9.0 状态（2026-11-07）**：M1、M2、M5、M6、M7、M9、M10 已完成并实测；
> M3、M4、M8 部分完成（M3 的 10 万次改在内核态、M4 的双进程 futex 压力受
> shm 创建者专属限制、M8 的 24bpp 走 VBE 而非 GOP、16bpp 端到端未达成）。
> 逐项证据与验收命令见 `docs/evidence/M-SERIES.md`，验收脚本为
> `scripts/verify_m1_m5.sh`、`verify_m6_fat32.sh`、`verify_m7_block.sh`、
> `verify_m8_fb24.sh`、`verify_m9_rt_4g.sh`、`verify_m10_ci.sh`。
> 下表保留原始的"现状/完成标准"作为验收口径存档。


| # | 项 | 现状 | 完成标准 |
|---|---|---|---|
| M1 | **poll/epoll 的 socket 就绪** | epoll 实例与 pipe/file 事件可用；TCP/UDP 的 `EPOLLIN/EPOLLOUT` 没有接入就绪队列 | 单线程 echo 客户端用 epoll 管理 3 条 TCP 连接；无忙轮询 |
| M2 | **TCP RST 序列校验** | 收到 RST 直接拆连接，不校验 `SEG.SEQ` 是否在窗口内（RFC 5961 盲重置防护） | 伪造窗口外 RST 不拆连接；窗口内 RST 正常；自检 +2 项 |
| M3 | **AF_UNIX 关闭路径锁序** | `unix.c` 关闭/对端通知走 AB-BA 双锁，压力下可能死锁 | 双线程反复 socketpair+close 10 万次不死锁 |
| M4 | **futex 丢失唤醒** | `FUTEX_WAIT` 先查值再入队，入队与唤醒之间可丢失唤醒 | 入队后重读 uaddr 的经典协议；用户态 pthread 级压力测试 |
| M5 | **pipe `retired_ring` 生命周期** | 已关闭但被读端持有的 ring 走静态 retired 数组（256 项），耗尽后拒绝新建管道 | 改为引用计数；连续创建/销毁 10 万管道不失败 |
| M6 | **FAT32 写路径** | 簇链校验已实现，写入未压测 | 写 200 MB 文件、断电重启后 `fsck` 通过 |
| M7 | **virtio_blk 写 / NVMe 实测** | virtio_blk 只读为主；NVMe 只到枚举 | 两者各跑一轮写+读回校验 |
| M8 | **24bpp/16bpp 的真实渲染** | 像素层有 32 项逐字节断言，端到端只覆盖 32bpp（OVMF 不给 24bpp GOP） | 找到一个能出 24bpp GOP 的环境（QEMU 自定义 EDID/真实老显卡/自写测试驱动）并截图验证 |
| M9 | **运行时区 >1GiB** | loader 检测到运行时区超出 1GiB 就整体禁用运行时服务（诚实降级） | 内核加高位窗口映射后，1–4GiB 运行时区也能用（QEMU `-m 4G` 可复现） |
| M10 | **测试超时与抖动** | 自检 240+ 项后，90 s 超时在 TCG 上临界，本轮出现过一次假 FAIL | 所有验收脚本超时翻倍或改为"看到 verdict 就退出"；CI 连跑 10 次全绿 |

---

## 3. L 级：数周，涉及设计（1.0 看取舍）

| # | 项 | 现状 | 完成标准 |
|---|---|---|---|
| L1 | **KASLR** | 内核非 PIE、固定物理地址，`kaslr_offset` 恒 0，日志打印 not applied | PIE 内核 + 随机物理装载 + `.rela.dyn` 处理；启动日志给出实际偏移 |
| L2 | **USB 存储类** | xHCI 只有 HID；无 BOT/SCSI | U 盘插入后出现 `/dev/sdX` 并可读 FAT32 |
| L3 | **GUI 应用生态** | 合成器真实（back buffer+窗口树+swap），只有演示窗口，无应用 | 至少 1 个真实应用（文本编辑器/文件管理器）跑在合成器上 |
| L4 | **模块签名生产化** | ECDSA P-256 验签真实，但内嵌开发公钥、无签名工具链 | 密钥生成→签名→注入→CI 校验 全链路脚本化；默认 fail-closed 且可交付 |
| L5 | **Secure Boot 完整链** | 只闭合"内核镜像"一环：loader 自身未签名，测试私钥公开 | loader 被平台密钥签名、`db` 注册、密钥轮换与撤销流程 |
| L6 | **网络压测框架** | TCP/UDP echo、长连接、RST 重连有夹具；无吞吐/丢包/并发压测 | 可重复的吞吐与时延基线（LIM-005），真实网卡一轮 |
| L7 | **ext2/fat32 完整写 + fsck** | ext2 有写路径与 journal/fsck 自检；FAT32 写未压测 | 两文件系统各跑断电注入 + fsck 修复 |
| L8 | **完整 pthread 语义** | **大部分完成（v4.10.1）**：自研 pthread 层（create/join/detach/exit/self/equal/kill、futex 互斥量、条件变量、读写锁、自旋锁、once、barrier、`pthread_getspecific/setspecific` 形式的线程私有数据、清理栈、取消与 `setcancelstate/type`），内核补齐 `clone` 的 `CLONE_PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID/SETTLS`、线程组信号（`kill` 按 tgid、`tgkill` 单线程）与 `CLONE_FILES` 真共享 fd 表，`scripts/verify_l8_pthread.sh` 12 项断言全绿。**仍未完成**：`__thread`/`%fs` 编译期 TLS（内核栈金丝雀占用 `%fs:0x28`）、异步取消（明确返回 EINVAL）。详见 `docs/evidence/L8-pthread.md` | 能直接跑真实 pthread 程序：`pthread_create/join/cancel`、cond/rwlock/once/barrier、线程组信号；`__thread` TLS（`fs_base` 每线程独立）仍未做 |

---

## 4. XL 级：需要硬件或长期投入（1.0 大概率排除，需在发布说明中写明）

| # | 项 | 现状 | 说明 |
|---|---|---|---|
| X1 | **真机验证矩阵** | 全部测试在 QEMU（TCG/KVM）+ OVMF；实体主板未验证 | 至少 2 台不同芯片组机器跑通：USB 键鼠、NVMe、网卡、GOP、Secure Boot |
| X2 | **多架构** | aarch64/RISC-V64/LoongArch64 只有头文件骨架，不可构建 | 每个架构都要启动链 + 上下文切换 + 页表 + 驱动最小集 |
| X3 | **SMP 停止世界迁移 / RT 类** | 运行中任务不可迁移（无 stop-the-world），无实时调度类 | 跨核迁移协议 + `SCHED_FIFO/RR` |
| X4 | **ACPI AML 解释器** | 不解析 DSDT，`\_S5` 靠探测 SLP_TYP，无电池/热区/电源管理 | 需要 AML 解释器（数千行）+ 命名空间求值 |
| X5 | **图形加速** | 只有 GOP 帧缓冲直写，无 GPU 驱动/2D 加速 | 至少 2D blit 加速 + 光标硬件叠加 |

---

## 5. 发布说明里**不要**写的东西（避免 1.0 被打脸）

1. 不要写"支持 24bpp/16bpp 显示"——目前只有单元级断言，没在真实非 32bpp 屏幕上跑过。
2. 不要写"支持 Secure Boot"——只闭合内核镜像一环，loader 未签名、私钥公开。
3. 不要写"支持 USB 设备"——只有 HID，没有存储类。
4. 不要写"多架构"——骨架不可构建。
5. 不要写"实机验证"——全部数据来自 QEMU/OVMF。
6. 不要写"GUI 可用"——合成器存在，但没有应用、鼠标未接线（S1 修完再改口）。

---

## 6. 建议的 1.0 收敛顺序

1. **先把 S 级全清**（10 项，预计 2–3 天）：这一档全是"实现了没接线"或"文档漂移"，
   风险低、用户感知强，做完项目的"完成度观感"会有质变。
2. **M1–M5 网络/IPC 正确性**（1 周）：这四项都是并发正确性问题，1.0 之前必须收口，
   否则多线程程序一压就出问题。
3. **M6–M10 存储与测试稳定性**（1 周）：写路径和 CI 抖动，属于"发布后最容易挨骂"的部分。
4. **L3/L4 二选一**：GUI 应用生态 或 模块签名生产化——前者影响演示效果，后者影响交付形态。
5. **X1 真机一台**：哪怕只验证一台实体机，也比"全 QEMU"更可信；其余 X 项在 1.0 说明里
   明确列为 2.0 方向。

---

## 7. v4.9.2 追加：第三方 1.0 验收报告遗留项（2026-11-22）

第三方复跑报告（`docs/evidence/ACCEPTANCE-LOG.md`）留下 1 个 P0、
1 个已知限制、1 个部分项。三项都已按机制修掉并由脚本复跑取证，证据汇总见
`docs/evidence/ACCEPTANCE-LOG.md`：

| 项 | 报告判定 | 现状（v4.9.2） |
|---|---|---|
| S10 单核用户态 shell | **未通过**（`-smp 1` 收不到输入，1.0 唯一 P0 阻塞） | **通过**：COM1 RX 中断（IRQ4→0x24，I/O APIC 路由）+ 单核调度捷径的轮询预算（idle 循环改为先轮询再 `schedule()`）。`verify_s10_ushell.sh` 维持 `-smp 1`，25/25 PASS |
| P2-1 guest 内 TCP 回环 | 已知限制（`connect(127.0.0.1:7)` 返回 -111，`write()` ECONNRESET） | **修复**：`bind()` 回到 `INADDR_ANY`，accept 绑定 SYN 目的地址，`tcp_find_by_addr()` 通配回退；新增 `tcp_loopback_selftest()` 6 项真实回环往返 |
| M8 16bpp 端到端 | 部分（仅像素层断言） | **达成**：`kernel/vbe.c` 用 Bochs VBE DISPI 由内核编程 1024x768 RGB565（`vbe16` 选项），`scripts/verify_m8_fb16.sh` 以 QMP 截图证明 5-6-5 量化与字形网格；顺带修掉 Multiboot2 帧缓冲掩码被误当 GOP 枚举的缺陷 |
| L6 网络压测 | 本轮未复跑 | **已复跑 PASS**：吞吐/时延/并发/丢包四段全过，基线 `docs/evidence/L6-network-baseline.json` 已更新（吞吐 0.097 MiB/s、RTT p95 171 ms、4 连接、UDP 400/400） |

第 5 节"发布说明里不要写的东西"相应更新：第 1 条（24/16bpp）现在成立，其余仍成立。

---

## 8. v4.10.1：v4.10.0 第三方验收遗留项（2026-12-06）

第三方对 v4.10.0 的验收（`docs/evidence/ACCEPTANCE-v4.10.0.md`）判定 P0-1 只修好
多核一半并引入单核 10 ms 回归；本版逐条修复并在同一环境复跑
（`docs/evidence/ACCEPTANCE-v4.10.1.md`）：

| 项 | 报告判定 | 现状（v4.10.1） |
|---|---|---|
| P0-1 单核 syscall 延迟 | ⚠️ 回归（31,596,845 cycles） | **达成**：去掉 `!rq_has_runnable_other()` 门限；`-smp 1/2/4/8` 的 getpid 193/191/192/192 cycles、pipe 300 0.053–0.100 s；门禁 `scripts/verify_p01_latency.py` |
| §3.2 `[PF]` 诊断噪音 | ⚠️ 正常 COW 缺页也刷屏 | **修复**：默认编译关闭（`-DPF_RAW_DIAG=1` 可开），panic 前保留；门禁断言 0 行 |
| P2-1 doc-check WARN | ⚠️ 7 条 | **清零**：33 OK / 0 FAIL / 0 WARN |
| P0-2 实体机 | ❌ | **仍未做**（本环境没有物理机，如实记录，不宣称实机可用） |
| 复跑新发现 | — | `-smp 4` 约 1/4 启动永久丢核（exec 首帧竞态）**已修**；修复后 6/6 启动无风暴 |

---

## 附：本清单的来源

- `docs/evidence/ACCEPTANCE-LOG.md`（运行期服务/像素格式/签名/多 ESP 的实测与遗留）
- `LIMITATIONS.md`（架构限制、模块签名、KASLR、USB、网络、文件系统）
- `docs/archive/completion_status.md`（8 个模块标记为"部分"）
- 本轮 grep 复核：`drm_input_handle_mouse_*`、`kgdb_handle_remote`、`ipv6_recv` 三个
  函数**全树零调用者**；`make modules` 产物不进镜像；`squashfs0` 无驱动注册。
