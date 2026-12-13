# AuroraOS Changelog

> **本文件只保留最新一版的详细记载**（当前 v4.12.0）。全部历史版本在
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)，
> 按时间倒序、格式相同；`git log` 与 release tag 是第二份备份。
> 统一格式：`## 版本号 (日期) — 标题`，正文按「新增 / 修复 / 改进」分类列出关键项。
>
> **完整性说明（v4.6.0 起）**：仓库历史上有 18 个带 release 提交的版本没有补写条目，
> 本文件不再追认这些版本的细节（不编造历史）；自 v4.6.0 起，每个 release 提交必须
> 同时补一条本节条目，并由 `scripts/audit_changelog.sh` 在 CI 中校验
> `version.h` / 本节标题 / README 版本徽章三者一致。

---

---

## v4.12.0 (2026-12-13) — 收尾批次：v4.11.0 核验报告 §8 全部 16 项 + 5 项部分修复 + P3 归档项

输入是 2026-12-12《AuroraOS v4.11.0 修复核验报告》。该核验认可 12 项 P0 全部真实修复，
但列出三类残留：**§8「修复引入/暴露的新问题」16 项**（前 4 项建议优先处理）、
**被下调为「部分修复」的 5 项**（P1-1/P1-9/P1-20/P1-36/P2-15），以及 **P3 质量债**里
仍标「未修复」的条目。本批把这 16 项全部处理完，5 项部分修复全部补齐，并顺手清掉
一批 P3 与 §11 第二轮发现。源码标注统一为 `FIXED (v4.12.0)`。

### 修复（§8 前四项：核验报告建议优先处理）

- **§8 #1 ≠ P1-9 vfork 父进程永久挂起**：v4.11.0 把 `vfork_done` 清零前移到
  `sched_start_task()` 之前，但父进程在 publish 与 `task_block_current()` 之间仍是
  TASK_RUNNING，子进程在此窗口 exec/exit 时的 `task_wakeup()` 是**文档化的 no-op**，
  父进程随后阻塞且再无人唤醒（比修复前「停摆到子退出」更糟，因为 exit 的补偿唤醒
  以 `vfork_done == 0` 为门而父进程已清过它）。新增
  `task_block_current_unless()`：把「条件重测」与「发布 TASK_BLOCKED」放进**同一个
  `rq->lock` 临界区**，生产者的 `task_wakeup()` 取同一把锁，因此不可能双方都错过。
  另加 `vfork_wait_pid` 身份门：唤醒必须来自**本次** vfork 的子进程，消除了「上一个
  vfork 的子进程迟到 exit 会伪唤醒父进程、使其在子进程仍共享地址空间时继续运行」的
  窄窗口（vfork 的全部意义所在）。
- **§8 #2 ≠ P2-15 `signal.c` sigframe 裸拷贝**：用户栈上最后两处 `stac()/memcpy()/clac()`
  改为 `ucopy_to_user()`（走 `__ex_table`）。CLONE_VM 兄弟线程在「校验 → 拷贝」之间
  munmap 用户栈时，内核态 not-present #PF 现在被 fixup 成 -EFAULT 并走既有的
  `do_signal_default()` 失败分支，不再 panic；同时把已发布的半成品帧的
  `saved_rip/saved_rsp` 清掉，避免后续 sigreturn 恢复到错误上下文。
  `pipe.c` 里同一模式的裸 `stac/memcpy` 一并删除（那里按 VFS 契约本就只接内核缓冲）。
- **§8 #3 ≠ P1-20 FAT32 四把自旋锁跨可睡眠 I/O**：`fat32_fsinfo_lock` /
  `fat32_alloc_lock` / `fat32_chain_lock` / `fat32_dir_lock` 与 per-inode
  `write_lock` 全部换成新的 `kernel/sleep_mutex.c`（阻塞互斥）。该原语把
  `block_dev.c` 的私有实现提升为共享对象：FIFO 等待队列、`task_block_current()` 在
  队列锁内发布 BLOCKED、unlocker 转移所有权后 `task_wakeup()`。**block_dev 的等待
  链表同时从 LIFO 改为 FIFO**（§8 #11：头插 + 「唤醒最老等待者」注释相反，负载下
  老兵可被无限超越）。新增启动自检 `[PASS] P1-20: sleep mutex protocol
  (held/transfer/FIFO)`。
- **§8 #4 secboot `rotate` 不产出 dbx 载荷**：`rotate` 记录吊销条目却从不写
  `dbx-<serial>.der`，全新 `gen-platform` 目录「rotate → enroll」**不产生 dbx.auth**
  （仓库里靠历史遗留 der 文件掩盖）。三层修复：吊销条目内嵌 `der_b64` 使状态自包含；
  `rotate` 写侧文件；`enroll` 对「有条目但取不到载荷」**硬失败**（此前静默跳过 =
  生成一份漏掉吊销项的 dbx.auth，即固件仍信任本平台自以为吊销的证书）。实测：
  `gen-platform → rotate → enroll` 现在产 `dbx.auth (1 revoked cert)`；删掉侧文件仅靠
  `der_b64` 仍可产；两者都缺时报错退出且不写 dbx.auth。

### 修复（§8 其余 12 项）

- **#5 ≠ P1-36 `sys_recv`/`sys_recvfrom` 假 EOF**：`read()` 在 v4.11.0 修好但 recv 族
  没同步——UDP 无数据返回 0、TCP 无数据也返回 0。现在两者按 `sys_read` 的同一政策：
  空队列 EAGAIN，`0` 只代表真正的零长数据报；TCP 用 `tcp_peer_closed()` 区分真 EOF。
- **#6 ≠ P1-1 锁纪律两套并存**：`mem.c` / `console.c` 在 v4.11.0 改成「先抢锁后 CLI」，
  与 `mcs_lock.h` 的 `spin_lock_irqsave_ex`（先 CLI）矛盾。**「先抢锁后 CLI」是不安全的**：
  MCS 用「当前任务是持有者」判递归，中断不改变当前任务，因此落在这一个指令窗口里的
  IRQ 会被判为递归而**走进临界区**（signal.c 记录的 S-C3 就是这个机制）；对
  buddy_lock 而言 IRQ 路径确实会分配，属真实的内存损坏窗口，而非理论问题。两处统一
  改为 `spin_lock_irqsave_ex`。当初促成那次改动的是 TLB shootdown ACK 饥饿，而它已由
  P0-5 的延迟释放队列兜底（等不到 ACK 只延迟归还一页，绝不 UAF/死锁）。
- **#7 ≠ txq 满时 close 的 FIN 被丢**：`tcp_txq_push()` 失败时 FIN 既未入队也未置
  `fin_sent`，于是对端收不到 FIN（回落到 60 s reaper），且 v4.11.0 的 FIN 重传因以
  `fin_sent` 为门而**永远无法武装**。控制段（无载荷 FIN/RST/SYN）现在可动用 16 帧保留额，
  数据段仍受原上限约束——内存上界不变。
- **#8 ≠ MAX_TASKS 全局闸门包含内核线程**：新增每线程组上限
  `MAX_THREADS_PER_GROUP = 64`（`sched_thread_count()` 含 zombie，否则「只 clone 不 reap」
  可绕过），并把「表满」与「分配失败」区分开：前者 `EAGAIN`（可重试），后者 `ENOMEM`
  （此前一律 ENOMEM，把临时线程上限报成永久性内存耗尽）。
- **#9 `architecture.md` 自相矛盾**：§7.4 新文本与同文件 4 处「AP 不执行任务」旧文本
  并存，另 :201「模块签名占位 XOR」、KASLR「未实现」均为 v4.7.x 前的旧叙述。
- **#10 TCP 每包两次 kmalloc → 登记**：txq 帧 + 以太帧的翻倍开销是「性能换正确性」的
  有意取舍（P1-35 把发送移出 `tcp_lock` 的代价），此前未登记；已写入 LIMITATIONS。
- **#11 block_dev 等待队列 LIFO**：见 §8 #3（改为共享 sleep_mutex，FIFO）。
- **#12 `fd_udp_set_port` 无锁写 fd 槽**：P0-11 覆盖了 close/dup2/fork 但漏了 bind。
  读槽→判类型→写回三件事现在同一个 `fd_create_lock` 临界区，兄弟线程 close 不再把
  槽位"复活"、绑不同 socket 也不再覆盖别人的条目。
- **#13 `tools/keys/README.md` 表述过宽**：`.dockerignore` 只排除 `tools/keys/sb/`
  （容器内 `make iso` 需要模块签名测试密钥），原文写成「排除 `tools/keys/`」。
- **#14 seccomp ABI/fork 继承缺回归**：`syscall_test` 增加 seccomp 过滤器继承与
  ABI 参数断言，修复不再是「无护栏」。
- **#15 `drm.c` damage 注释不实 + 四死字段**：注释声称「damage consumed by this frame」，
  但 `dirty` 从不被读、`dirty_region_*` 四字段零使用。注释改为如实说明（该合成器无
  per-window backing store，每帧都从窗口表重建，故全量重绘），死字段删除，
  「全帧重绘」登记进 LIMITATIONS。
- **#16 台账称「延迟/泄漏计数在 /proc 可查」但无消费者**：新增 `/proc/tlb`，输出
  `deferred_pending/capacity/released/leaked`（实测可读，见「验证」）。

### 修复（核验报告下调为「部分修复」的 5 项，全部补齐）

- **P1-1** 见 §8 #6（锁纪律统一）。**P1-9** 见 §8 #1。**P1-20** 见 §8 #3。
  **P1-36** 见 §8 #5。**P2-15** 见 §8 #2。

### 修复（P2 / P3 / §11 第二轮）

- **P2-22 pipe 自制 cmpxchg 锁**：TAS 锁无公平性、无持有者身份、诊断不可见，是内核里
  最后一个私有锁实现，改为 `spinlock_t`（MCS），40 处调用点不动。
- **P2-27 / P2-40**：见下「仍未做」（结构性重构，工程量与回归面超出本批范围，
  但已在 LIMITATIONS 明确登记为长期项而非「已完成」）。
- **§6.A A1 FIONREAD**：原来只要有输入就返回 1，现在返回控制台**真实可交付字节数**
  （排队行长度 + 正在编辑的行），`FIONREAD` 驱动的缓冲区估算不再基于谎言。
- **§6.A A3 kill(-pgid) / kill(0) / kill(-1)**：负数 pid 过去一律 EINVAL，POSIX 作业
  控制无法工作（shell 的 ^C 只能打到前台进程本身，管道杀不掉）。现在按进程组解析
  （-1 = 广播），按**组长**投递以保持「每进程一次 + 线程组扇出」语义；权限检查下沉到
  每个目标（`cap_can_kill()` 对非正 pid 改为「交由 do_sys_kill 逐目标裁定」，否则
  任意用户可打任意组）。同时 `kill(pid, 0)` 不再是 EINVAL，而是 POSIX 的
  **存活探测**（shell/库都用它判进程是否还在）。
- **§6.A A6**：9 处 `if (!current) { current->... }` —— 守卫内解引用刚刚判空的指针，
  改为直接返回。
- **§6.A A9**：`strtok()` 新增 `strtok_r()`（可重入形式，`strtok` 变成它的薄包装）；
  errno 仍为每进程（见 LIMITATIONS：用户态 ABI 无 TLS 块，FS 基址被内核金丝雀占用）。
- **§6.B B3**：`net.h` 里一组死的 UDP fd 编码宏（`UDP_SOCKET_PORT_MASK`/`SLOT_*`/
  `GET_PORT`/`GET_SLOT`/`MAKE`/`IS_UDP`）删除——真实编码是 `syscall.h` 的 `FD_UDP_MAKE()`，
  而 `UDP_SOCKET_MAKE(port)` 甚至无法编码它自己 `SLOT_SHIFT` 描述的槽号。
- **§6.B B7 `/dev/random` 与 `/dev/urandom` 同一实现**：软件回退是单次 TSC 播种的
  xorshift64*（可预测）。现在两者都用内核 ChaCha20 池（`aslr.c`）；`/dev/random`
  只在池**拿到过 RDRAND** 时立即服务，否则等一段**有界**时间（≤20 ticks）后降级并告警
  ——绝不无限期睡在内核态（v4.6.0 修掉的缺陷）。新增 `sched_sleep_ticks()` 供非
  syscall 路径做有界睡眠。
- **§6.B B9**：`smp.c` 里 3.9 KB 的 `static const uint8_t trampoline_code[]` 死数组删除
  （`build_trampoline()` 才是真实实现，两者长期并存且死的那份 lgdt 从来不对）。
- **§6.D D10 锁屏任意输入即解锁**：解锁现在需要口令（`lock [passphrase]`，默认
  `unlock`），输入时遮蔽回显（`console_set_echo_mask`），错误则保持锁定并重绘。
  如实声明：这是**防旁人的屏幕锁**，不是认证边界（无密码数据库、重启即清），
  已写进 LIMITATIONS。
- **§6.D D14 动态链接 exec 丢 argv**：`exec_elf(path)` 的公开签名根本没有 argv，
  内核 shell 走动态分支时只传 `argv[0]=path`，`exec /dynhello a b` 里 a/b 全部丢弃
  （shell 注释自认）。新增 `exec_elf_argv(path, argv, envp)`，动态与静态分支都收到
  真实向量，`exec_elf()` 保留为兼容包装。
- **§6.E E4 `PAGE_SIZE` 多处定义**：现统一到 `include/types.h`（`mem.h` / `pagetable.h`
  只保留受 `#ifndef` 保护的别名）。
- **§11.2 MCS 全零面包屑**：`mcs_slot_alloc()` 过去先置位 used 再说填帧，TLB 放弃路径
  的「谁持有锁」诊断因此会打印 `holds lock 0x0 (caller 0x0, enqueued=0)`——什么都没
  指出。现在**拿到槽位的那一刻**就写入 lock/caller/owner（必须在 CAS 之后：写在
  CAS 之前会被在中间抢占同一槽位的 IRQ 覆盖，实测会触发 stage-8 panic），
  `spin_unlock()` 也会跳过尚未发布 node 的帧。诊断现在报
  `target CPU 3 slot 0 holds lock 0x…(caller 0x…)`。
- **§11.4 分配器无 malloc 注解**：`kmalloc()` 加 `__attribute__((malloc))`；
  `alloc_pages()` 明确**不加** `alloc_size`（参数是阶不是字节数，加了就是撒谎），
  理由写在声明处。

### 验证

- 干净串行全量构建（WSL，`make -j1 WERROR=1`，内核必须串行）：exit 0，**0 error、
  0 C 警告**，仅 3 条与本批 diff 无关的既有 ld 警告（`gdt.o` 只读段重定位 /
  RWX LOAD 段 / PIE 的 DT_TEXTREL）。
- QEMU/KVM 实测（BIOS + GRUB ISO）：单核 `All Tests Passed (320 executed, 320 recorded,
  0 failed)`（v4.11.0 为 318，+2 = sleep_mutex 自检 + kill 组/探测自检）；
  四核 `322/322/0`（v4.11.0 为 320）。
- ring-3 回归：`SYSCALL-TEST: 46 passed, 0 failed`；`fault_test 4 passed, 0 failed`；
  `pthread_test: ALL OK`（含 shared fd / cleanup / pthread_kill / join-self EDEADLK）。
- 运行时新增证据：`cat /proc/tlb` → `deferred_pending: 0 / capacity: 256 /
  released: 0 / leaked: 0`；四核启动日志中的 MCS 面包屑已带真实 lock/caller。
- **本批自己踩到并修掉的一个回归**：MCS 帧预填充最初写在 CAS 之前，被「CAS 前插入的
  IRQ 抢走同一槽位」的场景打穿——实测 `MCS LOCK PANIC: stage=8 … node=0`。改为 CAS
  之后填充 + `spin_unlock()` 跳过 node 未发布的帧后消失。此事同时说明 §11.2 的诊断
  并不是装饰品：它直接定位了这次 panic。

### 仍未做（诚实记录，均已登记）

- **P2-27**（fs lookup 双写并存）、**P2-40**（fs.h/fat32.h 结构重构）、**§6.E E2**
  （`emit_dirent` 七份副本合并）：结构性重构，回归面覆盖四个文件系统 + 全部分区路径，
  本批不硬做；LIMITATIONS 明确登记为长期项。
- **§6.D D5/D6/D7/D8**（ECDSA 模偏差/low-s、ASN.1 高标签号、RFC 6979 续推、KDF）：
  密码学实现层面的加固，需要专门的向量测试（`scripts/rfc6979_check.py` 已在仓库），
  未在本批改动；LIMITATIONS 保留如实条目。
- **§6.D D15**（`run_pipeline` 竞态）、**§6.D D16**（文档口径残留）、**§6.E E5/E7/E9–E14**、
  **§6.C C1/C7**：质量债/性能项，逐条仍以「成立」状态留在 LIMITATIONS 与审查报告里，
  不假装已修。
- 实体机 / 实体固件 Secure Boot / GUI 逐帧目视 / 真实网卡互传：同前，未做。

---

> 更早的版本（v4.1.5 – v4.11.0）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。
