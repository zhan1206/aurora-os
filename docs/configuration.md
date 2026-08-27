# AuroraOS 配置手册（v4.5.1）

本文档汇总 AuroraOS 的**构建期配置**与**运行期配置**，以及本版本新增
的配置项。所有选项均有真实实现，无占位项。

---

## 1. 构建期配置（Makefile / 环境变量）

### 1.1 工具链选择

构建系统按以下顺序自动探测编译器（`Makefile` 顶部）：

| 角色 | 优先 | 回退 |
|------|------|------|
| C 编译器 | `x86_64-elf-gcc` | 系统 `gcc`（需 x86_64 主机） |
| 链接器 | `x86_64-elf-ld` | 系统 `ld` |
| objcopy | `x86_64-elf-objcopy` | 系统 `objcopy` |

用户在 WSL/Ubuntu 下只需系统 `gcc`（本项目通过
`/usr/local/bin/x86_64-elf-gcc` 软链到系统 gcc 亦可）。

### 1.2 架构选择

```bash
make              # x86_64（默认，完整可用）
make ARCH=riscv64 # riscv64（部分移植：boot stub + 共享核心逐文件编译）
make ARCH=aarch64 # aarch64（部分移植，同上）
make ARCH=loongarch64
```

> v4.5.1 起多架构目标**不再吞错**：每个核心文件编译失败都会打印
> `FAIL[arch] <文件>` 并把 stderr 保存在 `build/arch/<arch>/<name>.err`，
> 任何文件失败都会令该目标以非零码退出（P3-24）。跨编译器缺失时仅
> 告警跳过，不报错。

### 1.3 构建类型

```bash
make           # release: -O2 -DNDEBUG
make debug     # debug:   -g -O0 -DDEBUG
```

`BUILD_TYPE` 会以宏 `BUILD_TYPE="release|debug"` 传入内核。

### 1.4 可复现构建

```bash
SOURCE_DATE_EPOCH=0 make   # 固定 __DATE__/__TIME__/BUILD_EPOCH
```

设置后 `__DATE__`、`__TIME__` 与 `BUILD_EPOCH` 均从该时间戳派生，
产物可复现（reproducible.org 规范）。

### 1.5 模块签名密钥（v4.5.1 补全）

内核以**编译期 ECDSA P-256 公钥**验证模块签名（`-DMODULE_SIGN_CHECK`
始终开启）。密钥管理：

```bash
make gen-key      # 一次性生成 keys/modkey.priv.hex + keys/modkey.pub.hex
                  # 并从公钥生成 build/pubkey.h
make clean && make iso   # 重新编译，使内核信任新公钥
make sign-module  # 用私钥签名 build/modules/mod_sample.ko -> .signed
```

要点：

- 私钥位于 `keys/`，`make clean` **不会**删除它；
- 检测到 `build/pubkey.h` 存在时，构建自动追加
  `-include build/pubkey.h`（即 `MODULE_PUBKEY_QX0..QY3` 宏）；
- 未运行 `make gen-key` 时内核使用**失败关闭（fail-closed）**的开发
  公钥：任何模块都无法通过验证，绝不静默放行；
- 运行时可用 `mod <path>.signed` 加载已签名模块。

### 1.6 用户态程序嵌入

`make embed`（或 `scripts/build_all.sh`）构建并嵌入 6 个用户态文件：

| 路径 | 来源 | 说明 |
|------|------|------|
| `/hello` | userspace/hello.c | 静态 ELF，最小问候程序 |
| `/shell` | userspace/shell.c | 用户态 shell（v3.0） |
| `/syscall_test` | userspace/syscall_test.c | 端到端系统调用测试（P3-22） |
| `/dynhello` | userspace/dynhello.c | PIE，`PT_INTERP=/ld.so`（P0-6） |
| `/ld.so` | userspace/ld-so/ | 自研动态链接器 |
| `/libdyn.so` | userspace/libdyn.c | 共享库，验证 PLT 懒绑定 |

> 注意：`os.iso` 只在 `make iso` 时重新生成。单独 `make` 只链接
> `build/kernel.elf`。请始终用 `make iso` 或 `scripts/build_all.sh`
> 产出可引导镜像（v4.5.1 修复：此前 build_all.sh 从不重建 ISO，
> QEMU 测试会静默跑旧内核）。

---

## 2. 运行期配置（内核命令行）

内核命令行默认值（`kernel/main.c`）：

```
auroraos console=tty0 root=/dev/ram0 quiet
```

| 参数 | 取值 | 说明 |
|------|------|------|
| `console=` | `tty0` / `ttyS0` | 控制台设备 |
| `root=` | `/dev/ram0` 等 | 根文件系统 |
| `quiet` | 标志 | 安静启动 |
| `loglevel=` | `0..3`（v4.5.1 新增） | 日志级别：0=ERR 1=WARN 2=INFO 3=DEBUG |

**loglevel 说明**（v4.5.1）：启动早期（调度器启动前）固定使用 DEBUG，
解析命令行后降到指定级别，**默认 INFO**。此前 boot 期间永久 DEBUG，
每个时钟滴答产生的 rbtree/调度追踪约 160 KB/s，远超 115200 波特串口
吞吐，导致整条串口输出时间线滞后数分钟、用户态程序输出“随机丢失”。
需要排查调度器/红黑树问题时可显式 `loglevel=3`。

---

## 3. 验证流程

```bash
# 完整构建（用户态 + 嵌入 + 内核 + ISO）
bash scripts/build_all.sh

# 交互式用户态 shell + 动态链接 + 系统调用测试（QEMU，约 4 分钟）
bash scripts/ushell_test.sh        # 标记汇总见脚本尾部 grep
```

`ushell_test.sh` 覆盖：内核 shell 登录、`exec /shell`（用户态 shell
v3.0 全命令集）、`exec /dynhello`（PT_INTERP 动态链接链）、
`exec /syscall_test`（约 30 项端到端系统调用断言）。判定依据：

- `=== 故障检查 ===` 行数字必须为 `0`；
- 标记区应出现 `AuroraOS Userspace Shell v3.0`、
  `dynhello: dynamic link OK (libdyn.so)`、
  `SYSCALL-TEST: all passed`。

内核自检（boot 时 selftest 任务）还包含 journal 崩溃恢复与 fsck
故障注入（v4.5.1 接入，P3-23）。

---

## 4. 常用 make 目标速查

```bash
make help          # 全部目标与说明
make iso           # 内核 + 混合 ISO（BIOS/UEFI）
make uefi          # 仅 UEFI 引导器
make embed         # 用户态程序嵌入
make gen-key       # 模块签名密钥
make sign-module   # 签名模块
make modules       # 构建模块
make checksum      # os.iso SHA256
make test          # smoke + 自检
make clean         # 清空 build/（保留 keys/ 与源码）
```
