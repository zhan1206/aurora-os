# AuroraOS 配置手册（v4.14.0）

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
SOURCE_DATE_EPOCH=1700000000 make
```

**现状（v4.14.0）**：根 Makefile 在设置 `SOURCE_DATE_EPOCH` 时把它转换为
`-DBUILD_DATE`/`-DBUILD_TIME`（并并入 `CFLAGS_SIG`，值变才重编），`GIT_HASH`
取当前 HEAD。未设置时 `BUILD_DATE` 是构建当天的 UTC 日期：同一天内的两次
`make` 产物字节一致，跨日不同。CI 的“可复现构建检查”就是在
`SOURCE_DATE_EPOCH=0` 下重建两次并 `cmp build/kernel.elf`。

`make iso` 还固定文件系统镜像的时间戳：squashfs 打包脚本把 staging 树
mtime 固定为 2026-01-01 01:01:01 UTC（可用 `SOURCE_DATE_EPOCH` 覆盖），并给
mksquashfs 传 `-mkfs-time`（必需，squashfs-tools < 4.4 会直接报错）以及
`-all-time`/`-processors 1`（本机支持时）；脚本只通过命令行选项传时间，
会把继承来的 `SOURCE_DATE_EPOCH` 取消设置（4.6+ 将二者同时出现判为致命冲突）。
iso 目标固定 `iso/` 暂存树 mtime，并把 `SOURCE_DATE_EPOCH` 交给
`grub-mkrescue`，同时以 `TZ=UTC` 和构建期垫片 `build/fixed_time.so`
（`scripts/fixed_time.c`，LD_PRELOAD）固定 grub-mkrescue 的 `time()`——上游
GRUB 2.12 的 grub-mkrescue 不认 `SOURCE_DATE_EPOCH`，否则卷日期与时间戳 UUID
会漂移。**逐字节可复现只在限定条件下成立**（同一工具链版本、glibc 构建环境、
内核本身未变），完整范围见 README 的“可复现构建范围”。

### 1.5 模块签名密钥

内核以**编译期 ECDSA P-256 公钥**验证模块签名（`-DMODULE_SIGN_CHECK` 默认开启）。
当前仓库内嵌的是**发布测试密钥**（`tools/keys/module_pubkey.h`，对应
`tools/keys/module_signing_key.hex`）：私钥随仓库公开，**没有安全性，仅用于演示
完整链路**；未签名/篡改模块仍然 fail-closed。若嵌入的公钥头与密钥文件不一致，
`make check-module-key` 会失败。默认构建会用这把测试密钥给示例模块签名，并把
签名后的 `/mod_hello.ko` 嵌进镜像（`tools/keys/README.md`）。

换用不在仓库里的私有密钥对：`make module-key-init` / `make module-rotate` /
`make module-audit`（`tools/module_chain.py`，`KEYDIR` 可指向外部密钥目录），
或直接使用离线工具 `tools/module_sign.py`（纯标准库，无第三方依赖）：

```bash
# 1. 生成密钥对（私钥不要提交到仓库！）
python3 tools/module_sign.py gen-key keys/modkey.priv.hex keys/modkey.pub.hex

# 2. 从公钥生成公钥头（MODULE_PUBKEY_QX0..QY3 宏）
python3 tools/module_sign.py emit-header keys/modkey.pub.hex --output build/pubkey.h

# 3. 用新公钥头替换 tools/keys/module_pubkey.h 后重建镜像
make clean && make iso

# 4. 签名模块（示例：make modules 产出的 mod_hello.ko）
python3 tools/module_sign.py sign build/modules/mod_hello.ko \
    --key keys/modkey.priv.hex --output build/modules/mod_hello.ko.signed

# 5. 可选：离线验签 + 工具自检
python3 tools/module_sign.py verify build/modules/mod_hello.ko.signed --key keys/modkey.pub.hex
python3 tools/module_sign.py self-test
```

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
make uefi                   # 自研 UEFI loader（实验；OVMF + FAT ESP 下已实测启动）
make modules                # 构建示例模块 build/modules/mod_hello.ko
make userspace              # 只构建用户态程序
make embed                  # 生成 kernel/embedded_files.c
make clean                  # 清 build/ + build/debug/ + os.iso + iso/ + 用户态二进制 + embedded_files.c
make distclean              # clean + 删除 iso/ 等全部生成物
```
