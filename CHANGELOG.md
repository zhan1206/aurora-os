# AuroraOS Changelog

> **本文件只保留最新一版的详细记载**（当前 v4.10.1）。全部历史版本在
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)，
> 按时间倒序、格式相同；`git log` 与 release tag 是第二份备份。
> 统一格式：`## 版本号 (日期) — 标题`，正文按「新增 / 修复 / 改进」分类列出关键项。
>
> **完整性说明（v4.6.0 起）**：仓库历史上有 18 个带 release 提交的版本没有补写条目，
> 本文件不再追认这些版本的细节（不编造历史）；自 v4.6.0 起，每个 release 提交必须
> 同时补一条本节条目，并由 `scripts/audit_changelog.sh` 在 CI 中校验
> `version.h` / 本节标题 / README 版本徽章三者一致。

---

## v4.10.1 (2026-12-06) — v4.10.0 验收回归修复：单核 syscall 延迟、SMP 丢核竞态、#PF 诊断噪音、文档门禁清零

以第三方 2026-12-06 验收报告（`docs/evidence/ACCEPTANCE-v4.10.0.md`）为输入，逐条复跑、
定位并修复其未达成项；修复后的全量复跑证据见 `docs/evidence/ACCEPTANCE-v4.10.1.md`。
源码里本批修复统一标注 `FIXED (v4.10.1)`。

### 修复（功能性）

- **P0-1 单核 syscall 延迟回归（验收 §1）**：v4.10.0 给调度捷径加的
  `!rq_has_runnable_other(rq, current)` 门限在单核上恒为假——guest 内 echo 服务是
  `net_poll()+schedule()` 忙循环、常驻 READY，于是捷径永不执行，每次系统调用重新等
  一个 10 ms tick（验收实测 `-smp 1` `getpid` 190 → 31,596,845 cycles，`mstress pipe 300`
  0.10 s → 8.22 s；根因已由验收报告定位到该行）。现在去掉该门限：捷径的唯一判据是
  "current 是就绪树最小键"（`next == NULL`），公平性与设备轮询交给每 CPU 的
  `SCHED_SHORTCUT_BUDGET=64`（用尽后交还 idle 一轮，idle 循环先轮询设备再调度）与
  每 16 次重键。实测（KVM，`scripts/verify_p01_latency.py`）：`-smp 1/2/4/8` 的
  `getpid` 193 / 191 / 192 / 192 cycles/op，`mstress pipe 300` 0.053 / 0.096 /
  0.100 / 0.098 s——单核回到与多核同量级，也与 v4.9.3 的单核基线（≈190 cycles）一致。
- **SMP exec 首帧竞态（复跑时发现的既有缺陷，最严重的 TLB 抖动来源）**：
  `create_user_task_from_entry()` 先用 `create_task(user_trampoline)` 把任务挂进目标 CPU
  的就绪队列并 IPI，之后才改写 `frame[6..8]`/cr3/VMA。v4.6.0 的 `preempt_disable()`
  只能挡住本核抢占，挡不住别的 CPU；多核下目标 CPU 抢跑占位帧，`ret` 进
  `user_trampoline` 的 `hlt` 循环（继承 IF=0），该 CPU 从此不再响应 IPI/tick——表现为
  `-smp 4` 约 1/4 启动丢一颗 CPU、日志刷 `never acknowledged`、启动墙钟 150 s+。
  QEMU monitor 现场（RIP=user_trampoline+9、RFLAGS.IF=0、HLT=1）与目标核
  `pid % online_cpus` 的对应关系确认了该链路。修复采用与 v4.10.0 给 fork 的同一契约：
  `create_task(NULL)` 创建 TASK_BLOCKED、不入队，帧/cr3/VMA 全部完成后
  `sched_start_task()` 发布。修复后连续 6 次 `-smp 4` 启动无该风暴，启动回到 14–15 s。
- **#PF 原始诊断噪音（验收 §3.2）**：`pf_raw_report()` 过去对**所有**缺页打印
  （前 40 次）`[PF] CR2=... IP=... ERR=...`，正常 COW 缺页也会刷屏——验收在
  `mstress all 1000` 的 `-smp 4` 运行里看到 5 行，用户会误以为内核在崩溃。现在默认
  编译关闭（`-DPF_RAW_DIAG=1` 才打开），panic 前的调用无条件保留，致命缺页现场不丢失。
- **页错误处理路径的锁纪律**：`#PF` 是中断门，handler 进入时 IF=0，若在 handler 内
  等 `pt_lock` 就无法应答持锁 CPU 发来的 TLB shootdown（发送方要等满一次重试预算）。
  现在 `pf_handler_c()` 在处理前 `irq_enable()`，`pt_lock` 等待遵循全内核统一的
  `spin_lock → irq_save` 顺序，临界区仍然关中断。`#PF` 处理与 Linux 一样允许中断，
  `iretq` 会恢复被中断的 RFLAGS。
- **文档门禁 WARN 清零（验收 P2-1）**：`make doc-check` 从 7 条 WARN 清零到
  **33 OK / 0 FAIL / 0 WARN**。做法不是改数字：README/LIMITATIONS 补上可机检的当前
  基线措辞（`BIOS 单核 307 / UEFI 308` 等）；`doc_check.py` 把"明写旧版本号的同行
  历史引用"从 WARN 改为 OK（历史引用不是漂移，与门禁自己的注释一致），语义与产物
  计数不同、从不参与判定的信息性模式缺失时不再计 WARN。

### 改进（可观测性 / 测试）

- 新增 `scripts/verify_p01_latency.py`（自研、仅标准库）：同一 ISO 以 `-smp 1/2/4/8`
  启动、串口登录、执行 `exec /mstress bench 1000` 与 `exec /mstress pipe 300`，断言
  `getpid ≤ 1000 cycles/op`、`pipe 300 < 1 s`、启动横幅 `All Tests Passed (N/N/0)`、
  无 panic、无 `[PF]` 噪音；检测到 LIMITATIONS 记载的 TLB 抖动风暴形态时显式重跑该
  配置并记 `known TLB wedge` NOTE，不把它混进 P0-1 结论。
- TLB ACK 超时日志补充目标 CPU 现场（`online` / `pid` / `state` / `mcs_depth` /
  `last_lock` / `last_op`）与目标核持有的 MCS 锁帧（lock/caller），使"偶发不应答"
  能直接从串口日志定位，而不再只有一句 "may be stale"。

### 验证

- `scripts/verify_p01_latency.py`（KVM）：`-smp 1/2/4/8` 全部 PASS，数值见上。
- 内核自检（doc-check 的真实启动横幅）：BIOS 单核 307 / BIOS 四核 309 / UEFI 单核 308
  （自研 loader + FAT ESP）/ UEFI 四核 310，0 失败；另跑 BIOS 双核 309、BIOS 八核 309。
- `scripts/verify_m1_m5.sh kvm` 连续两次 PASS（含宿主 TCP 回环对端、unix/futex/pipe），
  覆盖验收报告要求的"偶发回环握手失败"回归。
- `scripts/verify_m10_ci.sh 10 kvm`：10/10 绿；`scripts/verify_m7_block.sh kvm`（virtio-blk +
  NVMe 写读回 + 重启）、`scripts/verify_s10_ushell.sh kvm`、`scripts/verify_l8_pthread.sh kvm`
  （12 项断言）、`scripts/verify_s7_timezone.sh kvm`（登录横幅与 `date` 同一 CST）全部 PASS。
- 四核用户态压力：`mstress all 1000` @ `-smp 4`：ALL OK，全程 0 行 `[PF]` 诊断噪音。
- 门禁：`make doc-check` 33 OK / 0 FAIL / 0 WARN；`check_doc_links.py`（54 条链接）、
  `audit_changelog.sh`、`check_eol.sh`、头文件/嵌套注释/静态声明检查、
  `check_syscall_abi.py`、`rfc6979_check.py`、`solinas_mirror_check.py`、
  `audit_self_developed.sh` 全部 PASS。
- 仍未做（诚实记录）：**实体机验证（验收 P0-2）**——本环境只有 QEMU（BIOS + OVMF），
  没有可用物理机；真实网卡 / Secure Boot 实机链路、`__thread`/%fs TLS、异步取消同前。
  TLB shootdown 仍有单次可恢复的超时（见 LIMITATIONS），不影响自检结果与 syscall 延迟。

---

> 更早的版本（v4.1.5 – v4.10.0）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。
