# AuroraOS 开发者速查手册（v4.6.0）

面向新开发者的最短路径指南：环境、构建、验证、模块签名、调试手段，
以及代码审查/功能验证清单。命令均以仓库当前的 `Makefile`/脚本为准
（v4.6.0 删除了本文档中一整套不存在的 make 目标：`gen-key`、`sign-module`、
`checksum`、`version`、`help`、`ARCH=riscv64`）。

---

## 1. 环境（WSL / Ubuntu）

```bash
# squashfs-tools 提供 mksquashfs：make iso / make sqfs 打包 S6 演示镜像时必需。
sudo apt install -y build-essential xorriso grub-pc-bin grub-efi-amd64-bin mtools \
    squashfs-tools \
    qemu-system-x86 qemu-utils python3 gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu
```

- 内核用 `x86_64-elf-gcc`（无则回退系统 gcc；WSL 下常用软链
  `/usr/local/bin/x86_64-elf-gcc -> gcc`）。
- 用户态程序与 ld.so 用 `x86_64-linux-gnu-gcc`（无则回退 gcc）。
- ISO 生成依赖 `grub-mkrescue` + `xorriso` + `mtools`；嵌入生成依赖 `python3`。

## 2. 一次完整验证（最常用）

```bash
bash scripts/build_all.sh     # 用户态(6程序)+嵌入+内核+ISO
bash scripts/ushell_test.sh   # QEMU 交互回归（~4 分钟）
bash scripts/syntax_sweep.sh  # 全树内核 .c 文件 -fsyntax-only 严格扫描（只读）
python3 scripts/smoke_test.py        # 真实断言的启动 + shell 冒烟测试
python3 scripts/regression_test.py   # 引导日志 + 交互命令回归（输出 test_report.json）
```

判定标准：

- 日志 `=== 故障检查 ===` 行必须为 `0`；
- 标记区应出现：`AuroraOS Userspace Shell v3.0`、
  `dynhello: dynamic link OK (libdyn.so)`、`SYSCALL-TEST: all passed`。
- `smoke_test.py`/`regression_test.py` 失败即非零退出；它们会登录 root 并
  校验命令**响应**，服务端回显不再能满足断言。

> **重要**：`os.iso` 只在 `make iso` 时刷新。只跑 `make` 不会更新
> 引导镜像，QEMU 会静默跑旧内核。`make` 默认目标已被
> `.DEFAULT_GOAL := all` 钉死，避免 `-include` 的 .d 文件抢先成为默认目标。
> debug 内核在 `build/debug/kernel.elf`；要 debug ISO 用
> `make BUILD_TYPE=debug iso`。

## 3. 真实构建目标速查

| 命令 | 作用 |
|------|------|
| `make` | release 内核（`build/kernel.elf`） |
| `make debug` | `-g -O0 -DDEBUG` 内核（`build/debug/kernel.elf`） |
| `make BUILD_TYPE=debug iso` | 用 debug 内核生成 ISO |
| `make iso` / `make run` | 内核+混合 ISO / 构建并在 QEMU 运行 |
| `make modules` | 构建示例模块 `build/modules/mod_hello.ko` |
| `make userspace` / `make embed` | 构建用户态 6 程序 / 生成嵌入源码并进 ramfs |
| `make uefi` | 构建自研 EFI loader（OVMF + FAT ESP 实测启动；v4.11.0 起签名链 fail-closed 与校验/加载 TOCTOU 加固） |
| `make clean` | 清 `build/`、`build/debug/`、`os.iso`、`iso/`、用户态二进制、`kernel/embedded_files.c` |
| `make distclean` | clean + 删除 `iso/` 等全部生成物 |
| `SOURCE_DATE_EPOCH=0 make` | 固定 BUILD_DATE/BUILD_TIME 的可复现构建（Makefile 注入 `-D`；不设置时 BUILD_DATE 是当前 UTC 日期，跨日会变） |

> 不存在 `make help` / `make checksum` / `make test` / `make ARCH=...`。
> 校验和用 `sha256sum os.iso`；自检用 `scripts/*.sh` 或 `python3 scripts/smoke_test.py`。

## 4. 模块签名（开发者必读）

内核以编译期 ECDSA P-256 公钥验证模块（`MODULE_SIGN_CHECK` 默认开启）。

```bash
# 1. 生成密钥对（私钥不得提交）
python3 tools/module_sign.py gen-key keys/modkey.priv.hex keys/modkey.pub.hex

# 2. 生成 build/pubkey.h（MODULE_PUBKEY_QX0..QY3）
python3 tools/module_sign.py emit-header keys/modkey.pub.hex --output build/pubkey.h

# 3. 让新公钥进入内核：把生成的公钥头替换 tools/keys/module_pubkey.h
#    （make module-rotate 会自动完成换钥 + 重签 + 重生成），然后：
make clean && make iso

# 4. 构建并签名模块
make modules
python3 tools/module_sign.py sign build/modules/mod_hello.ko \
    --key keys/modkey.priv.hex --output build/modules/mod_hello.ko.signed

# 5. 离线验签 / 工具自检
python3 tools/module_sign.py verify build/modules/mod_hello.ko.signed --key keys/modkey.pub.hex
python3 tools/module_sign.py self-test
```

- 仓库当前默认内嵌的是**发布测试密钥**（`tools/keys/module_pubkey.h`，私钥
  `tools/keys/module_signing_key.hex` 随仓库公开）。它让干净 checkout 无需额外
  配置就能跑通签名/验签全链，但**没有安全性**：任何拿到仓库的人都能签出被接受
  的模块。`make check-module-key` 校验公钥头与密钥文件一致；默认构建用它给
  `/mod_hello.ko` 签名并嵌入镜像。
- 未签名或篡改的模块**失败关闭**（`mod load` 拒绝）；换钥用 `make module-rotate`
  或上面的 `gen-key`/`emit-header` 手工流程，新私钥不得提交。
- 内核内签名栈全自研：有限域/点运算/SHA-256/ECDSA；
  `tools/module_sign.py` 为离线工具（gen-key/sign/verify/emit-header/self-test）。

## 5. 内核命令行

```
auroraos console=tty0 root=/dev/ram0 quiet [loglevel=0..3]
```

- `loglevel=`：0=ERR 1=WARN 2=INFO(默认) 3=DEBUG。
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
| 用户态入口 | 用 `objdump -d userspace/shell` 查 `_start`（栈地址随 ASLR 变化） |
| 用户程序崩溃 | 看 PF 日志的 CR2/错误码：0x15=用户写、0x4=用户读；再查该任务的 CR3 映射 |

## 7. 代码审查清单（提交前）

**正确性**

- [ ] 新 syscall：`kernel/include/syscall_numbers.h` 编号、`syscall.c` 分发、
      libc 包装三者一致；参数用用户指针校验 + `safe_copy_*`；
      返回 -1 + `t_errno`（用户态经 syscall_trap 转 -errno）。
- [ ] fd 路径：0/1/2 直通控制台；其余按六类标签（FILE/CAP/CONSOLE/UNIX/UDP/TCP）
      分发，禁止把标签当指针解引用。
- [ ] 页表：新映射页对（U/S、RW、NX、A/D 位）设置正确；共享中间
      页表项含 `PTE_USER`。
- [ ] 中断上下文：handler 内不用会睡眠的函数；RSP0 指向专用
      `int_stack`（勿用 boot stack）。
- [ ] 任务栈：用户任务内核栈 32KB；`create_task` 用户帧为 9 槽。

**自研规范**

- [ ] 无外部代码复制；灵感用 `Inspired by`、规范引用注明标准名；
      详见 `docs/archive/self_development_audit.md`（2026-07 历史快照，新增文件需另行审计）。
- [ ] 无占位符：不允许 `TODO stub`、`return 0; /* fake */`、
      硬编码假数据。新增失败关闭路径必须显式 `log_printf(WARN)`。
- [ ] 新日志选对级别：per-tick 路径只能用 DEBUG。

**构建卫生**

- [ ] `make iso`（或 build_all.sh）在本机通过；`make -n` 无
      “up to date”空转。
- [ ] 无新增编译告警（CI 用 `make WERROR=1` 零告警门禁）。
- [ ] 改动用户态 → 跑 `make embed`（否则 ramfs 内嵌二进制不刷新）。

## 8. 功能验证清单（发布前）

| 验证项 | 命令/标记 |
|--------|-----------|
| 内核自检 | 启动日志 `======== All Tests Passed (N executed, M recorded, 0 failed) ========` |
| journal 故障注入/崩溃恢复 | selftest 输出 `journal: fault injection test PASSED`、`journal: crash recovery test PASSED` |
| fsck 故障注入 | selftest 输出 `[PASS] fsck fault: superblock corruption detected and recovered`、`inode corruption detected` |
| 用户态 shell | ushell_test.sh 标记 `AuroraOS Userspace Shell v3.0` |
| 动态链接 | ushell_test.sh 标记 `dynhello: dynamic link OK (libdyn.so)` + `linked against libdyn.so v1.0` |
| 系统调用面 | ushell_test.sh 标记 `SYSCALL-TEST: all passed`（46 项断言，v4.11.0 起含 P0 回归） |
| 模块签名 | 主机 `python3 tools/module_sign.py self-test` → `SELFTEST OK` |
| 零崩溃 | ushell_test.sh `=== 故障检查 === 0` |

## 9. 目录导航

| 路径 | 内容 |
|------|------|
| `kernel/` | 内核源码（81 个 .c + 77 个 .h + 2 个 .S） |
| `arch/x86_64/` | 汇编：入口/IDT/上下文切换/用户态进入/系统调用 |
| `userspace/` | hello、shell(v3.0)、syscall_test、libc、dynhello、libdyn |
| `userspace/ld-so/` | 自研动态链接器（~930 行，PLT 懒绑定） |
| `modules/` | 示例模块 `mod_hello.c` + 构建模板 |
| `tools/module_sign.py` | ECDSA P-256 签名工具（纯标准库） |
| `scripts/` | build_all / ushell_test / smoke_test / regression_test / clean_generated |
| `docs/` | api / architecture / modules / configuration / self_development_audit |
| `build/` | 构建产物（.o/.d/.err 诊断文件）；debug 在 `build/debug/` |
