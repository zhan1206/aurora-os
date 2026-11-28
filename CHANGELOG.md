# AuroraOS Changelog

> **本文件只保留最新一版的详细记载**（当前 v4.9.3）。全部历史版本在
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)，
> 按时间倒序、格式相同；`git log` 与 release tag 是第二份备份。
> 统一格式：`## 版本号 (日期) — 标题`，正文按「新增 / 修复 / 改进」分类列出关键项。
>
> **完整性说明（v4.6.0 起）**：仓库历史上有 18 个带 release 提交的版本没有补写条目，
> 本文件不再追认这些版本的细节（不编造历史）；自 v4.6.0 起，每个 release 提交必须
> 同时补一条本节条目，并由 `scripts/audit_changelog.sh` 在 CI 中校验
> `version.h` / 本节标题 / README 版本徽章三者一致。

---

## v4.9.3 (2026-11-22) — 外部审计确认缺陷修复批次（构建 / CI / 文档 / libc）

本轮按外部审计逐条修复**已确认**的缺陷，范围是构建系统、CI、文档口径与用户态 libc。
内核侧的同一轮修复（ext2 目录枚举与 truncate、ftruncate 边界、fork 巨页 COW、
sigreturn 寄存器恢复、IPv4 分片、xHCI/NVMe、KGDB 加固、模块依赖环检测）以 `kernel/`
下对应的 `FIXED (v4.9.3)` 注释与实机/自检证据为准，本节不重复其实现细节。

**构建 / CI**
- **squashfs-tools 全线补齐**：`make iso`/`make sqfs` 硬依赖 `mksquashfs`
  （`scripts/build_squashfs_image.sh` 在缺失时 `exit 1`），但依赖清单全都漏了它——
  `Dockerfile`、三个构建 workflow（`build.yml`/`daily-build.yml`/`release.yml`）、
  `build.sh` 的依赖检查、`README`/`CONTRIBUTING`/开发者与快速上手文档、WSL 安装脚本。
  干净环境按文档构建会直接失败，现在装包即带 `squashfs-tools`，
  `build.sh` 也会在开始时报出缺失的 `mksquashfs`。
- **mksquashfs 失败不再静默**：`scripts/build_squashfs_image.sh` 原先把 mksquashfs 的
  stdout/stderr 全部丢进 `/dev/null`，失败只留一句 "mksquashfs failed"。现在保留
  `-quiet` 的成功静默，但失败时回放真实诊断（日志落在构建目录）。
- **BUILD_DATE / GIT_HASH 真正注入**：`kernel/include/version.h` 声称这两个宏
  "由 Makefile 通过 -D 传入"并用 `#ifndef` 保护回退值，但 Makefile 从未传过：
  `BUILD_DATE` 静默变成 `__DATE__`（编译当天）、`GIT_HASH` 恒为 `"unknown"`，
  "逐字节可复现构建"的声明因此不成立。现在 Makefile 计算并注入
  `-DBUILD_DATE`/`-DGIT_HASH`：设置 `SOURCE_DATE_EPOCH` 时用它（`date -u -d @epoch`），
  否则取当前 UTC 日期，git 不可用回退 `unknown`；格式与 `__DATE__` 一致
  （`Mmm dd yyyy`，日号空格填充）。`SOURCE_DATE_EPOCH` 同时固定 `-DBUILD_TIME`
  （否则 `kernel/panic.c` 把 `__TIME__` 编进 `.rodata`，镜像仍逐字节不可复现）。
  三个值并入 `CFLAGS_SIG`：值变化触发全量重编，值不变时 stamp 与 mtime 不动，
  不破坏增量构建。
- **ld.so 编译选项三处统一**：根 `Makefile`、`userspace/Makefile`、
  `userspace/ld-so/Makefile` 原本各存一份且已漂移（根那份缺
  `-mno-mmx -mno-80387 -Wall -Wextra`），同一个 `ld-so.c` 会因构建入口不同产出
  不同镜像。现在三处是同一组 canonical flags，include 路径留在各自规则行。
- **`distclean` 文件名更正**：删除的 `userspace/ld-so/ld.so.o` 改为实际产物
  `ld-so.o`（`userspace/Makefile` 与 `scripts/clean_generated.sh` 一直是正确的）。
- **`userspace/edit` 列入 `.gitignore`**：它是构建产物（ELF），却曾被 git 跟踪并与
  `edit.c` 漂移；现在按其它用户态二进制的同一规则忽略，不再作为源码提交。
- **`.gitignore` 收紧**：全局 `*.txt` 会隐藏任何真实的 .txt 源/文档文件，规则收窄为
  `/.ci/*.txt` 与 `/.review/*.txt`（仓库当前没有任何被跟踪的 .txt 文件，因此没有
  文件被新规则隐藏）；补上 `/.wt/` 与 `/.screenshots/` 两个 scratch 目录
  （前者此前只靠 `.git/info/exclude`，克隆后不可见）。

**用户态 libc（`userspace/libc.c`）**
- **`sprintf` 的 `%s` 支持宽度/精度**：原先完全不解析 `.`，`%.5s` 会原样打印
  `%.`；现在 `%s` 支持精度（最大字符数）、宽度与 `-` 左对齐，`%c` 也支持宽度。
  500 字节上限保留并写明：返回值仍是"完整所需长度"，`ret > 500` 即表示输出被
  截断，NUL 终止位置正确。
- **stdio 去掉假缓冲**：`fopen` 为每个流 `malloc(4096)`，但 `fread`/`fwrite` 从未
  使用它（实际每次调用直连 `read`/`write`）。本轮选择"删掉死缓冲并如实记录"
  而不是引入未经充分验证的缓冲层：流现在**无缓冲**，`fgetc`/`fputc` 每次一字节、
  一次系统调用，注释与文档一致。
- **`getenv`/`setenv` 改为 POSIX 语义**：原 `getenv` 返回单个静态缓冲，第二次调用
  会覆盖第一次的指针；现在用小型静态环境表缓存查询结果，指针在后续 `getenv`
  之间保持有效。`setenv(name, value, 0)` 真正遵守 overwrite（变量已存在则不改写）；
  非法名字（空名或含 `=`）与超长名字/值返回 -1 并置 `errno`。

**文档口径（代码为准）**
- `README.md` / `LIMITATIONS.md`：内核 shell 命令数由 "45 个条目 / 唯一 43 个" 更正为
  **50 个条目 / 48 个唯一命令**（`kernel/shell.c` 的 `cmd_table` 实测），与
  `DOC-NUMBERS` 的 `kernel_shell_cmds=50` 一致。
- `docs/archive/completion_status.md` #24：L1 已落地 KASLR（PIE 内核 + `kernel/entry.S` 自搬移
  stub + `.rela.dyn` + slide 记录与应用），该行由"部分 / KASLR 未实现"更正为"完成"
  并交叉引用 `LIMITATIONS.md` 的 L1 行。
- `kernel/aslr.c` 文件头（v4.6.0 残留）不再声称"非 PIE、无重定位、`kaslr_init()` 不
  产生 slide"，改为描述同一文件下方真实存在的 KASLR 记录/上报/自检路径。
- `docs/api.md` 撤回"183 个编号全部实现（零 ENOSYS 缺口）"：183 个 Linux ABI 编号
  都有 dispatch 分支，但树里仍有 **6 处** ENOSYS 返回——2 处无条件 stub
  （`SYS_MODIFY_LDT`、ext2 的 `ext2_ops_rename()`）与 4 处未知/不支持操作的错误返回
  （futex 未知 cmd、`handle_syscall()` 的 default 分支、越界 syscall 号、GUI 未知 op）。
- `LIMITATIONS.md` M4：`CLONE_VM` 已实现、SysV shm 不再创建者专属（以
  `kernel/syscall.c` 的 `sys_fork()` 与 `kernel/sysv_ipc.c` 的 `sys_shmat()` 为准）；
  AF_UNIX 行数由 "~800 行" 更正为 **1226 行**（`wc -l kernel/net/unix.c`）。

**内核侧同轮修复（同一份外部审计的其余确认缺陷）**

本节开头说明这些修复以 `kernel/` 下的 `FIXED (v4.9.3)` 注释为准；下面只列对外可见的
行为变化与验证方式：

- ext2：`dir_ops.read` 接入 `ext2_readdir()`（此前 `ls`/getdents 在 ext2 根上完全不可用，
  内核 shell 退回 dentry 缓存）；目录项查找/删除/非空判断不再止步于 12 个直接块
  （改走 `ext2_bmap()` 走通间接块，目录项写回用真实物理块号）；新增 `truncate` op
  （`O_TRUNC` 不再静默无效）；超级块 `s_free_*_count` 随分配/释放更新。
- getdents64：转换缓冲按 `count/2` 收敛，且不再把目录偏移回退到"已转换记录的紧凑长度"
  （目录存在空洞时该值不是合法的恢复位置，会在下一条记录中间恢复并报 EIO）。
- 内存：fork 对 PML4[1..255] 可写 2 MiB 大页的返回值语义修正（1 = 已共享只读，需要降父权，
  不是失败），并补上父侧 RW 清除与一次性跨 CPU flush；`map_huge_page_2mb()` 的
  512 次逐页 shootdown 改为一次全刷；`clone_leaf_cow()` 的跨 CPU 失效合并为一次
  `smp_tlb_shootdown_all()`（CLONE_VM 线程落地后"单任务独占地址空间"的前提不再成立）。
- 信号/kernel ABI：`struct trapframe` 增加 `rbx`/`rbp`（`arch/x86_64/syscall.S` 与
  `exception_handlers.S` 同步），sigreturn 因此能真正恢复被 handler 改写的
  callee-saved 寄存器；新增自检 `sigreturn: rbx/rbp restored from the sigframe`。
- KGDB：ring-3 `int3`/`#DB` 不再进入内核命令环（改投 SIGTRAP，用户态单步不再自旋），
  `#DB` 停止帧的 `$rsp` 修正为 CPU 压栈后的真实值。
- 模块：依赖自动加载增加深度上限（循环依赖不再爆栈）；签名校验改为默认开启，
  只有显式 `MODULE_SIGN_SKIP` 才关闭并告警。
- 网络/驱动：IPv4 发送分片 flags/offset 修正；RX 缓冲按最大帧线性放大且超长帧显式丢弃
  （不再截断后返回成功）；TCP `snd_una` 只接受在飞行窗口内的 ACK；`shutdown(2)` 实现
  TCP/AF_UNIX 半关闭；AF_UNIX `close()` 改为引用计数（dup/fork 后不再一关就拆链）；
  NVMe CAP.TO 取 bits 31:24、CREATE IOCQ/IOSQ cdw11 按规范；xHCI 速度表统一为单一映射、
  interrupt-IN/bulk 改用 DMA bounce buffer；virtio-blk 先探测 modern 能力再回退 legacy。
- UEFI：KASLR 两次加载都失败时 fail-closed（不再对未分配内存应用 `.rela.dyn` 并跳转）；
  Runtime 表头 CRC32 参与校验（非零且不匹配即拒绝 handoff）。
- 文件系统/安全杂项：ramfs 增加 `capacity` 记账（`ftruncate` 放大后不再越界读内核堆）；
  `O_EXCL` 真正实现（此前宏都不存在）；tmpfs 部分写不再丢 size；seccomp `JA` 用 64 位
  加法（32 位回绕可构成后向跳转）。

**验证**（可复跑，证据见对应日志）

- `make doc-check`：PASS（四条启动配置的自检数 307/309/308/310 与 `DOC-NUMBERS` 一致）。
- `scripts/check_nested_comments.sh` / `check_header_includes.sh` / `check_eol.sh` /
  `audit_changelog.sh`：全部 PASS。
- 新增 `scripts/verify_ext2_bigdir.sh`（配 `scripts/serial_cmdfile.py`，纯 stdlib 串口驱动）：
  用 >12 KiB 目录的 ext2 镜像启动 guest，断言间接块内条目的读取/删除、非空目录的
  `rmdir` 拒绝、以及用户态 `ls`（真实 getdents64）列出全部 400 项。本机 KVM 下 PASS。

---

> 更早的版本（v4.1.5 – v4.9.2，共 45 个发布段落）见
> [`docs/release-notes/CHANGELOG-archive.md`](docs/release-notes/CHANGELOG-archive.md)。

