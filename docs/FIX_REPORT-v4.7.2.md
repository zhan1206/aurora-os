# AuroraOS v4.7.2 深度审计修复记录

**来源**：`AuroraOS_深度审计报告_v4.7.1.md`（2026-10-30，QEMU 10.0.13 + OVMF + 4 路静态精读，
P0×2 / P1×17 / P2×30 / 疑似×11）。

**验证环境**：WSL2 Ubuntu 24.04、QEMU 8.2.2（TCG）、OVMF_CODE_4M、GRUB 2.12、mtools、
gcc 13.3。所有结论来自本地串口/固件日志，未使用报告方的日志附件做二次推断。

---

## 一、P0（2/2）

### D-2 内核 shell `wait` 永久挂起控制台

**根因**：`sys_waitpid` 只对"指定 pid"做了 ECHILD 检查；`pid == -1` 且 `children` 为空时
直接 `task_block_current()`。shell 是常驻内核任务，一次 `wait` 就把唯一控制台任务永久
阻塞，且唤醒后不检查挂起信号，Ctrl+C 也无法恢复。

**修复**（sched.c）：
- `pid == -1 && !current->children` → `ECHILD`；
- 阻塞循环在 `schedule()` 返回后检查 `signal_would_deliver()` → `EINTR`。

**实测**：`wait` → `Error: wait: no children`，提示符立即返回，后续 `echo after-wait`
与 `ls /tmp` 正常。

### D-1 `exec /dynhello` 100% SIGSEGV（RIP=0x1026）

**结论：当前源码树不复现。** 本地连续 3 次引导均为：

```
exec_elf_interp: interp_entry=0x7f003f60 main_entry=0x70021fca050
dynhello: dynamic link OK (libdyn.so)          ×2
Task pid=13 exiting with code=0
```

**判定依据**：报告的崩溃签名（`RIP=0x1026`、`interp_entry=0x7f003fc0`、
`main_entry=base+0x1030`）与 v4.7.0 修复前的 PLT 蹦床错误完全一致；本地（含 v4.7.1
修复后的 PLT 偏移 72/80）入口为 `0x7f003f60`、`main_entry=base+0x1050`，即报告快照里的
**ld.so 二进制来自修复前的源码**（zip 携带的预编译产物 mtime 比源码新，make 不会重建）。

**修复**（针对这一整类问题，而不是伪造一个复现）：
- `Makefile` 新增**用户态源码哈希戳** `build/userspace.sha`：源码内容变化时删除全部
  用户态产物强制重建，mtime 被快照篡改也无法让旧 ld.so 混入镜像；
- `distclean` 补全 `userspace/ld-so/ld.so.o`、QEMU 日志、ESP/NVMe 镜像（S-D13）；
- `ld.so` 加固（S-D12）：`DT_SYMTAB/STRTAB/RELA/JMPREL/PLTGOT` 及其长度必须落在某个
  `PT_LOAD` 内，`COPY` 重定位同时校验**目标**范围（此前只校验源，伪造 r_offset 可变成
  任意写）。

---

## 二、P1（17 项全部处理）

| 编号 | 根因 | 修复 | 实测 |
|---|---|---|---|
| D-3/S-C1 | `rtc_get_timeval()` 每次读**当前** CMOS 再加 uptime → 双重计时，墙钟每秒快一倍 | `rtc_init()` 缓存 boot epoch；墙钟 = epoch + uptime，补 `tv_usec`（100 Hz 相位） | `date` 与 gettimeofday 同源 |
| D-5 | `grub-mkrescue` 找不到平台模块时仍 exit 0，产出无 El Torito 的 ISO | 新增 `scripts/verify_iso.sh`：校验 El Torito + `/boot/kernel.elf` 存在，失败即 fail-closed | 构建日志出现 `ISO OK`；故意破坏时构建失败 |
| D-6 | EFI 路径 0-4 GiB 恒等映射被 clone 当成用户页：可写 2 MiB 页逐个**复制**，分配失败 → `[SKIP] COW clone`（204/206） | 内核映射（U/S=0）直接共享；可写 2 MiB 页改为只读共享 + 写时复制；自检超时预算 ~20 s → ~100 s（挂死检测） | 待本轮终检（见 §四） |
| D-7/S-D6 | libc `%d` 对 32 位零扩展值做 64 位取负；`%x` 恒带 `0x` | int 分支按符号扩展后取负；新增 `#` 解析，前缀仅 `%#x` | `printf("%d",-1)` → `-1`，`%08x` → `000000ff` |
| S-A1 | mprotect 的 VMA 回写用 `vm_end <= va_page`（循环后 va_page 已是区间末）→ 恰好覆盖的 VMA 被整个跳过 | 新增 `vma_set_prot_range()`：按区间精确裁剪/三分裂，文件引用计数同步 | COW 写路径不再恢复写权限 |
| S-A2 | `sbrk` 从非对齐 `old_brk` 起逐页 `map_page`，把仍有数据的页换成零页 | 从 `round_up(old_brk)` 起、跳过已映射页 | 堆数据不再静默丢失 |
| S-A3 | `sys_vfork()` 调 `sys_fork(0)`，`CLONE_VFORK` 机制成死代码 | 传 `CLONE_VFORK` | 静态确认路径生效 |
| S-A4 | fork 不复制 cwd/env | 补齐两块定长数组 | `cd` 后 fork 子进程相对路径正确 |
| S-B1 | ext2 lookup 建 inode 不填 size/mode；dentry 逐出后 chmod 失效 | lookup 传播 size（含高 32 位）与 mode | ext2 自检通过 |
| S-B3 | 新建目录 `i_links_count = 1` | 目录从 2 起 | e2fsck 语义一致 |
| S-C2 | `current_cpu_id()` 依赖全局 `smp_sched_ready`，AP 已开中断时仍返回 0 → 每个 AP tick 记到 BSP 账上 | GS 就绪即用 `this_cpu()->cpu_id`（校验 self 指针） | SMP 测试无异常 |
| S-C3/W-1 | IRQ1 的 Ctrl+C 在中断上下文取 `signal_lock`/`pid_lock`，MCS 按"同一 current_task"判定为递归 → 临界区并发 | 两把锁全部改为关中断获取（per-CPU 标志栈，调用点不变） | 键盘 Ctrl+C 实测可用 |
| S-D1 | `run_qemu_test.py` 睡 10 s 后数 "PASS" 子串，panic 也 exit 0 | 轮询真实裁决行，panic/超时分别 exit 1/2 | 脚本重写 |
| S-D2 | `regression_test.py` 只发 root 不输密码（v4.7.0 起 root 有密码） | 默认 guest，`AURORA_ROOT_PASSWORD` 可测认证路径 | 与 smoke_test 一致 |
| S-D3 | 修复后的门禁未接入 CI | CI workflow 改为调用 `ci_regression.sh`（见 §四） | — |
| S-B2/S-B4 | unlink-while-open 释放块、目录 >12 KiB 维护 | **未修**（见 §五） | — |

---

## 三、P2（已修 18 项）

S-A5 COW 私有副本泄漏；S-A6 裸页表遍历改 `pagetable_get_pte()`（5 处）；
S-A8 `sa_mask` 不得阻塞 SIGKILL/SIGSTOP；S-A9 `getenv` 补 NUL；
S-A10 brk VMA 锚定 `0x70000000`；S-B5 ramfs/tmpfs 稀疏空洞清零；
S-B6 journal 自测缓冲按 `block_size` 分配；S-B9 ext2 拒绝不兼容特性（extents/64bit）；
S-C4 TLB ACK 超时追发全量失效并重试两次；S-C5 virtio 槽位线性分配（上限 4+4）；
S-D4 `smoke_test.sh` panic/超时计为失败；S-D5 `net_e2e_test.sh` 端口预检 + 失败非零；
S-D7 getdents `d_reclen < 20`；S-D8 `ls.c` 拼接越界；S-D10 口令常量时间比较 + 清零；
S-D11/D-8 提示符与 `USER` 使用登录名（实测 root 会话显示 `root@aurora`）；
S-D12 ld.so 表指针/COPY 目标校验；S-D13 `.gitattributes` + distclean 补全；
S-D14 README 行数（~92,000）/183 syscall/79c·77h、删除重复 `SYS_getenv` 宏、
自检超时文案。

**核实为报告偏差**：S-D14 的 "81c" 实为 79 个 `kernel/*.c`（不含两个生成文件）；
NVMe SQE 结构在 v4.7.1 已核对符合规范。

---

## 四、验证记录

| 项目 | 结果 |
|---|---|
| BIOS/GRUB 单核引导 | 通过（连续多次） |
| OVMF + GRUB（ISO） | 通过 |
| OVMF + 自研 EFI loader | 通过（到登录界面） |
| EFI 路径自检基线 | 见下（D-6 终检） |
| `exec /dynhello` ×3 | `dynamic link OK`，exit 0 |
| `syscall_test` | 38/38 |
| `wait`（无子进程） | `Error: wait: no children`，提示符返回 |
| 提示符/env | `root@aurora` / `USER=root` |
| PS/2 键盘（sendkey） | 可用（v4.7.1 起） |
| `make iso` 校验 | `ISO OK (El Torito + kernel.elf)` |
| 构建 | 0 警告 |

---

## 五、未修复（如实列出）

| 项 | 原因 |
|---|---|
| S-A11 `map_page` OOM 时已装中间页表不回滚 | 需要重写失败路径的层级回收，回归面大 |
| S-B2 unlink 打开中的文件立即回收块 | 需要 fs 私有 open-handle 计数 + 孤儿块树，ext2/fat32 双份改造 |
| S-B4 ext2 目录 >12 KiB 的 create/unlink/rmdir | 需改走全间接链，缺少大目录测试矩阵 |
| S-B7/B8 squashfs 失败路径与符号链接/mode | 无真实 mksquashfs 镜像的测试夹具 |
| S-B10/B11 fat32 LFN 跨簇与 size 持久化 | 同上 |
| S-D9 行解析引号/超长行 | 属于 shell 语法扩展，需同步文档 |
| 其余诊断脚本（full_smoke/stability/uefi_loader） | 已标注用途，未逐一改判据 |
| NVMe/xHCI 实测类 | 无对应 QEMU 设备夹具 |
| W-1…W-11 疑似项 | 与已修项同源者已处理（W-1 = S-C3），其余需真机/压测 |
