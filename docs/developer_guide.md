# AuroraOS 开发者速查手册（v4.5.1）

面向新开发者的最短路径指南：环境、构建、验证、模块签名、调试手段，
以及代码审查/功能验证清单。所有命令均已在 WSL Ubuntu 24.04 +
QEMU 上实测。

---

## 1. 环境（WSL / Ubuntu）

```bash
sudo apt install -y build-essential xorriso grub-pc-bin mtools \
    qemu-system-x86 python3 x86-64-linux-gnu-gcc
```

- 内核用 `x86_64-elf-gcc`（无则回退系统 gcc；WSL 下常用软链
  `/usr/local/bin/x86_64-elf-gcc -> gcc`）。
- 用户态程序与 ld.so 用 `x86_64-linux-gnu-gcc`。

## 2. 一次完整验证（最常用）

```bash
bash scripts/build_all.sh     # 用户态(6程序)+嵌入+内核+ISO
bash scripts/ushell_test.sh   # QEMU 交互回归（~4 分钟）
bash scripts/syntax_sweep.sh  # 全树 75 个内核 .c 文件 -fsyntax-only
                              # 严格扫描（只读，可与构建并行）
```

判定标准：

- 日志 `=== 故障检查 ===` 行必须为 `0`；
- 标记区应出现：`AuroraOS Userspace Shell v3.0`、
  `dynhello: dynamic link OK (libdyn.so)`、
  `SYSCALL-TEST: all passed`。

> **重要**：`os.iso` 只在 `make iso` 时刷新。只跑 `make` 不会更新
> 引导镜像，QEMU 会静默跑旧内核（v4.5.1 已修复 build_all.sh）。
> 同理，`make` 默认目标已被 `.DEFAULT_GOAL := all` 钉死，避免
> `-include` 的 .d 文件抢先成为默认目标。

## 3. 构建目标速查

| 命令 | 作用 |
|------|------|
| `make` / `make iso` | 内核 / 内核+混合 ISO |
| `make debug` | `-g -O0 -DDEBUG` |
| `make embed` | 重建用户态 6 程序并嵌入 ramfs |
| `make gen-key` | 生成模块签名 ECDSA 密钥对（一次性） |
| `make sign-module` | 签名 `build/modules/mod_sample.ko` |
| `make modules` | 构建内核模块 |
| `make clean` | 清 build/ 与 ISO（**不动 keys/**） |
| `SOURCE_DATE_EPOCH=0 make iso` | 可复现构建 |
| `make ARCH=riscv64` 等 | 部分移植：逐文件诚实报告失败（P3-24） |

## 4. 模块签名（开发者必读）

内核以编译期 ECDSA P-256 公钥验证模块（`MODULE_SIGN_CHECK` 恒定开启）。

```bash
make gen-key                  # keys/modkey.priv.hex + .pub.hex + build/pubkey.h
make clean && make iso        # 让新公钥进入内核
make sign-module              # mod_sample.ko -> mod_sample.ko.signed
```

- 公钥注入方式：构建检测到 `build/pubkey.h` 后自动
  `-include`（即 `MODULE_PUBKEY_QX0..QY3` 宏）。
- 未配置密钥时**失败关闭**：所有模块拒载（boot 日志有
  "using PLACEHOLDER dev key" 告警），绝不静默放行。
- 内核内签名栈全自研：有限域/点运算/SHA-256/ECDSA；
  `tools/module_sign.py` 为离线工具（gen-key/sign/verify/
  emit-header/self-test）。

## 5. 内核命令行

```
auroraos console=tty0 root=/dev/ram0 quiet [loglevel=0..3]
```

- `loglevel=`（v4.5.1 新增）：0=ERR 1=WARN 2=INFO(默认) 3=DEBUG。
- 排查调度/红黑树问题时用 `loglevel=3`；日常回归保持默认 INFO，
  否则每 tick 的 DEBUG 追踪（~160KB/s）会淹掉 115200 波特串口，
  造成输出滞后数分钟的假象。

## 6. 调试手段

| 手段 | 命令/位置 |
|------|-----------|
| QEMU 日志 | `build/qemu_shell_test.log`（ushell_test.sh 输出） |
| 中断/异常全追踪 | QEMU 追加 `-d int -D build/int.log`（放 build/，勿放 /tmp） |
| 内核日志环形缓冲 | 内核 shell：`cat /proc/kmsg` |
| 符号表 | kgdb `info registers` / 日志中地址用 `objdump -d build/kernel.elf` |
| 用户态入口 | `/shell` 0x402280、`/hello` 0x401350（栈地址随 ASLR 变化） |
| 用户程序崩溃 | 看 PF 日志的 CR2/错误码：0x15=用户写、0x4=用户读；再查该任务的 CR3 映射 |

## 7. 代码审查清单（提交前）

**正确性**

- [ ] 新 syscall：`kernel/syscall.h` 编号、`syscall.c` 分发、libc 包装
      三者一致；参数用 `user_addr_range_ok` + `safe_copy_*` 校验；
      返回 -1 + `t_errno`（用户态经 syscall_trap 转 -errno）。
- [ ] fd 路径：0/1/2 直通控制台；其余经 `fd_validate(cap)` 能力校验。
- [ ] 页表：新映射页对（U/S、RW、NX、A/D 位）设置正确；共享中间
      页表项含 `PTE_USER`。
- [ ] 中断上下文：handler 内不用会睡眠的函数；RSP0 指向专用
      `int_stack`（勿用 boot stack）。
- [ ] 任务栈：用户任务内核栈 16KB；`create_task` 用户帧为 9 槽。

**自研规范**

- [ ] 无外部代码复制；灵感用 `Inspired by`、规范引用注明标准名；
      详见 `docs/self_development_audit.md` §4。
- [ ] 无占位符：不允许 `TODO stub`、`return 0; /* fake */`、
      硬编码假数据。新增失败关闭路径必须显式 `log_printf(WARN)`。
- [ ] 新日志选对级别：per-tick 路径只能用 DEBUG。

**构建卫生**

- [ ] `make iso`（或 build_all.sh）在本机通过；`make -n` 无
      “up to date”空转。
- [ ] 无新增编译告警（`-Wall -Wextra -Werror=comment
      -Werror=enum-conversion -Werror=sign-compare -Werror=type-limits`）。
- [ ] 改动用户态 → 跑 `make embed`（否则 ramfs 内嵌二进制不刷新）。

## 8. 功能验证清单（发布前）

| 验证项 | 命令/标记 |
|--------|-----------|
| 内核自检 | 启动日志 `======== All Tests Passed ========` |
| journal 故障注入/崩溃恢复 | selftest 输出 `journal: fault injection test PASSED`、`journal: crash recovery test PASSED`（v4.5.1 接入） |
| fsck 故障注入 | selftest 输出 `[PASS] fsck fault: superblock corruption detected and recovered`、`inode corruption detected` |
| 用户态 shell | ushell_test.sh 标记 `AuroraOS Userspace Shell v3.0` |
| 动态链接 | ushell_test.sh 标记 `dynhello: dynamic link OK (libdyn.so)` + `linked against libdyn.so v1.0` |
| 系统调用面 | ushell_test.sh 标记 `SYSCALL-TEST: all passed`（39 断言） |
| 模块签名 | 主机 `python3 tools/module_sign.py self-test` → `SELFTEST OK` |
| 零崩溃 | ushell_test.sh `=== 故障检查 === 0` |

## 9. 目录导航

| 路径 | 内容 |
|------|------|
| `kernel/` | 内核源码（75 个 .c + 头文件） |
| `arch/x86_64/` | 汇编：入口/IDT/上下文切换/用户态进入/系统调用 |
| `userspace/` | hello、shell(v3.0)、syscall_test、libc、dynhello、libdyn |
| `userspace/ld-so/` | 自研动态链接器（~930 行，PLT 懒绑定） |
| `tools/module_sign.py` | ECDSA P-256 签名工具（纯标准库） |
| `scripts/` | build_all / ushell_test / 稳定性与冒烟脚本 |
| `docs/` | api / architecture / modules / configuration / self_development_audit |
| `build/` | 构建产物（.o/.d/.err 诊断文件）；`keys/` 放签名密钥 |
