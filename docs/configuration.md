# AuroraOS 配置手册（v4.6.0）

本文档汇总 AuroraOS 的**构建期配置**与**运行期配置**。所有列出的目标/选项都以
仓库当前 `Makefile` 与代码为准；不存在的目标不再写入文档（v4.6.0 修正了
`gen-key`/`sign-module`/`checksum`/`version`/`test`/`help`/`ARCH=riscv64`
等一整套并不存在的 make 目标）。

---

## 1. 构建期配置

### 1.1 工具链选择

构建系统按以下顺序自动探测工具（`Makefile` 顶部）：

| 角色 | 优先 | 回退 |
|------|------|------|
| C 编译器 | `x86_64-elf-gcc` | 系统 `gcc`（需 x86_64 主机） |
| 链接器 | `x86_64-elf-ld` | 系统 `ld` |
| objcopy | `x86_64-elf-objcopy` | 系统 `objcopy` |
| 用户态 C 编译器 | `x86_64-linux-gnu-gcc` | 系统 `gcc` |

用户态代码强制 `-mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only -mno-red-zone`
（内核 ELF 装载器/用户态入口契约）。ISO 生成还需要 `grub-mkrescue`、`xorriso`、
`grub-pc-bin`（BIOS 引导）、`grub-efi-amd64-bin`（UEFI 引导）、`mtools`，嵌入生成需要
`python3`。

### 1.2 架构

**只有 x86_64 受支持。** `arch/aarch64`、`arch/riscv64`、`arch/loongarch64` 是
占位骨架（少量启动/上下文/页表头文件），没有可构建、可运行的移植；
**不存在** `make ARCH=riscv64` 这类受支持的构建入口。

### 1.3 构建类型

```bash
make                        # release: -O2（产物 build/kernel.elf）
make debug                  # debug:   -g -O0 -DDEBUG（产物 build/debug/kernel.elf）
make BUILD_TYPE=debug iso   # 用 debug 内核生成 ISO
```

release 与 debug 使用**独立的中间目录**（`build/` 与 `build/debug/`），因此先
`make` 再 `make debug` 会真正重新编译，不会把 release 目标文件当成 debug 内核。
注意 `make debug` 只构建内核；要得到 debug ISO 必须显式 `make BUILD_TYPE=debug iso`
（只跑 `make iso` 用的是 release 内核）。

### 1.4 可复现构建

```bash
SOURCE_DATE_EPOCH=0 make
```

**现状（v4.6.0 核实）**：根 Makefile 未把 `SOURCE_DATE_EPOCH` 转换为
`-DBUILD_DATE/-DBUILD_TIME`；内核版本串里嵌入的是编译器 `__DATE__`（只到日期，
没有时间），所以**同一 UTC 日期内的两次构建产物字节一致，跨日期则不同**。
CI 的“可复现构建”检查验证的正是同日两次构建的 `cmp` 相等。
完整的 `SOURCE_DATE_EPOCH` 注入需要在 Makefile 的 CFLAGS 中加入
`-DBUILD_DATE=... -DBUILD_TIME=...`（`version.h` 已预留 `#ifndef` 保护，等构建系统接线）。

### 1.5 模块签名密钥

内核以**编译期 ECDSA P-256 公钥**验证模块签名（`-DMODULE_SIGN_CHECK` 默认开启）。
默认公钥是**未开通的开发值**（`0xDEADBEEF...`），此时 `mod load` 一律失败关闭
（fail-closed），绝不会静默放行未签名模块。

真实的密钥流程使用离线工具 `tools/module_sign.py`（纯标准库，无第三方依赖）：

```bash
# 1. 生成密钥对（私钥不要提交到仓库！）
python3 tools/module_sign.py gen-key keys/modkey.priv.hex keys/modkey.pub.hex

# 2. 从公钥生成 build/pubkey.h（MODULE_PUBKEY_QX0..QY3 宏）
python3 tools/module_sign.py emit-header keys/modkey.pub.hex --output build/pubkey.h

# 3. 让内核信任新公钥：把宏加入构建（见下方“现状”）
make clean && make iso

# 4. 签名模块（示例：make modules 产出的 mod_hello.ko）
python3 tools/module_sign.py sign build/modules/mod_hello.ko \
    --key keys/modkey.priv.hex --output build/modules/mod_hello.ko.signed

# 5. 可选：离线验签 + 工具自检
python3 tools/module_sign.py verify build/modules/mod_hello.ko.signed --key keys/modkey.pub.hex
python3 tools/module_sign.py self-test
```

**现状（v4.6.0 核实）**：根 Makefile **没有**自动 `-include build/pubkey.h`，因此第 3 步
目前需要手工把 `-DMODULE_PUBKEY_QX0=...` 等宏追加进 CFLAGS（或改 Makefile 接入，
属后续构建系统改动）。未注入时内核保持开发公钥 + fail-closed，这是有意的安全默认。

### 1.6 内核模块构建

```bash
make modules        # -> build/modules/mod_hello.ko（未签名）
```

示例模块源码是 `modules/mod_hello.c`，构建模板 `modules/Makefile.template`。
仓库里**没有** `mod_sample.ko` 目标；`userspace/mod_sample.c` 是历史遗留文件，
不参与任何构建（见 FIX 报告的建议清理项）。

### 1.7 用户态程序嵌入

`make userspace`（构建）与 `make embed`（生成 `kernel/embedded_files.c`，默认目标会
自动完成这两步）覆盖 6 个用户态文件：

| 路径 | 来源 | 说明 |
|------|------|------|
| `/hello` | userspace/hello.c | 静态 ELF，最小问候程序 |
| `/shell` | userspace/shell.c | 用户态 shell（v3.0） |
| `/syscall_test` | userspace/syscall_test.c | 端到端系统调用测试 |
| `/dynhello` | userspace/dynhello.c | PIE，`PT_INTERP=/ld.so` |
| `/ld.so` | userspace/ld-so/ | 自研动态链接器 |
| `/libdyn.so` | userspace/libdyn.c | 共享库，验证 PLT 懒绑定 |

> `os.iso` 只在 `make iso` 时重新生成；单独 `make` 只链接 `build/kernel.elf`。
> `make clean` 现在会删除 `build/`、`build/debug/`、`os.iso`、`iso/` 暂存树、
> 用户态二进制与生成的 `kernel/embedded_files.c`。

---

## 2. 运行期配置（内核命令行）

内核命令行来自启动器（GRUB `multiboot2 ... cmdline` / UEFI loader），默认值见
`kernel/main.c`：

```
auroraos console=tty0 root=/dev/ram0 quiet
```

| 参数 | 取值 | 说明 |
|------|------|------|
| `console=` | `tty0` / `ttyS0` | 控制台设备 |
| `root=` | `/dev/ram0` 等 | 根文件系统 |
| `quiet` | 标志 | 安静启动 |
| `loglevel=` | `0..3` | 日志级别：0=ERR 1=WARN 2=INFO 3=DEBUG |

`loglevel` 默认 INFO；启动早期（命令行解析前）固定 DEBUG，解析后降到指定级别。
排查调度器/红黑树问题时可显式 `loglevel=3`（会产生大量串口输出）。

---

## 3. 验证流程

```bash
# 完整构建（用户态 + 嵌入 + 内核 + ISO）
bash scripts/build_all.sh

# 交互式用户态 shell + 动态链接 + 系统调用测试（QEMU，约 4 分钟）
bash scripts/ushell_test.sh        # 标记汇总见脚本尾部 grep

# 真实断言的冒烟/回归（会登录 root 并执行 shell 命令，检查响应而不只是命令回显）
python3 scripts/smoke_test.py
python3 scripts/regression_test.py --timeout 120
```

`smoke_test.py` / `regression_test.py` 的判定依据是**命令输出**（`help` 的
`Available Commands`、`ls` 的 `<N> entries`、`cat /sys/kernel/version` 的
`AuroraOS vX.Y.Z`、`ps` 的进程表头、`/proc/meminfo` 的 `MemTotal:` 等），
并且会剔除串口回显的命令行本身——回显不再能满足断言。启动判定以内核打印的
`All Tests Passed (N executed, M recorded, 0 failed)` 为准。

`ushell_test.sh` 覆盖：内核 shell 登录、`exec /shell`、`exec /dynhello`（PT_INTERP
动态链接链）、`exec /syscall_test`（约 30 项端到端系统调用断言）。判定依据：

- `=== 故障检查 ===` 行数字必须为 `0`；
- 标记区应出现 `AuroraOS Userspace Shell v3.0`、
  `dynhello: dynamic link OK (libdyn.so)`、`SYSCALL-TEST: all passed`。

内核自检（boot 时 selftest 任务）还包含 journal 崩溃恢复与 fsck 故障注入。

---

## 4. 真实 make 目标速查

```bash
make                        # release 内核
make debug                  # debug 内核（build/debug/kernel.elf）
make BUILD_TYPE=debug iso   # debug ISO
make iso                    # 内核 + 混合 ISO（BIOS/UEFI 由 GRUB 引导）
make run                    # 构建 ISO 并在 QEMU 运行（-cpu max，hostfwd 仅 127.0.0.1）
make uefi                   # 自研 UEFI loader（实验，未在固件下验证）
make modules                # 构建示例模块 build/modules/mod_hello.ko
make userspace              # 只构建用户态程序
make embed                  # 生成 kernel/embedded_files.c
make clean                  # 清 build/ + build/debug/ + os.iso + iso/ + 用户态二进制 + embedded_files.c
make distclean              # clean + 删除 iso/ 等全部生成物
```
