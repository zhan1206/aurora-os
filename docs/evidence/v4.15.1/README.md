# AuroraOS v4.15.1 final-tree runtime evidence (2026-12-25)

This directory closes P2-8 (the v4.15.0 audit found no runtime logs in the
shipped tree for the final repair commit).  All logs were produced on the
v4.15.1 code tree (commit `a6ac591`, tag `v4.15.1`; the later docs/script
commit changes only `scripts/doc_check.py`, `scripts/verify_s5_ext2_root.sh`,
this evidence bundle and release notes — kernel/ISO bytes are identical).

## Artifacts (pinned build, `SOURCE_DATE_EPOCH=1767229261`, two clean builds byte-identical)

| Artifact | SHA-256 |
|---|---|
| `build/kernel.elf` | `96ae2bafaec2a3e1064eda5af39a28e4945a20695f45700eeb6fd9b1df760354` |
| `build/aurora.sqfs` | `bec5a38c053ba889fc2fe086e3614d957e991ad8a919659a93dda549a8d7fad1` |
| `os.iso` | `6ac07e86dedf23f2469a8d5836ae261a871b997ea187f219591e70ee448d92a3` |
| `build/disk.img` | `37095a9d655eb37de189f7ba50092cae2a6a6b209fd049513b830f4ab9b61c56` |
| `build/BOOTX64.EFI` | `4f8eefc975152dc382d7efab6a6ab4c042616a1733d9f98f36ebccb80ee5dbeb` |
| `build/modules/signed/mod_hello.ko` | `6f08136df309770d893c981552b83cd00d4cf34e8b3f4543cf4864a056e690d6` |

`cmp` of the two clean builds' kernel.elf / aurora.sqfs / os.iso / disk.img /
BOOTX64.EFI / signed mod_hello.ko: identical (`BYTE_IDENTICAL`).

## P2-6 root cause found and fixed

`scripts/doc_check.py` attached `build/disk.img` writable to the `root=ext2`
test boot.  The ext2 root's timezone init writes `/etc/localtime` into the
mounted filesystem, so running `make doc-check` **mutated** the deterministic
disk image: after doc-check its sha256 was
`7f2fc23907b32c5ed12f09e2f7ea093b1343f44de89c5a08f71fc6ea30a26516` — exactly
the hash measured in the shipped v4.15.0 bundle by the independent review,
while a freshly built `build/disk.img` is
`37095a9d655eb37de189f7ba50092cae2a6a6b209fd049513b830f4ab9b61c56`.
`scripts/verify_s5_ext2_root.sh` had the same direct attach.

Fix: both boot a private copy (`build/doc_check/ext2_root_disk.img` and
`$WORK/disk-boot.img`).  Verified: before doc-check `build/disk.img` =
`37095a9d...`, after a full `AURORA_ACCEL=kvm make doc-check` still
`37095a9d...` (see `doc-check.log`).

## Boot / selftest logs in this directory

- `bios_smp1.log`: `All Tests Passed (324 executed, 324 recorded, 0 failed)`
- `bios_smp4.log`: `All Tests Passed (326 executed, 326 recorded, 0 failed)`
- `uefi_smp1.log`: `All Tests Passed (325 executed, 325 recorded, 0 failed)`
- `uefi_smp4.log`: `All Tests Passed (327 executed, 327 recorded, 0 failed)`
- `ext2_root.log`: `root=ext2` + `disk.img` boot, `/etc/hostname` readable
- `doc-check.log`: `Summary: 32 OK, 0 FAIL, 0 WARN, 0 PENDING` — `RESULT: PASS`
- `ring3-syscall_test.log`: `/syscall_test` in ring 3 — `SYSCALL-TEST: 52 passed, 0 failed`

## Functional verification run on the same code tree (KVM)

| Script | Result |
|---|---|
| `scripts/verify_l8_pthread.sh kvm` | PASS (create/join/TLS/mutex/cancel/cond/rwlock/once/barrier/fd-share + thread-exit isolation) |
| `scripts/verify_s10_ushell.sh` (AURORA_ACCEL=kvm) | PASS (11/11 required commands; ushell 32, kernel shell 45) |
| `scripts/verify_m6_fat32.sh` (AURORA_ACCEL=kvm) | PASS (200 MiB write + power-loss + fat32_check + reboot read) |
| `scripts/verify_l7_powerloss.sh 1` | PASS (ext2 & FAT32 power-cut + fsck + injected-damage repair) |
| `scripts/verify_s5_ext2_root.sh` (kvm) | PASS (root=ext2 mounts /, /etc/hostname readable) |
| `scripts/verify_s4_modules.sh` (kvm) | PASS (signed module load; tamper/unsigned fail-closed) |
| `scripts/verify_s3_ipv6.sh` (kvm) | PASS (ping6 ::1; BIOS 324 / UEFI 325) |
| `scripts/verify_s7_timezone.sh` (kvm) | PASS (TZif /etc/localtime; CST date) |
| `scripts/verify_s9_proc_efi.sh` (kvm) | PASS (guest sees redacted `table=0x0`; selftest validates real table) |
| `make module-audit` | `audit: PASS (key 538801719 active, 1 module(s) verified)` |
| 14 static gates | all rc=0 (`audit_changelog` / `check_eol` / `check_nested_comments` / `check_static_vs_header` / `check_header_includes` / `audit_self_developed` / `rfc6979_check` / `solinas_mirror_check` / `reduce_host_test` / `syntax_sweep` / `checkstyle` / `verify_workflow` / `check_doc_links` / `check_syscall_abi`) |

Notes:
- `verify_m6_fat32.sh` now logs in as root: with v4.15.0's fsuid DAC the
  FAT32 root directory is root-owned 0755 (FAT has no ownership bits), so the
  guest session can no longer create `/BIG.BIN` on it.
- `verify_s9_proc_efi.sh` expects the guest-visible `table=0x0` projection
  introduced for P3-6.
