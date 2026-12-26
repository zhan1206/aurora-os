# v4.15.1 验收记录（2026-12-26，第三方）

> **基线**：`main` @ `dcf0550`，tag **v4.15.1**，工作区干净（0 未提交）。
> **方法**：本机重跑构建、自检计数、性能、门禁与代表性验收脚本；
> 只把亲手复现的结果算作证据。环境：WSL2 + QEMU 8.2 + KVM，16 vCPU。

---

## 0. 结论

**v4.15.1 通过本轮独立复跑。** 上一份 v4.10.0 验收报告的三个问题全部确认已修：

| 项 | v4.10.0 | v4.15.1 实测 |
|---|---|---|
| P0-1 单核 syscall 延迟 | 31,596,845 cycles（10 ms） | **347 cycles**（≤1000 标准） |
| P0-1 多核 syscall 延迟 | 188 / 189 cycles | **357 / 929（复测 350）/ 645**（smp 2/4/8） |
| `[PF]` 诊断噪音 | 正常 COW 每缺页打印 | **0 条**（`PF_RAW_DIAG` 默认 0，`mstress all 1000` 全程无 `[PF]`） |
| P2-6 `disk.img` 被 doc-check 改写 | — | `37095a9d…` 在 doc-check 与 verify_s5 前后**不变** |

---

## 1. 逐项复跑结果

| 项 | 结果 | 证据 |
|---|---|---|
| 构建 | ✅ | `make -j8 WERROR=1 && make uefi && make iso` 全 0；`WERROR=1` 无警告 |
| BIOS 自检 1C / 2C / 4C | ✅ **324 / 326 / 326** | 与声明一致，0 失败 |
| UEFI（自研 loader）1C / 4C | ✅ **325 / 327** | 与声明一致，0 失败 |
| ring3 `syscall_test`（root） | ✅ **52 passed / 0 failed** | FIFO 传输连续 5/5 次通过 |
| `getpid` 延迟 smp 1/2/4/8 | ✅ **347 / 357 / 929（复测 350）/ 645** cycles | 全部 ≤ 1,000 cycles 标准 |
| `mstress all 1000` @ smp4 | ✅ ALL OK | 0 `[PF]`、0 PANIC |
| `make doc-check` | ✅ **32 OK / 0 FAIL / 0 WARN / 0 PENDING** | — |
| `scripts/check_doc_links.py` | ✅ **63 条本地链接全部可达** | — |
| `scripts/audit_changelog.sh` | ✅ PASS | 1 current + 58 archived |
| `scripts/check_eol.sh` | ✅ OK | — |
| `make module-audit` | ✅ PASS（key 538801719，1 模块） | 附带一条告警，见 §2 |
| `verify_l8_pthread.sh kvm` | ✅ PASS 17 项 | 含 cond/rwlock/once/barrier/共享 fd/清理栈/pthread_kill/EDEADLK |
| `verify_s10_ushell.sh` | ✅ PASS | 11/11 命令往返 |
| `verify_m1_m5.sh kvm` | ✅ PASS | epoll/unix/futex/pipe 全项 |
| `verify_s5_ext2_root.sh kvm` | ✅ PASS | `disk.img` 前后哈希相同（P2-6） |
| `verify_m6_fat32.sh kvm` | ✅ PASS | 200 MiB + 断电 fsck + 重启读回 |
| `verify_m7_block.sh kvm` | ✅ PASS | virtio-blk + NVMe 写读回 + 重启持久 |
| `verify_s4_modules.sh kvm` | ✅ PASS | 签名模块加载 + LIVE；篡改/未签名拒绝 |
| `verify_s2_kgdb.sh kvm` | ✅ PASS | 断点/单步/continue/迟到 attach；无 kgdb 启动 324/324 |
| `verify_m10_ci.sh 10 kvm` | ✅ **10/10 全绿**（每次 324 项） | — |

---

## 2. 观察项（不阻塞，但发布前值得处理）

1. **`make module-audit` 告警**：`private key mode 0777 is too permissive for a release key`。
   该密钥文件在仓库内且权限 0777；若只是开发测试密钥应在说明里写明，发布密钥不应入库。
2. **CHANGELOG 与自述不符**：文件头写"只保留最新一版的详细记载"，实际保留了
   v4.12.0–v4.15.1 五段。已按用户先前口径（只留最新一版）把 v4.12.0–v4.15.0 移入
   `docs/release-notes/CHANGELOG-archive.md`（顺手修了归档里的自引用链接）。
3. **S10 验收脚本文案过期**（已修）：成功行硬编码 "45 commands (44 + ping6)"，实际 45→50；
   改为打印真实计数 `$KCMD`。
4. **smp4 延迟方差**：首测 929 cycles，复测 350，接近 1,000 门槛（其余配置 347–645）。
   建议关注多核下此指标的抖动，必要时把重键/记账路径再摊平一点。
5. **ring3 `syscall_test` 需 root 登录**：guest 登录会给 `47 passed / 5 failed`（全部是
   mkdir/rmdir/symlinkat 的 EACCES，DAC 生效的正常结果）。验收脚本与说明应写明用 root；
   本次复跑用 root 得到 52/52。
6. **确定性构建未完全复核**：我这次没有设置 `SOURCE_DATE_EPOCH=1767229261` 重做两次
   clean build 比对，因此 `kernel.elf`/`os.iso` 哈希与 v4.15.1 证据包不同（构建时间戳与
   GIT_HASH 不同所致，属预期）。`BOOTX64.EFI`（4f8eefc9…）与 `build/disk.img`（37095a9d…）
   哈希与证据一致。

---

## 3. 本轮未复跑（沿用 v4.15.1 证据包，未独立验证）

S1（GUI 鼠标截图）、S3（IPv6）、S6（squashfs）、S7（时区）、S9（/proc/efi）、
L2（USB 存储）、L5（Secure Boot）、L6（网络基线）、L7（断电注入）、M8（24/16bpp）、
M9（4G 运行时服务）。这些在上一轮的 v4.10.x/此前轮次已验过；v4.10.1→v4.15.1 的
改动没有在本轮被逐项复测。

---

## 4. 我改的文件（本次验收附带）

| 文件 | 改动 |
|---|---|
| `CHANGELOG.md` | 收敛为只保留 v4.15.1 一节（符合文件头声明与用户口径） |
| `docs/release-notes/CHANGELOG-archive.md` | 接收 v4.12.0–v4.15.0 四节；修自引用链接 |
| `scripts/verify_s10_ushell.sh` | 成功行改为打印实际命令数 `$KCMD`（原硬编码 45） |
| `docs/evidence/ACCEPTANCE-v4.15.1.md` | 本报告 |
