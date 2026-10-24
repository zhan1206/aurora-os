# AuroraOS v4.6.0 深度审查修复报告

| 项目 | 内容 |
|---|---|
| 修复基准 | 2026-10-18 深度代码审查报告（514 项：24 Critical / 111 High / 198 Medium / 181 Low） |
| 修复批次 | v4.6.0（2026-10-24） |
| 修复方式 | 按模块划分 11 条工作流并行修复 + 独立审计复核 + 集成构建/QEMU 实测 |
| 代码变更 | 213 个已跟踪文件修改（+32.7k/−17.5k 行）、15 个依赖文件纳入版本控制、8 个空文件/孤儿文件清理 |
| 结论 | 24 项 Critical 全部完成代码级修复；High 绝大多数修复（少量如实标注 deferred/partial）；clean build 0 error 0 warning；QEMU 启动 + 自测 **206 executed / 206 recorded / 0 failed** |

---

## 1. 验证结果（可复现）

### 1.1 构建

在 WSL Ubuntu-24.04（x86_64-elf-gcc 13.3）中执行：

```bash
make clean && make -j8 iso
```

结果：**0 error / 0 warning**，生成 `build/kernel.elf` 与 `os.iso`（GRUB2 multiboot2）。
调试构建（独立对象目录）：`make BUILD_TYPE=debug iso`；实验性 UEFI loader：`make uefi`；样例模块：`make modules`。

### 1.2 启动与自测（QEMU 实测）

```bash
qemu-system-x86_64 -m 256M -cdrom os.iso -no-reboot -display none \
  -serial file:serial.log
```

串口关键输出：

```
Created user task pid=2 entry=0x40001780 cr3=0xff46000
Hello from userspace!
                                [ System Ready ]
======== All Tests Passed (206 executed, 206 recorded, 0 failed) ========
```

- 启动过程无 triple fault / 无 MCS panic / 无内核 #PF；
- 内核在启动阶段成功 `exec /hello`（静态用户映像链接在 0x40000000，高于 0 共享恒等映射区），用户态程序真实执行并通过 `write` 系统调用输出；
- 自测基线从 196 项提升到 **206 项**：删除 4 项"永真 PASS"，新增 14 项真实回归断言（见 §1.3）。

### 1.3 新增回归测试（boot 时执行，均可真实失败）

| 测试名 | 捕获的缺陷 |
|---|---|
| `user_page_present: rejects kernel identity map, accepts user page` | §4.1 用户指针未校验 PTE_USER / 低 1GiB 内核恒等映射 |
| `create_task: new task has no caps, init keeps full set` | §4.2 所有任务创建即满能力 |
| `signal delivery: trapframe rcx = handler (SYSRET contract)` | §4.17 信号投递缺 `tf->rcx`（用户处理器永不执行） |
| `page_ref: 1->2->1->0 -> page returned to buddy` | §4.5 页引用计数协议 |
| `seccomp: wrapped BPF_ABS offset rejected (no OOB read)` | §4.20 seccomp 32 位回绕越界读 |
| `block/wakeup: block, idempotent wake, scheduled and exited` | §4.8/§6.1 阻塞-唤醒协议与就绪树 |
| `pagetable: kernel identity guard keeps rest of 2MB mapped` | 启动 triple fault 根因（内核恒等 2MB 页被整条清除） |
| `sysfs: write+readback /sys/kernel/hostname (kernel staging buffer)` | §4.9/§4.1 VFS staging 契约与 sysfs 写路径 |

---

## 2. Critical（24 项）修复状态

> "代码级"表示已在源码中完成语义修复并有静态证据；"实测"表示有本次 QEMU/构建输出直接覆盖。凡未能实测的项均在下文如实注明。

| 编号 | 缺陷 | 状态 | 关键修复 / 证据 |
|---|---|---|---|
| §4.1 | 用户指针仅查上界、不查 PTE_USER，低 1GiB 内核映射可被用户读写 | 代码级 + 实测 | `pagetable.c` 的 `user_page_present`/`map_page` 拒绝 <1GiB 用户映射；`userspace.h`/`user_access.h` 统一边界；`vfs.c` staging 分类修正；回归测试 1、8 |
| §4.2 | 所有任务创建即满能力，`setuid(0)` 即 root | 代码级 + 实测 | `sched.c` create_task 能力清零、仅 init 满权；`syscall.c` setuid 家族真实权限检查 + euid 非 0 时 `cap_drop_privileged()`；回归测试 2 + identity 拒绝用例 |
| §4.3 | `clone_kernel_pml4` 共享 PDPT0，跨地址空间污染 | 代码级 + 实测 | `pagetable.c` 深拷贝用户子树、仅共享内核恒等子树；回归测试 `clone_current_pml4 (COW deep copy)` |
| §4.4 | TLB shootdown IPI 为空操作 | 代码级（单核实测；SMP 未实测） | per-CPU 邮箱 + IPI + ACK 屏障，可在持 `pt_lock`/关中断下调用；单核走本地 invlpg（本次 QEMU 单核验证路径） |
| §4.5 | 页引用计数收支失衡（退出泄漏 / munmap 误杀） | 代码级 + 实测 | 统一 `page_ref_count/inc/dec` 协议；fork/mmap/munmap/exit/swap/SHM 全路径接入；回归测试 4 + swap 用例 |
| §4.6 | COW 快速路径绕过 `mprotect` 只读 | 代码级 | 缺页 COW 入口校验 VMA `VM_WRITE`；`mprotect` 同步 VMA flags |
| §4.7 | `task_free` 永不可达（PID/资源泄漏） | 代码级 + 实测 | running 引用配对释放 + `exit_pending` 延迟释放；启动/退出/等待路径实测无泄漏 panic |
| §4.8 | 管道唤醒直接置 READY 不走就绪树（永久挂起） | 代码级 + 实测 | 统一 `task_block_current()`/`task_wakeup()`；pipe 读写回环用例通过 |
| §4.9 | VFS inode 生命周期 UAF（重复读 /sys 崩溃） | 代码级 + 实测 | inode refcount 协议 + dentry 绑定引用 + 伪文件系统缓存修正；sysfs 读写回环实测通过 |
| §4.10 | module `total_size` 从未累加（模块子系统死代码） | 代码级 + 实测 | 镜像化加载（一次读入、验签、解析同副本）+ 段尺寸累加 + 溢出检查 + PLT32 重定位；模块自测通过，`make modules` 可用 |
| §4.11 | ext2 GD 表 32 位溢出堆溢出 | 代码级 | mount 期全量几何/容量双向校验，非法镜像拒绝 |
| §4.12 | FAT32 fat_cache 尺寸不一致越界 | 代码级 + 实测 | mount 期 `total_clusters+2 ≤ spf*bps/4` 等不变式；FAT32 自测通过 |
| §4.13 | squashfs 解压失败回退造成堆溢出 | 代码级 | 删除回退路径，损坏/超长输入显式拒绝 |
| §4.14 | ELF IRELATIVE 在 ring0 执行文件代码 | 代码级 + 实测 | 内核不再执行 ifunc resolver（也不关 SMEP）；ifunc 由用户态 ld.so 解析，静态对象显式失败；`/hello` 实测执行 |
| §4.15 | TCP 选项零长度死循环（单包冻结内核） | 代码级（无真实网卡 e2e） | 所有选项循环 `len≥2` + `pos+len≤opt_len` + 严格前进；QEMU 无 NIC，未做报文级实测 |
| §4.16 | IPv4 分片位图完成判定错误 | 代码级（无真实网卡 e2e） | bitmap 全 1 判定 + 8 字节粒度假重 + 按保存的 protocol/src/dst/len 分发；同上未报文级实测 |
| §4.17 | 信号投递缺 `tf->rcx`，用户处理器永不执行 | 代码级 + 实测 | 投递三件套补齐（rcx/rip/rsp）；回归测试 3 实测通过 |
| §4.18 | NVMe PRP 双重跳页 | 代码级（无 NVMe 设备） | PRP1 偏移→PRP2→链式 PRP list 重写，覆盖任意长度；QEMU 无 NVMe，未设备级实测 |
| §4.19 | NVMe sq_head 永不回收 | 代码级（无 NVMe 设备） | CQE sq_head 回收 + 有界超时 + 超时 mark-dead；同上 |
| §4.20 | seccomp 32 位回绕内核越界读 | 代码级 + 实测 | 五处 `(uint64_t)k + n` 边界 + 零长度拒绝；回归测试 5 |
| §4.21 | CI CFLAGS 覆盖导致必然编译失败 + 冒烟 grep 不存在的字符串 | 代码级（CI 未在 GitHub 执行） | `WERROR=1` 追加式编译；冒烟改为真实 `All Tests Passed`；JUnit 真实生成；删除表演式 screenshot/macOS 作业 |
| §4.22 | release 流水线参数错误、引用不存在的目标/产物 | 代码级（CI 未在 GitHub 执行） | 用户态/嵌入改走根 Makefile；tag 校验隔离注入；产物缺失 fail；`make modules`/UEFI 产物链补齐 |
| §4.23 | `.git/config` 内嵌真实 GitHub PAT | 实测 | remote URL 已去除凭据（前端仅剩 `https://github.com/zhan1206/aurora-os.git`）；**用户仍需在 GitHub 侧吊销该 token** |
| §4.24 | `panic.h`/`elf2efi.py` 等依赖未跟踪，提交后不可构建 | 实测 | 15 个未跟踪依赖（panic.h、elf2efi.py、libc.h、qmp_screenshot.py、7 个 harness 脚本、ROADMAP 等）已纳入本次提交；空文件/孤儿文件清理 |

---

## 3. High / Medium / Low 修复概况

逐条修复表见 `.review/FIX-<module>.md`（mem-core / sched-ipc / sys-abi / vfs-fs / disk-fs / drivers / net-stack / kernel-core / boot-arch / build-docs / userspace，共 11 份）。摘要：

| 模块 | 主要成果 |
|---|---|
| 内存管理 | buddy/slab 重写（锁外写、双重释放、order 校验）、COW 窗口、大页语义、swap 重写（含槽位编码修复）、MCS 锁按任务递归检测、ASLR/KASLR 诚实化 |
| 调度/IPC/信号 | schedule/task 生命周期重写、TLB 邮箱、pipe EOF/EPIPE、System V sem/msg/shm 语义、SIGSTOP/CONT、sigreturn 掩码 |
| 系统调用/安全 | fd 六类 tag 编码（FILE/CAP/CONSOLE/UDP/TCP/EPOLL）、TCP 真进 fd 表、能力模型、module 镜像化加载、seccomp |
| VFS | inode refcount 协议、路径解析/symlink/no-follow、unlink-while-open、伪文件系统 refcount/缓存修正 |
| 磁盘 FS | ext2/fat32/squashfs 边界与几何校验、journal/fsck 修复、ELF 加载器 argv/解释器校验、IRELATIVE 移除 |
| 驱动 | NVMe/virtio/xHCI/DRM/compositor 关键缺陷修复；无硬件路径保证健壮降级 |
| 网络栈 | TCP 选项/分片/生命周期/SACK/重传、DHCP/DNS/HTTP/IPv6、AF_UNIX 引用计数 |
| 内核基础设施 | console irqsave、panic 持久计数/默认停机、perf 不再破坏 PIT、selftest 去永真 + 新增回归、kgdb/日志/格式化器 |
| 引导/异常 | syscall 出口窗口、用户态异常信号化（不再 panic 整机）、KGDB r12、UEFI EBS 重排、多架构"占位骨架"诚实化 |
| 构建/CI/文档 | Makefile 真实修复（WERROR/独立构建目录/用户态 4GiB 链接/clean/modules）、CI 真实门禁、文档与代码事实对齐、仓库卫生（清理约 130MB 生成垃圾） |
| 用户态 | libc 越界/`_start` ABI/真实 brk、ld.so PLT 寄存器保存 + IRELATIVE、内核 shell 管道/重定向重做、user/{cat,echo,ls} 纳入构建、模块元数据 |

Medium/Low 项按报告逐条处理，绝大多数已修复；无法安全完成或属独立特性的项见 §4。

---

## 4. 未修复 / 部分修复 / 明确限制（如实）

| 项 | 状态 | 原因 / 影响 |
|---|---|---|
| KASLR | 未实现（诚实化） | 内核为非 PIE 固定地址映像；启动日志与文档已明确 "not applied"，不再宣称启用 |
| `current` 完整 per-CPU 化 | partial（已封堵损坏路径） | 完整方案需改 pit_handler/syscall/elfloader 的全局引用与初始化顺序；当前用 BSP 门控防止 AP tick 破坏状态 |
| per-task 栈金丝雀 | deferred | 需工具链/入口配合，当前为全局 canary + 启动检查 |
| MAP_SHARED 在 fork 后的 COW 语义 | 已知限制 | 引用计数正确，但 fork 仍按 COW 处理共享页（无 per-VMA 共享锁重构） |
| ext2 >4GiB 大文件 | 已知限制 | 磁盘 `i_size` 32 位；显式 EFBIG 封顶，不再回绕 |
| squashfs 压缩算法 | 已知限制 | 仅 zlib；XZ/LZ4 明确拒绝 |
| HTTP chunked | 已知限制 | 明确报错，不静默当成功 |
| AF_UNIX fd 编码 | 与契约字面不一致 | 仍为 untagged 裸指针 + magic 校验（由 sys-abi 与 net-stack 协商保留，避免行为回归） |
| vfork | 行为说明 | 子进程改为 COW 克隆页表（不再共享父 PML4），消除父页表 UAF；父阻塞至子 exec/exit 的可观察语义保持 |
| SMP/AP 调度 | 未实测 | 本机 QEMU 单核；TLS/AP 路径仅代码级 + 防御性门控 |
| NVMe / virtio-net / xHCI / 真实网卡报文 | 未设备级实测 | QEMU 无对应硬件/网卡；保证无硬件时探测失败路径健壮、不 panic |
| UEFI 引导链 | 未 OVMF 实测 | EBS 排序/句柄/符号解析已按规范重排；GRUB 路径为实测路径 |
| 多架构（aarch64/riscv64/loongarch64） | 不可运行骨架 | 已修正明显规格错误并移除虚假宣称；无构建目标/调度帧契约/中断与 syscall ABI |
| §4.23 token 吊销 | 用户动作 | 本地 `.git/config` 凭据已移除；GitHub 侧 token 需用户自行吊销 |
| CI 真实运行 | 未在 GitHub 执行 | workflow YAML 已通过本地解析与脚本模拟；真实 runner 结果需推送后确认 |

---

## 5. 工程与安全改进

- **构建**：`make` 单命令从干净 checkout 产出完整 ISO（含 9 个用户态程序 + 嵌入）；`BUILD_TYPE=debug` 独立对象目录；`WERROR=1` 门禁；`make modules`/`make uefi` 真实目标；`clean/distclean` 完整。
- **CI**：删除"表演式"截图与 macOS 作业、假 lint 步骤；CFLAGS 覆盖、grep 字符串、JUnit 生成、QEMU 判定、cppcheck 判定、selftest 计数全部改为真实门禁；workflow 增加最小权限与 action pin。
- **仓库卫生**：清理约 130MB 未跟踪生成物（`scripts/logs`、`.workbuddy`、调试日志/镜像/pcap 等），`.gitignore` 覆盖生成物与内部审查工件。
- **文档**：README/LIMITATIONS/CHANGELOG/CONTRIBUTING/docs 共 20+ 份对齐 v4.6.0 事实；删除 SMP/KASLR/多架构/模块签名/测试报告等不实宣称。
- **安全**：用户/内核边界（PTE_USER + 地址下界 + staging 契约）、能力模型、fd 类型编码、seccomp 64 位边界、ELF IRELATIVE 移除、CI 注入面收敛、PAT 移除。

---

## 6. 复现与审查材料

- 逐条修复证据：`.review/FIX-<module>.md`（11 份，含文件:函数、验证方式、deferred 原因）
- 独立审计：`.review/AUDIT-v4.6.0.md`（24 Critical 逐条 + High 抽查 + 伪造/桩检测）
- 修复契约与跨模块接口：`.review/FIX_CONTRACT.md`
- 运行时日志：`.review/qemu_final2.log`（206 项全绿）、`.review/build_full.log`

> 说明：本报告只陈述可复现的证据。凡标注"未设备级实测/未在 GitHub 执行"的项，均为环境限制而非声称已验证；"代码级"指完成源码语义修复并通过静态/语法/链接检查，未被本次运行环境覆盖。

---

*v4.6.0 修复批次，2026-10-24。*
