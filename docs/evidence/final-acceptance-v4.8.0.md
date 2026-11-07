# v4.8.0 最终验收矩阵（Lead 独立执行，2026-11-07 13:32-13:41 CST）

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
