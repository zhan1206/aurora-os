# AuroraOS Changelog

> **本文件只保留最新一版的详细记载**（当前 v0.0.1）。全部历史版本在
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)，
> 按时间倒序、格式相同；`git log` 与 release tag 是第二份备份。
> 统一格式：`## 版本号 (日期) — 标题`，正文按「新增 / 修复 / 改进」分类列出关键项。
>
> **完整性说明（v4.6.0 起）**：仓库历史上有 18 个带 release 提交的版本没有补写条目，
> 本文件不再追认这些版本的细节（不编造历史）；自 v4.6.0 起，每个 release 提交必须
> 同时补一条本节条目，并由 `scripts/audit_changelog.sh` 在 CI 中校验
> `version.h` / 本节标题 / README 版本徽章三者一致。

---

## v0.0.1 (2026-12-26) — 首个正式版

首个对外正式发布版本。版本号从这个版本起重新编号为 v0.0.1：代码与开发序列的
v4.15.1 相同（v4.15.1 的完整修复说明在归档 `docs/release-notes/CHANGELOG-archive.md`），
本批只做发布收尾，**没有内核行为变更**。

### 内容

- 功能集为 v4.6.0 → v4.15.1 的累加：BIOS/UEFI 启动与自研 EFI loader、KASLR、
  per-CPU 调度、ext2/FAT32/squashfs、virtio-blk/NVMe、USB 存储与 HID、
  GOP/VBE 32/24/16bpp 显示 + 合成器、ARP/IPv4/IPv6 最小栈 + TCP/UDP + DHCP/DNS、
  seccomp/capability、ECDSA 模块签名、RSA-2048 签名内核、KGDB、自研 pthread
  （cond/rwlock/once/barrier/取消/共享 fd 表）等。
- 自检基线：BIOS 1C **324** / 4C **326**，UEFI loader 1C **325** / 4C **327**；
  ring3 `syscall_test` **52 passed / 0 failed**；`make doc-check` 32 OK / 0 FAIL。
- 发布收尾：`docs/evidence/v4.15.1/` 的 7 份验收日志改为纳入仓库（此前被 `*.log`
  忽略）；发布说明进入 `docs/release-notes/v0.0.1.md`；`/release/` 加入 `.gitignore`；
  版本号同步到 `version.h`、README 徽章 / `DOC-NUMBERS`、`LIMITATIONS.md`。
- 最终提交上跑两次 clean build（`SOURCE_DATE_EPOCH=1767229261`）逐字节一致；工件哈希见
  `release/v0.0.1/SHA256SUMS` 与 `release/v0.0.1/RELEASE-NOTES-v0.0.1.md`。

### 必须知道的边界（请先读）

- **未在实体机验证**：所有验证证据来自 QEMU (KVM/TCG) + OVMF/SeaBIOS。实体主板固件、
  真实显卡（VBE/16bpp 扫描输出）、真实网卡、真实 NVMe/USB 均未实测。
- **密钥全部是公开的测试密钥**：`tools/keys/` 的模块签名 ECDSA P-256 私钥与
  Secure Boot 的 PK/KEK/db 密钥都是公开测试材料，不提供任何安全强度；生产部署必须
  替换为不公开的私有密钥，且自研 EFI loader 自身还需要固件平台密钥签名。
- **性能边界**：`mstress bench` 的 `getpid` 单核约 350 cycles、多核 190–930 cycles
  （在 1000 cycles 门槛内，但多核方差大）；网络基线（L6）吞吐约 0.17 MiB/s、
  RTT p95 约 171 ms —— 轮询式协议栈，只适合功能验证，不是生产级网络栈。
- 其余已知限制（ext2 `rename()` 为 `ENOSYS`、pthread 无 `__thread` TLS 与异步取消、
  多架构仅占位等）见 `LIMITATIONS.md`。

### 兼容性 / 行为变化

无内核行为变化。文档与打包侧：版本号从此为 v0.0.1；`tools/keys/` 中的公开测试密钥
声明进入本说明；证据日志纳入仓库。

---

---

> 更早的版本（v4.1.5 – v4.15.1）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。
