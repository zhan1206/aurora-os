# AuroraOS — 自研 x86_64 操作系统

[![CI Build](https://github.com/zhan1206/aurora-os/actions/workflows/build.yml/badge.svg)](https://github.com/zhan1206/aurora-os/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
<!-- FIXED (v4.14.0): RPT-§16.4 — badges re-counted for this release.  The
     line count is the handwritten C/H/S total over kernel/arch/boot/
     userspace/modules/user excluding the generated kernel/embedded_files.c
     and kernel/ext2_image.c (~129,300 lines at v4.15.0; measured 129,275).  The test badge is
     the BIOS single-core baseline assertion count (same value as bios_smp1
     in the DOC-NUMBERS block below); the other configurations differ by the
     SMP-only cases, and the boot banner's executed/recorded numbers are
     authoritative.  `make doc-check` re-derives the test badge and the
     version from the build artifacts and fails on drift. -->
[![Lines of Code](https://img.shields.io/badge/code-~129,300%20lines-blue)](kernel/)
[![Self Tests](https://img.shields.io/badge/tests-324%20baseline-brightgreen)](kernel/selftest.c)
[![Version](https://img.shields.io/badge/version-v4.15.0-blue)](CHANGELOG.md)

**独立编写** | 无 Linux/Minix/xv6 内核代码 | 设计理念参考公开教材与规范

> **注意**: 本项目为 hobby OS，用于学习/研究。部分子系统为简化实现。完整限制列表见 [LIMITATIONS.md](LIMITATIONS.md)。

一个从零编写的 x86_64 hobby 操作系统，涵盖引导、分页、进程管理、系统调用、VFS、信号、管道、动态链接等核心子系统。

---

## 项目状态声明

这是一个用于学习/研究目的的自研操作系统项目。

**当前实现状态**：
- [x] 已实现：Multiboot1/2 引导（含 OVMF/GRUB multiboot2 路径）；伙伴系统物理页分配 + slab 内核堆；x86_64 四级分页（COW、用户态 ASLR、KASLR：PIE 内核 + `.rela.dyn` 重定位，v4.8.0 L1）；vruntime 公平调度（红黑树）+ 五状态进程模型 + fork/waitpid；**per-CPU 运行队列 + AP 任务调度**（v4.7.5：每个在线 CPU 独立调度，任务跨核放置/唤醒/窃取迁移，见下文 SMP 支持）；SYSCALL 系统调用机制（200 个 dispatch case / 192 个唯一编号（8 个同号别名；7 个编号与 Linux 同名不同号：34/46/47/257/319/320/325，见 docs/api.md；`scripts/check_syscall_abi.py` 由两个头文件交叉校验），含 epoll/System V IPC 等）；VFS + dentry 缓存 + RamFS/TMPFS/devtmpfs/procfs/sysfs + ext2（含 `root=ext2` 磁盘根与写路径）/FAT32/squashfs 读；PS/2 键盘、VGA/ANSI 控制台、串口、PIT/APIC 定时器；信号框架（18 种信号宏、用户态 handler + sigreturn）；匿名管道；ELF 静态/PIE/动态链接执行（自研 ld.so + libdyn.so）；libc（printf/malloc/文件流）；用户态 Shell；模块加载器 + ECDSA P-256 签名验证路径（v4.8.0 起注入发布测试公钥，镜像自带签名的 `/mod_hello.ko`，见安全机制）；内核自检（BIOS 单核 324 / UEFI 325 是两条单核基线；v4.14.0 实测：BIOS 单核 324 项、BIOS 2/4 核 326 项、UEFI 单核 325 项、UEFI 四核 327 项——UEFI 走**自研 loader + FAT ESP**（`make uefi`）；同一 ISO 走 OVMF+GRUB 的用例集与 BIOS/GRUB 路径相同（以该次启动横幅为准）；**最终以启动横幅 `All Tests Passed (N executed, M recorded, 0 failed)` 为准**）+ 用户态 syscall_test（52 项断言，含 seccomp ABI/fork 继承回归与 v4.15.0 P0-1 fork+read 回填回归）+ fault_test（用户态故障回归）；swap 换页子系统；SMP 多核启动与 AP 上线（2/8 核实测）；DHCP + TCP/UDP echo 端到端（QEMU virtio-net，宿主客户端实测，KVM/TCG）；**v4.8.0 清零 1.0 S 级差距（S1–S10）**——GUI 鼠标/点击聚焦接线、KGDB 远程调试（COM2 GDB RSP）、IPv6 收包 + `ping6 ::1`、生产密钥签名模块投递、ext2 磁盘根、squashfs 镜像挂载、时区感知 `date`（`/etc/localtime` TZif）、`/proc/efi`、用户态 Shell 32 命令、`make doc-check` 文档口径门禁
- [ ] 待完善：GUI 上层应用生态（窗口/鼠标输入/合成器已真实接线，尚无应用）；USB 外设（键盘/鼠标之外）；真实物理网卡端到端；NUMA/实时优先级类
- [x] 自研 EFI loader 启动链（v4.7.1，v4.7.9 增强）：`make uefi` → `build/BOOTX64.EFI` 在 OVMF + FAT ESP 下独立加载内核（多 ESP/多路径回退，实测到登录界面）；ISO 的 UEFI 启动仍走 GRUB→multiboot2→kernel，两条路径都可用
- [x] UEFI 运行期服务（v4.7.9）：loader 在 `ExitBootServices` 后以恒等虚拟映射调用 `SetVirtualAddressMap()` 并交接 `EFI_RUNTIME_SERVICES`，内核 `kernel/efi_runtime.c` 用 ms_abi 调用层接管——`GetTime` 作 RTC 时间源、`GetVariable` 读固件变量、`ResetSystem` 接关机/重启；OVMF 实测虚拟模式生效（`set-virtual status 0x0`）
- [x] 签名内核 + GOP 像素格式（v4.7.9）：自写 SHA-256 + RSA-2048 PKCS#1 v1.5 验签（`make sign-kernel`、`make uefi SB_FORCE=1`）；`kernel/fb_format.c` 支持 24bpp/16bpp/15bpp/BitMask 等布局，framebuffer 经内核半区映射（PML4[256]）在用户任务上下文也可用
- [x] KASLR：内核以 PIE 链接，32 位 stub 在 `entry.S` 里搬到随机 2 MiB 对齐基址并处理 `.rela.dyn`（`tools/elf_embed_relocs.py` 把 RELA 转成 PROGBITS 以便 GRUB 接受），启动日志给出真实 slide 与重定位条数；`kaslr_selftest` 复核

**已知限制**：
- 仅 x86_64 可用，QEMU 实测；aarch64/riscv64/loongarch64 为**占位骨架**（有少量启动/上下文/页表头文件，但没有可构建、可运行的移植，`ARCH=` 也不是受支持的构建入口）<!-- TODO(Lead): boot-arch 模块将给出多架构最终口径，若与本行不同请以 boot-arch 结论覆盖 -->
- 根文件系统默认为 RamFS（内存文件系统，重启后数据不持久）；v4.8.0 起支持 ext2 磁盘根：`make disk` 生成 `build/disk.img`，`make iso KCMDLINE="root=ext2"` 后带 `-drive if=virtio` 启动即以 ext2 挂 `/`（日志 `fs: ext2 mounted from vda`）；squashfs 只读镜像作为 Multiboot2 module 挂到 `/squashfs`
- TCP 栈为动态连接池、固定缓冲的简化实现；DHCP 与 TCP/UDP echo 已在 QEMU virtio-net 下用宿主客户端端到端实测（KVM 与 TCG 均通过），真实物理网卡未验证
- SMP：多核可启动、所有 CPU 上线并响应中断、自检全量执行；v4.7.5 起为真实 per-CPU 调度——每个在线 CPU 独立运行队列与调度循环，任务跨核放置、IPI 唤醒、空闲时 pull 式窃取，`sched_setaffinity` 对就绪任务真实迁移（运行中任务推迟到下次唤醒）；v4.10.1 修掉 **exec 首帧竞态**（新任务在帧/cr3/VMA 改写完成前就被发布到目标 CPU，多核下约 1/4 的 `-smp 4` 启动会永久损失一颗 CPU——日志表现为 TLB `never acknowledged` 刷屏），QEMU monitor 现场取证与修复见 `docs/evidence/ACCEPTANCE-v4.10.1.md`
- UEFI：ISO 在 OVMF/GRUB（multiboot2）下实测可启动；自研 EFI loader（`make uefi`）已在 OVMF + FAT ESP 下实测启动到内核登录界面（v4.8.0：UEFI 301/301 项自检，含运行期服务、签名校验与多 ESP 路径）；24bpp 已在 GRUB/VBE 的真实 24bpp 扫描输出上验证（800x600、pitch=2400，截图 `docs/evidence/M8-24bpp-console.png`）；16bpp 端到端已达成（v4.9.2）：GRUB 请求 16bpp 仍会回落 24bpp，因此改由内核经 Bochs VBE DISPI 寄存器自行编程 1024x768 RGB565（`vbe16` 命令行选项），`scripts/verify_m8_fb16.sh` 用 QMP 截图证明真实的 5-6-5 量化（`0xAAAAAA → #adaaad`、`0xAA5500 → #ad5500`）与 16 像素字形网格；**ISO 的 UEFI/GRUB 显示路径 v4.14.0 修复**：grub.cfg 的 EFI 分支先启用串口、加载 `all_video`（UEFI 上即 efi_gop）并按 `1024x768x32,800x600x32,640x480x32,auto` 选择模式，gfxterm 初始化成功才以 `gfxpayload=keep` 把 framebuffer 交给内核；OVMF 实测选中 800×600 24bpp，`drm: GOP framebuffer 800x600 24bpp initialized` / `drm: compositor initialized`，324/324 PASS（详见下文 UEFI 小节）；实体主板固件未验证，若固件在 32 MiB 处保留内存需换链接基址重建
- 用户态程序支持静态 ELF 与 PIE/动态链接（自研 ld.so）
- swap 为内核保留内存后备的简化实现（匿名页换出/换入，非磁盘交换分区）

**自研声明**：
本项目内核代码（引导、内存管理、进程调度、文件系统、驱动程序、libc、Shell、动态链接器）均为独立编写，未直接复制 Linux/FreeBSD/Minix/xv6 等开源操作系统的源代码实现。血统审计见 [docs/archive/self_development_audit.md](docs/archive/self_development_audit.md)：该审计是 **2026-07 的历史快照**，覆盖审计时存在约 120+ 个源文件；此后加入的网络栈、UEFI loader、xHCI 等文件的审计日期与范围以该文档开头的声明为准，不能当作"当前全部源文件已审计"的证明。硬件初始化参考了 Intel SDM / AMD64 APM 等公开规范；构建使用外部工具链（GCC/LD/GRUB2/QEMU），工具链不属于项目代码。

---

## 目录

- [快速开始](#快速开始)
- [环境要求](#环境要求)
- [安装与构建](#安装与构建)
- [运行](#运行)
- [架构概览](#架构概览)
- [核心特性](#核心特性)
- [Shell 命令参考](#shell-命令参考)
- [配置手册](docs/configuration.md)  <!-- FIXED (v4.5.1): DOC-CONFIG -->
- [历史模块完成度表（v4.6 快照）](docs/archive/completion_status.md)  <!-- FIXED (v4.5.1): DOC-COMPLETION → 第四阶段交付物 -->
- [常见问题 (FAQ)](#常见问题-faq)
- [项目结构](#项目结构)
- [测试](#测试)
- [贡献指南](#贡献指南)
- [许可证](#许可证)

---

## 快速开始

```bash
# 1. 安装依赖
#    squashfs-tools 提供 mksquashfs：make iso / make sqfs 打包 S6 演示镜像
#    build/aurora.sqfs 时必需（缺失时 ISO 目标直接失败）。
sudo apt install -y build-essential xorriso grub-pc-bin grub-efi-amd64-bin mtools squashfs-tools e2fsprogs qemu-system-x86 python3

# 2. 构建并运行
git clone https://github.com/zhan1206/aurora-os.git
cd aurora-os
make iso
make run
```

> **登录**：`root` 需要密码（默认 `aurora`，见 `kernel/shell.c` 中的
> SHA-256 常量，替换该哈希即可改密）；`guest` 无密码，供自动化冒烟使用。
>
> **账号与权限边界（v4.14.0 起真实降权）**：`root` 的口令只是编译进内核的
> 单个 SHA-256 摘要——没有口令数据库、没有失败次数限制、没有多用户隔离，
> 它只用于演示登录流程，**不是安全边界**（能修改内核镜像的人可以直接改掉
> 该常量）。`guest` 登录后固定 uid/euid/suid/fsuid=1000、gid/egid/sgid/fsgid=1000、
> **零 capabilities**；内核 shell 的 `sh_spawn`（动态/静态两路）在会话凭据下创建
> 子任务，所有内置命令（含重定向、Tab 枚举、/tmp pipeline 临时文件）同样按会话
> 凭据执行并真实经过 VFS 的 DAC 检查：guest 无法删除/改写 root 拥有的文件或根
> 目录。`/tmp` 是 01777，其中新建文件的属主为当前 fsuid/fsgid；`lock` 与
> `mod`/`blktest`/`blkverify`/`fsck`/`kill`/`poweroff`/`reboot` 为 root-only；
> `/dev/sd0`、`/dev/usb/kbd0`、`/dev/usb/mouse0` 为 0600，其余伪设备 0666，
> `/proc/kmsg` 拒绝 guest 读取。`root` 会话保持 uid 0。这仍不是安全沙箱（无用户
> 命名空间、无权限提升审计；/tmp 的 sticky 位尚未在 VFS unlink 中强制），详见
> [LIMITATIONS.md](LIMITATIONS.md) 的 v4.14.0 小节。

---

## 环境要求

### 操作系统

| 环境 | 状态 | 说明 |
|------|------|------|
| **Ubuntu 22.04+** | 推荐（已验证） | 原生运行，CI 使用 ubuntu-latest |
| **Debian 12+** | 未在 CI 验证 | 与 Ubuntu 类似，依赖包名相同 |
| **WSL2 (Windows)** | 已验证 | 通过 WSL Ubuntu 运行（见下方 WSL2 小节） |
| **macOS** | **未验证/不受支持** | 交叉工具链与 grub-mkrescue 在本仓库没有验证路径；原 macOS CI 作业因结构性不可用已删除 |
| **Arch Linux** | 未验证 | 可用 pacman 安装依赖，但未纳入 CI |

### 编译工具链

| 工具 | 最低版本 | 用途 |
|------|----------|------|
| `x86_64-elf-gcc` | 12.0+ | 交叉编译器（推荐；缺失时 Makefile 回退到系统 `gcc`） |
| 或 `gcc` | 12.0+ | 系统编译器（需 x86_64 架构） |
| `x86_64-elf-ld` 或 `ld` | 2.38+ | 链接器 |
| **GNU Make** | 4.0+ | 构建系统 |
| `python3` | 3.8+ | 生成 embedded_files.c / elf2efi.py（必需） |
| `mksquashfs`（`squashfs-tools`） | — | 打包 squashfs 演示镜像 `build/aurora.sqfs`（`make sqfs`/`make iso` 必需） |

### 运行依赖

| 工具 | 最低版本 | 用途 |
|------|----------|------|
| `qemu-system-x86_64` | 6.0+ | 虚拟机运行 |
| `grub-mkrescue` | 2.06+ | 创建 ISO 镜像（需 `grub-pc-bin`） |
| `xorriso` / `mtools` | — | `grub-mkrescue` 的 ISO/FAT 工具链 |

### 可选依赖

| 工具 | 用途 |
|------|------|
| Python 3.8+ | 嵌入式文件生成脚本 |
| nasm | 汇编语言测试（可选） |

---

## 安装与构建

### Ubuntu / Debian（原生）

```bash
# 安装依赖
sudo apt update
sudo apt install -y build-essential xorriso grub-pc-bin grub-efi-amd64-bin mtools squashfs-tools qemu-system-x86 python3

# 安装交叉编译器（推荐）
# 方法 1: 从 apt 安装
sudo apt install -y gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu
# 创建符号链接
sudo ln -sf /usr/bin/x86_64-linux-gnu-gcc /usr/local/bin/x86_64-elf-gcc
sudo ln -sf /usr/bin/x86_64-linux-gnu-ld /usr/local/bin/x86_64-elf-ld

# 方法 2: 手动构建交叉编译器（参考 osdev wiki）
# https://wiki.osdev.org/GCC_Cross-Compiler

# 构建项目
git clone https://github.com/zhan1206/aurora-os.git
cd aurora-os
make        # Release 构建
make iso    # 生成 ISO 镜像
```

### WSL2 (Windows)

```bash
# 1. 在 Windows 上安装 WSL2
#    wsl --install -d Ubuntu-24.04

# 2. 进入 WSL 终端
wsl

# 3. 进入仓库目录（路径按你的实际克隆位置替换）
cd /path/to/aurora-os
chmod +x scripts/wsl-setup.sh
./scripts/wsl-setup.sh

# 4. 构建项目
make iso
```

### macOS

**未验证。** 交叉工具链（`x86_64-elf-gcc`）与 GNU `grub-mkrescue` 在 macOS 上没有
本仓库验证过的安装路径，历史 CI 的 `build-macos` 作业因结构性不可用已删除。若你仍想
尝试，可参考 `brew install x86_64-elf-gcc x86_64-elf-binutils qemu xorriso mtools make`，
但本仓库不为该路径提供支持。

### 构建目标

```bash
make               # Release 构建（-O2，产物 build/kernel.elf）
make debug         # Debug 构建（-g -O0 -DDEBUG，产物 build/debug/kernel.elf）
make BUILD_TYPE=debug iso   # 用 debug 内核生成 ISO（只跑 make debug 不会改 ISO）
make iso           # 构建 + 生成 bootable ISO（os.iso）
make run           # 构建 ISO + 在 QEMU 中运行（-cpu max、hostfwd 仅绑定 127.0.0.1）
make uefi          # 构建自研 UEFI loader（实验）：build/BOOTX64.EFI（PE32+ EFI 应用）
make sign-kernel   # 为 build/kernel.elf 生成 312 字节分离签名 build/kernel.elf.sig
make modules       # 构建 + 签名示例内核模块（make 会自动把它嵌进镜像，见下）
make check-module-key # 校验 tools/keys/ 里的模块签名密钥与内核公钥头一致
make disk          # 生成确定性 ext2 磁盘镜像 build/disk.img（root=ext2 启动用）
make iso KCMDLINE="root=ext2"   # 生成以 ext2 磁盘为根的内核命令行 ISO（默认空命令行 = ramfs 根）
make sqfs          # 生成 squashfs 演示镜像 build/aurora.sqfs（make iso 会自动打包为 MB2 module）
make doc-check     # 从构建产物反查并比对 README/LIMITATIONS 的文档口径（v4.8.0 S8）
make doc-check-fast # 复用缓存的 doc-check（调试用）
make userspace     # 只构建用户态程序（hello/shell/syscall_test/dynhello/libdyn.so/ld.so）
make embed         # 生成 kernel/embedded_files.c（把用户态程序嵌入 ramfs）
make clean         # 清理 build/、build/debug/、os.iso、iso/ 暂存树、用户态二进制、embedded_files.c
make distclean     # clean + 删除 iso/ 与全部生成物
```

> `make uefi` 与前几个目标相互独立：已验证的启动路径始终是 `make iso`
> （BIOS 或 UEFI 固件下都由 GRUB 加载 multiboot2 内核）。`make uefi` 只构建
> `boot/efi_main.c` 这个实验性 loader，见 [UEFI 应用（实验）](#uefi-应用实验)。
> `make uefi SB_FORCE=1` 构建的是"强制校验内核签名"的 loader（模拟固件 Secure Boot
> 开启），配合 `make sign-kernel` 使用；签名密钥是仓库里的开发测试密钥，没有安全性。
>
> Debug 与 Release 使用独立的中间目录（`build/debug` 与 `build`），所以 `make` 与
> `make debug` 不会互相复用不匹配的目标文件；但生成 ISO 时必须显式传
> `BUILD_TYPE=debug`，否则 `make iso` 用的是 release 内核。

### Docker Build（可复现构建环境）

使用 Docker 在隔离环境中构建，无需手动安装依赖：

```bash
# 构建 Docker 镜像
# 需要逐字节可复现时，用 build-arg 固定基础镜像 digest 与 apt 快照日期：
#   docker build --build-arg UBUNTU_IMAGE=ubuntu:24.04@sha256:<digest> \
#                --build-arg UBUNTU_SNAPSHOT=20241010T000000Z -t aurora-os .
docker build -t aurora-os .

# 运行构建：容器在 /aurora-os 里编译，然后把 os.iso 拷到挂载点 /output，
# 因此宿主机当前目录下会出现 os.iso（不加 -v 时产物留在容器的 /output 里，
# 可用 docker cp <container>:/output/os.iso . 取出）
docker run --rm -v "$(pwd)":/output aurora-os
```

### 可复现构建范围（v4.14.0）

字节可复现是**有范围条件的承诺**，不是对任意环境成立：

- `build/aurora.sqfs`：打包脚本把 staging 文件/目录的 mtime 固定为
  2026-01-01 01:01:01 UTC（可用 `SOURCE_DATE_EPOCH` 覆盖），并以 `umask 022`、
  `-all-root` 归一化元数据；给 mksquashfs 传 `-mkfs-time`（必需，缺少该选项的
  旧版会构建失败而不是静默产出漂移镜像）、`-all-time` 与 `-processors 1`
  （本机 `mksquashfs -help` 列出时才传）；**不向 mksquashfs 导出
  `SOURCE_DATE_EPOCH`**——squashfs-tools 4.6+ 把环境变量与命令行时间选项同时
  出现视为致命冲突，脚本读取该值后即 `unset`，只用命令行选项。同一
  squashfs-tools 版本、同一输入树下的两次构建字节一致。
- `build/disk.img`：`scripts/mk_ext2_disk.sh` 固定 UUID、hash seed 与全部
  superblock/inode 时间戳（同为 2026-01-01 01:01:01 UTC）。
- `os.iso`：iso 目标把 `iso/` 暂存树的 mtime 固定到同一时间点，把
  `SOURCE_DATE_EPOCH` 传给 `grub-mkrescue`，并以 `TZ=UTC` 和仅构建期使用的
  `build/fixed_time.so`（`scripts/fixed_time.c`，经 LD_PRELOAD 加载，不链接进
  内核）让 grub-mkrescue 的 `time()` 返回固定 epoch。**为什么需要这个垫片**：
  上游 GRUB 2.12 的 grub-mkrescue 不读 `SOURCE_DATE_EPOCH`，会把 `time(NULL)`
  写进 ISO 卷日期和“时间戳 UUID”（该 UUID 嵌在 EFI core 镜像里，也是
  `.disk/<uuid>.uuid` 的文件名），只设环境变量时两次 ISO 仍然不同；xorriso 与
  mtools 自身的 `SOURCE_DATE_EPOCH` 支持照常生效。在 glibc 构建机（本项目支持的
  Ubuntu/Debian/WSL 环境）上，且内核二进制未变（同一提交、同一工具链，
  **并显式导出 `SOURCE_DATE_EPOCH`，使两次 `make clean && make` 得到字节一致的
  `build/kernel.elf`**）时，两次 `make iso` 的 `os.iso` 字节一致。
  > FIXED (v4.15.0): P1-D3 — 这里原先写"同一 UTC 日期或显式 `SOURCE_DATE_EPOCH`"
  > 作为充分条件，实测不成立：未导出 `SOURCE_DATE_EPOCH` 时 `BUILD_TIME` 回退到
  > `__TIME__`（`kernel/include/version.h`），同一 UTC 日期内两次 clean 构建的
  > kernel.elf 哈希就不同（只有同一秒才可能相同）。唯一成立的充分条件是显式
  > `export SOURCE_DATE_EPOCH=<epoch>`；发布流程固定使用
  > `SOURCE_DATE_EPOCH=1767229261`（2026-01-01 01:01:01 UTC），`.github/workflows/build.yml`
  > 另有一道"两次 clean 构建 os.iso/sqfs 逐字节一致"的回归门禁。
  grub-mkrescue 结束后，Makefile 还会运行自写的 `scripts/normalize_iso.py`：
  grub-mkrescue 内部创建的 `/.disk`、`/System` 等目录带有构建时刻的
  mtime（进入 ISO9660/Rock Ridge 日期记录），其 `efi.img` 的空闲 FAT 簇与
  ISO 中紧邻 `efi.img` 的未引用填充扇区还会残留进程内存；该脚本仅把目录
  记录/TF 时间戳钉到同一 epoch，并只清零 FAT 中标记为空闲的簇和目录树/
  引导目录/CE 都未引用的填充区，然后重写镜像。**本机实测**：连续两次重建
  的 `build/aurora.sqfs` 与 `os.iso` 的 sha256 各自逐字节一致，归一化后的
  ISO 仍在 OVMF+GRUB 下启动到 324/324 并取得 800x600 24bpp GOP 帧缓冲。
  是否生效可直接用两次构建的 `sha256sum build/aurora.sqfs os.iso` 核对。
- 内核（`build/kernel.elf`）：`BUILD_DATE` / `BUILD_TIME` / `GIT_HASH` 会被编译
  进镜像。只有显式导出 `SOURCE_DATE_EPOCH=<epoch>` 才能固定
  `BUILD_DATE`/`BUILD_TIME` 并得到逐字节一致的内核；不设置时二者分别回退到
  编译器的 `__DATE__` 和 `__TIME__`，**两次构建（即使同一 UTC 日期、甚至同一分钟内）
  也不保证一致**。`git` 不可用时 `GIT_HASH` 退化为 `unknown`。
- **不保证**：不同编译器/链接器/binutils 版本、不同 squashfs-tools 版本（低于
  4.4 没有 `-mkfs-time`，脚本会以 `squashfs-tools >= 4.4` 的提示报错退出）、
  不同 grub-mkrescue/xorriso/mtools 版本、不同源码路径或 locale、以及不支持
  LD_PRELOAD 的构建环境下的产物一致。构建目前整体串行（顶部无先决条件的
  `.NOTPARALLEL:`，见 Makefile），`make -j` 不会带来加速。

---

## 运行

### QEMU（推荐）

```bash
# 一键构建并运行
make run

# 或手动运行（-cpu max 暴露 SMEP/SMAP/RDRAND 等内核探测的特性）
qemu-system-x86_64 -m 256M -cpu max -cdrom os.iso
```

### QEMU 参数说明

| 参数 | 说明 |
|------|------|
| `-m 256M` | 分配 256MB 内存 |
| `-cdrom os.iso` | 从 ISO 镜像启动 |
| `-nographic` | 无图形模式（串口输出） |
| `-no-reboot` | 关机后不重启 |
| `-d int,cpu_reset` | 调试中断和 CPU 复位 |
| `-s -S` | 启动 GDB 调试服务器（端口 1234） |

### ext2 磁盘根与 squashfs 演示（v4.8.0）

```bash
# 1) 生成确定性 ext2 磁盘镜像（8 MiB，含 /etc/hostname 等）
make disk                      # -> build/disk.img（e2fsck -fn 干净）

# 2) 生成以 ext2 磁盘为根的内核命令行 ISO（默认 make iso 仍是 ramfs 根）
make iso KCMDLINE="root=ext2"

# 3) 启动：把镜像以 virtio-blk 挂给 QEMU（WSL 内运行）
qemu-system-x86_64 -m 256M -cpu max -cdrom os.iso \
  -drive file=build/disk.img,format=raw,if=virtio
# 启动日志会打印: fs: root=ext2 requested; mounting ext2 from disk 'vda' ...
#                 fs: ext2 mounted from vda
# 串口 shell 里 `ls /`、`cat /etc/hostname` 即可验证根文件系统来自磁盘。

# squashfs（默认 make iso 已带）：make sqfs 生成 build/aurora.sqfs，
# ISO 以 module2 加载，内核注册 "squashfs0" 并挂到 /squashfs；
# 串口 shell: ls /squashfs、cat /squashfs/readme.txt
```

`run.sh` 也支持：`./run.sh --disk`（挂 ext2 磁盘）、`./run.sh --ext2-root`
（在 `--disk` 基础上以 ext2 为根启动）。

### UEFI 应用（实验）

> **状态：已在 OVMF 下实测启动到内核登录界面（v4.7.1）；v4.7.8 起支持 ACPI/SMP 交接，v4.7.9 起支持运行期服务、签名内核、多 ESP 回退与任意 GOP 像素格式。**
> ISO 的 UEFI 启动由 GRUB（multiboot2）完成；本节构建的是项目自研的 EFI loader
> `boot/efi_main.c`（`make uefi` → `build/BOOTX64.EFI`），它现在可以独立加载内核
> （默认 `\boot\kernel.elf`，v4.7.9 起多卷多路径回退）并把控制权交给内核
> （OVMF_CODE_4M + FAT ESP 实测，串口见到自检结束与登录提示）。
>
> **v4.7.8 的 ACPI 交接**：loader 从 EFI 配置表取 RSDP；若 RSDP/根表/MADT 不在内核
> 的 1 GiB 恒等窗口内，就把 RSDP、一份精简 XSDT 与 MADT(+FADT) 复制到 1 GiB 以下、
> 修正地址并重算校验和，再把地址写进 `uefi_boot_info`。内核 `acpi_adopt_rsdp()` 接管后
> `-smp 4` 的自研 loader 启动实测从 206 项断言（单核）变为 **208 项（4 核）**：
> `smp: detected 4 CPU(s)`。
>
> **为此修复的四处缺陷**（2026-10-24 验证报告 §7 的 E1-E4）：SimpleFileSystem
> GUID 笔误（`0x0964E5B2` → `0x964E5B22`）；内核固定链接地址落入 OVMF 的
> ACPI NVS / BootServicesData（1 MiB → 32 MiB，并经 `linker.ld` 依赖确保真正重链接）；
> `GetMemoryMap` 用裸值比较带 bit63 的状态码；内核入口按 SysV 而非 `ms_abi` 调用。
> 若目标固件在 32 MiB 处保留了内存，loader 会打印冲突区域的内存类型与地址，此时需
> 用另一个链接基址重新构建（loader 仍拒绝以"野拷贝"方式绕过固件内存管理）。
>
> **v4.7.9 的四项收官**：
>
> 1. **多 ESP / 多路径**：loader 枚举所有 SimpleFileSystem 卷（自身卷优先），依次尝试
>    loader 同目录、`\boot\kernel.elf`、`\kernel.elf`、`\EFI\AURORA\kernel.elf`、
>    `\EFI\BOOT\kernel.elf`、`\aurora\kernel.elf` 及大写变体；任何卷都找不到内核时打印
>    `kernel image not found on any SimpleFileSystem volume` 并拒绝交接（不会跳进野内存）。
> 2. **UEFI 运行期服务**：loader 收集 `EfiRuntimeServicesCode/Data` 区段，在
>    `ExitBootServices` 之后以恒等虚拟映射调用 `SetVirtualAddressMap()`，把 runtime 表与
>    区段写进 `uefi_boot_info` v3；内核 `kernel/efi_runtime.c` 用 ms_abi 函数指针调用
>    `GetTime` / `GetVariable` / `ResetSystem`（`rtc.c` 的时间源、`acpi.c` 的关机/重启）。
>    OVMF 实测 `set-virtual status 0x0`（虚拟模式生效），`GetTime` 与
>    `GetVariable("PlatformLang")` 真实返回；v1/v2 boot_info 前缀未变，旧 loader 仍能启动新内核。
> 3. **签名内核**：`make sign-kernel` 生成 312 字节 `AURSIG1` 分离签名（自写 SHA-256 +
>    RSA-2048 PKCS#1 v1.5 验签）；固件 `SecureBoot=1` 或 `make uefi SB_FORCE=1` 时强制校验，
>    失败打印 `SECURITY VIOLATION` + reason code 并拒绝交接。**实测四种策略场景：签名内核
>    `verified=yes` 启动并跑完 240/240、未签名被拒（reason 1）、篡改被拒（reason 3）、
>    策略关闭时未签名内核照常启动**。密钥是仓库里的开发测试密钥
>    （私钥公开、没有安全性），loader 自身仍需平台密钥签名才能通过真实固件的 Secure Boot。
> 4. **GOP 像素格式**：`kernel/fb_format.c` 按真实 bpp/通道 mask/pitch 打包像素，支持
>    32bpp BGRX/RGBX、24bpp BitMask（两种字节序）、16bpp RGB565、15bpp XRGB1555、
>    10:10:10:2；console 与 DRM/compositor 全部改走它。loader 还会把 framebuffer 映射进
>    内核半区 `PML4[256]`（VA `0xffff800000000000`）并交接该虚拟地址——`exec()` 的地址
>    空间只共享 0–1 GiB 内核恒等子树，直接写 1 GiB 以上的物理 framebuffer 会在用户任务
>    第一次输出时缺页（v4.7.9 修复的既有 P0）。**v4.7.9 实测：UEFI 240/240 项自检全 PASS
>    到登录提示，GOP 控制台以 QMP 截图验证（1280x800，像素/版式 12/12 PASS）。**
>
> **ISO 的 UEFI 显示（v4.14.0，P2-17）**：ISO 的 UEFI 启动仍走
> GRUB→multiboot2→kernel（不是本节的自研 loader）。v4.13.0 及更早的
> grub.cfg 没有任何视频/串口配置，OVMF 实测报 `no suitable video mode
> found`，菜单不可见，multiboot2 也没有 framebuffer tag——内核自检照常
> 通过，但 GUI 只能走串口。v4.14.0 的 grub.cfg 增加 `grub_platform = efi`
> 分支：先启用 COM1 串口并把 console+serial 设为输出终端（视频失败时的
> 回退），再 `insmod all_video`（在 UEFI 上即加载 efi_gop）、按
> `1024x768x32,800x600x32,640x480x32,auto` 选择第一个固件支持的模式；
> 仅当 `terminal_output --append gfxterm` 成功时 `set gfxpayload=keep`，
> 把当前 GOP 模式作为 framebuffer tag 交给内核。gfxterm 初始化失败时
> `--append` 不改动已启用的 console/serial。BIOS 默认路径保持 VGA 文本
> 控制台（不设 framebuffer）；`make iso GFXPAYLOAD=...` 的显式 VBE 路径
> 行为不变。
>
> **OVMF + GRUB ISO 实测（v4.14.0）**：不再出现 `no suitable video mode
> found`；固件从候选列表选中 800×600、24bpp 的 GOP 模式，内核日志为
> `drm: GOP framebuffer 800x600 24bpp initialized` 与
> `drm: compositor initialized`，自检 **324/324 PASS**（与 BIOS 单核同数）。
> 该路径的 framebuffer 由固件 GOP 提供，不是 BIOS 的 VBE；没有 GOP 的固件
> 仍回退到串口/console，GUI 不可用但自检可继续。

构建：

```bash
make uefi        # 产物: build/BOOTX64.EFI
```

构建链只用标准工具，不依赖 binutils 的 EFI BFD 目标（`objcopy -O efi-app-x86_64`
在很多发行版里不可用或有问题，而且不会生成 PE 基址重定位）：

1. `gcc -fpic -fshort-wchar -mno-red-zone -mno-sse ...` 把 `boot/efi_main.c`
   编译成位置无关目标文件；
2. `ld -shared -Bsymbolic -z defs --emit-relocs -T boot/uefi.lds` 链接成 ELF 镜像；
3. `python3 scripts/elf2efi.py` 生成 PE32+ 头部与 `.reloc` 基址重定位段，写出
   `build/BOOTX64.EFI`。该脚本会自校验 PE 头（MZ/PE/PE32+、machine、subsystem=10）、
   入口点位于可执行段内、`.reloc` 非空且结构合法；任何一项不满足都会让
   `make uefi` 失败退出，不会“成功”产出固件无法加载的镜像。

在 OVMF 下手动启动（需要 `ovmf`、`mtools`、`qemu-system-x86`）：

```bash
# 1) 准备一个 FAT EFI System Partition 镜像（16 MiB）
mformat -i build/esp.img -C -h 32 -s 32 -t 32 ::
mmd -i build/esp.img ::/EFI
mmd -i build/esp.img ::/EFI/BOOT
mmd -i build/esp.img ::/boot
mcopy -i build/esp.img build/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
mcopy -i build/esp.img build/kernel.elf  ::/boot/kernel.elf

# 2) 用 OVMF 固件 + 该 ESP 启动
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/ovmf_vars.fd
qemu-system-x86_64 -m 256M \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=build/ovmf_vars.fd \
  -drive format=raw,file=build/esp.img \
  -nographic -no-reboot
```

`efi_main.c` 会从第一个找到内核的 SimpleFileSystem 卷加载 ELF、解析符号表中的
`uefi_kernel_entry`（ms_abi 桥接）并跳入内核；该运行时握手已在 OVMF 下实测
（v4.7.1 起，v4.7.9 实测 240/240 项自检到登录提示）。若启动失败，请附上完整的
QEMU 串口日志开 issue。

### 调试模式

```bash
# 构建 debug 内核并用它生成 ISO
make BUILD_TYPE=debug iso

# 启动带调试符号的 QEMU
qemu-system-x86_64 -m 256M -cpu max -cdrom os.iso -s -S

# 在另一个终端连接 GDB（debug 内核在 build/debug/kernel.elf）
x86_64-elf-gdb build/debug/kernel.elf \
  -ex "target remote localhost:1234" \
  -ex "break kmain" \
  -ex "continue"
```

---

## 架构概览

```
AuroraOS
├── kernel/           # 内核源码（83 个 C 文件，82 个头文件，2 个汇编；不含生成的 embedded_files.c / ext2_image.c）
│   ├── entry.S       # Multiboot1 入口 + 32→64 位模式自切换
│   ├── mem.c/h       # 伙伴系统物理页分配器 + Slab 内核堆
│   ├── pagetable.c/h # x86_64 四级页表 + COW 写时复制
│   ├── sched.c/h     # vruntime 公平调度器（红黑树就绪队列）+ 进程树 + 五状态机
│   ├── syscall.c/h   # 200 个 dispatch case（192 唯一编号）+ 6 参数 ABI
│   ├── sysv_ipc.c/h  # System V IPC（共享内存/信号量/消息队列）
│   ├── swap.c/h      # swap 换页子系统
│   ├── signal.c/h    # 信号：18 种宏 + 用户态 handler + sigreturn
│   ├── vfs.c/h       # VFS 层 + dentry 缓存 + LRU 驱逐
│   ├── console.c/h   # VGA 文本模式 + ANSI + 行编辑
│   ├── keyboard.c    # PS/2 键盘驱动 + E0 键处理
│   ├── selftest.c    # 内核自测试（v4.8.0 参考：BIOS 单核 278 / BIOS 4 核 280 / UEFI 单核 279 / UEFI 4 核 281 项断言，以启动横幅与 `make doc-check` 为准）
│   ├── acpi.c/h      # ACPI 表解析 + DSDT _S5 关机支持（v4.2.7）
│   ├── kgdb.c/h      # KGDB 内核调试器 + GDB RSP 目标端（v4.8.0：COM2 接真实 gdb，断点/单步/continue）
│   ├── ps2_mouse.c   # PS/2 辅助口鼠标驱动（IRQ12，v4.8.0）
│   ├── gui_input.c   # GUI 输入汇聚：PS/2 锁存 + USB HID 事件队列 -> compositor（v4.8.0）
│   ├── tz.c/h        # 时区：自研 TZif v1/v2 + POSIX-TZ 解析，/etc/localtime（v4.8.0）
│   ├── mb2_modules.c/h # Multiboot2 module 捕获 + "squashfs0" 块设备注册（v4.8.0）
│   ├── usb/          # USB 子系统（xHCI 驱动 + USB 核心 + HID）（v4.2.7）
│   └── include/      # 公共头文件（user_access.h 等）
├── arch/              # 架构相关代码（仅 x86_64 参与构建）
│   ├── x86_64/        # x86_64 架构汇编（11 个文件）
│   ├── riscv64/       # RISC-V 64 占位骨架（不可构建/不可运行）
│   ├── aarch64/       # ARM64 占位骨架（不可构建/不可运行）
│   └── loongarch64/   # LoongArch 占位骨架（不可构建/不可运行）
├── userspace/        # 用户态程序
├── user/             # 静态测试程序
├── modules/          # 可加载内核模块（modules/mod_hello.c）
├── tools/            # 辅助工具（模块签名等）
├── boot/             # 自研 UEFI loader（efi_main.c/uefi.h/uefi.lds + sb_*.c 签名模块，实验性：make uefi，已在 OVMF 下启动）
├── build/            # 构建产物目录（debug 在 build/debug）
├── iso/              # ISO 暂存目录（make clean 会清理）
├── docs/             # 设计文档 + API 文档 + 调试报告
├── scripts/          # 构建辅助脚本
└── Makefile          # 构建系统
```

详细架构说明见 [docs/architecture.md](docs/architecture.md)。

---

## 核心特性

### 内存管理
- **伙伴系统**: MAX_ORDER=10，管理 256 MiB 物理内存
- **Slab 分配器**: 8 个大小类（32B–4096B），小对象高效复用
- **E820 解析**: 支持 Multiboot1 和 Multiboot2 内存信息
- **COW**: 写时复制页面克隆，按需分配
- **ASLR**: 栈地址空间布局随机化（ChaCha20 CSPRNG） /* FIXED (v4.2.9): DOC-ASLR-PRNG */

### 进程管理
- **五状态模型**: RUNNING → READY → BLOCKED → ZOMBIE → DEAD
- **vruntime 公平调度器**: 最小 vruntime 优先（红黑树就绪队列）+ 优先级加权 /* FIXED (v4.5.0): DOC-SCHED — 代码实现是 min-vruntime 优先，不是 CFS/EEVDF */
- **进程树**: 父子进程链表 + init 收养孤儿
- **阻塞 waitpid**: 真正阻塞等待，子进程退出时唤醒父进程
- **Fork**: COW 页面克隆 + 完整寄存器状态复制
- **SMP 支持**: 多核启动与 AP 上线（2/8 核实测）；v4.7.5 起为**真实 per-CPU 调度**：每个在线 CPU 拥有自己的运行队列（vruntime 红黑树）、idle 任务、内核栈/TSS.RSP0 与调度循环；`create_task` 按在线 CPU 分散放置，`task_wakeup` 用 IPI_RESCHED 唤醒属主 CPU，CPU 即将空闲时 pull 式窃取（只窃未在执行的 READY 任务、保留源 CPU 至少一个任务），`current` 为 GS 相对 per-CPU 变量。v4.10.1 修掉 exec 首帧竞态（新任务在帧改写完成前被发布，多核下可能把目标 CPU 永久卡在 `user_trampoline` 的 `hlt` 循环里）。局限：运行中任务无 stop-the-world 迁移、无 NUMA、无 RT 类（见 docs/archive/completion_status.md #6）
- **系统调用延迟**: `schedule()` 的"不把 CPU 让给 idle"捷径在 `-smp 1/2/4/8` 上都生效（v4.10.1 修掉 v4.10.0 引入的单核回归）；实测 `getpid` ≈190 cycles/次、`mstress pipe 300` < 0.15 s，回归门禁 `scripts/verify_p01_latency.py`（KVM，四个核数各启动一次真实 QEMU）

### 系统调用（200 个 dispatch case / 192 个唯一编号（8 个同号别名；7 个编号与 Linux 同名不同号：34/46/47/257/319/320/325，见 docs/api.md））

| 类别 | 系统调用 |
|------|----------|
| I/O | `read`, `write`, `open`, `close`, `fstat`, `lseek`, `getdents`, `readv`, `writev`, `getdents64`, `pread64`, `pwrite64`, `sendfile` |
| 进程 | `fork`, `execve`, `exit`, `getpid`, `waitpid`, `clone`, `vfork` |
| 内存 | `mmap`, `mprotect`, `munmap`, `brk`, `sbrk`, `madvise`, `mremap`, `mincore` |
| 信号 | `kill`, `sigaction`, `sigreturn`, `sigprocmask`, `tgkill`, `sigaltstack` |
| 管道 | `pipe`, `pipe2` |
| 文件描述符 | `dup`, `dup2`, `fcntl`, `select`, `poll`, `epoll_create/ctl/wait`, `ppoll`, `pselect6` |
| 文件系统 | `mkdir`, `rmdir`, `unlink`, `rename`, `chmod`, `stat`, `link`, `mknod`, `symlink`, `readlink`, `*at` 系列, `truncate`, `statfs` |
| 网络 | `socket`, `bind`, `connect`, `listen`, `accept`, `send`, `recv`, `sendto`, `recvfrom`, `shutdown`, `getsockname`, `socketpair`, `getpeername` |
| IPC | `shmget`, `shmat`, `shmdt`, `shmctl`, `semget`, `semop`, `semctl`, `msgget`, `msgsnd`, `msgrcv`, `msgctl` |
| 时间 | `gettimeofday`, `nanosleep`, `times`, `clock_gettime`, `clock_getres` |
| 设备控制 | `ioctl` |
| 电源管理 | `acpi_shutdown`, `acpi_reboot` |

详见 [docs/api.md](docs/api.md)。

### 文件系统
- **VFS 层**: 统一文件系统接口，dentry 缓存 + LRU 回收
- **RamFS**: 内存文件系统（读/写/创建/目录操作）
- **EXT2**: 持久化文件系统（读/写/遍历 + create/mkdir/unlink/rmdir + 日志 + fsck）；v4.8.0 起支持 `root=ext2` **磁盘根**：`make disk` 生成 `build/disk.img`（确定性、`e2fsck -fn` 干净），`make iso KCMDLINE="root=ext2"` + `-drive if=virtio` 启动时 `/` 直接挂 ext2（磁盘根跳过 journal/fsck 并在日志中说明）
- **devtmpfs**: 设备文件系统（受 CoolPotOS 启发）
  - `/dev/null` - 数据黑洞
  - `/dev/zero` - 零字节源
  - `/dev/console` - 系统控制台
  - `/dev/tty` - 当前终端
  - `/dev/random` - 硬件随机数（RDRAND，阻塞）
  - `/dev/urandom` - 硬件随机数（RDRAND，非阻塞）
  /* FIXED (v4.5.0): DOC-DEV-USB — /dev/usb/kbd0 与 /dev/usb/mouse0 设备节点自
  * v4.3.2 起由 devtmpfs 创建；自 v4.5.0 起 read 从 HID 事件队列取数（hid_poll
  * 在空闲循环轮询 xHCI 事件环），此前 read 恒返回 0 */
- **procfs**: 虚拟文件系统（受 CoolPotOS 启发）
  - `/proc/cpuinfo` - CPU 信息
  - `/proc/meminfo` - 内存统计
  - `/proc/uptime` - 系统运行时间
  - `/proc/version` - 内核版本
  - `/proc/mounts` - 挂载点信息
  - `/proc/interrupts` - IRQ 向量计数
  - `/proc/filesystems` - 支持的文件系统类型
  - `/proc/cmdline` - 内核命令行参数
  - `/proc/kmsg` - 内核日志环形缓冲区
  - `/proc/self/stat` - 当前进程状态
  - `/proc/self/maps` - 当前进程内存映射
  - `/proc/self/cmdline` - 当前进程命令行
  - `/proc/ps` - 进程表快照（v4.8.0，用户态 `ps` 命令的数据源）
  - `/proc/efi` - UEFI 运行期服务状态（v4.8.0 S9：`mode=virtual|physical|off`、
    `regions=<n>`、`set_virtual=0x<status>`、`table=0x<addr> revision=<maj>.<min>`；
    BIOS 下 `mode=off`）
  - `/proc/selftest` - 自检结果记录
- **管道**: 匿名管道，环形缓冲区（4096 字节）

### 网络栈
- **TCP/IP 协议栈（自研实现）**: ARP/IPv4/ICMP(含 ping)/UDP/TCP + NewReno 拥塞控制；TCP 为动态连接池、固定缓冲的简化实现（SACK 仅接收侧解析并通告，发送侧选择性重传未实现）；DHCP（DISCOVER→OFFER→REQUEST→ACK）与 TCP/UDP echo（guest 端口 7）已在 QEMU virtio-net 下用宿主客户端端到端实测（KVM/TCG），真实物理网卡未验证
  - ARP（地址解析协议）
  - IPv4（互联网协议）
  - IPv6（v4.8.0 S3：真实收包/本地投递 + ICMPv6 Echo（伪首部校验和自研）+ 内核 shell `ping6 ::1` 环回往返）
  - ICMP（互联网控制消息协议，含 ping 支持）
  - UDP（用户数据报协议）
  - TCP（传输控制协议，含 listen/accept 服务器端支持）
- **Socket API**: 11 个 Berkeley 风格 socket 系统调用
- **VirtIO 网络驱动**: 支持 QEMU VirtIO 网络设备

### 信号 <!-- FIXED (v4.3.1): DOC-HONEST -->
- **信号类型**: 18 种信号宏定义（SIGINT/SIGKILL/SIGSEGV/SIGTERM/SIGCHLD 等） /* FIXED (v4.5.0): DOC-SIGNAL */
- **用户态 handler**: sigframe 压栈 + 跳板代码 + sigreturn 恢复
- **默认动作**: 终止/忽略

### 安全机制
- **ASLR（用户态）**: 栈顶 + mmap 基址 + PIE 装载基址随机化（ChaCha20 CSPRNG，已接入 sys_exec/sys_mmap/PIE 路径）。**KASLR（内核）已实现**：PIE 链接 + `entry.S` 自重定位（`.rela.dyn`，随机 2 MiB 对齐 slide），启动日志打印真实 slide / runtime base / 重定位条数，`kaslr_selftest` 复核（v4.8.0 L1）。**熵有限，如实声明**：slide 候选最多 64 个 2 MiB slot（即 ≤6 bit，`entry.S` 的 slots 上限；RDRAND 只采一次、失败不重试），它只抬高定位内核的门槛，不构成针对本地信息泄露或侧信道的防护
- **Stack Protector**: 栈溢出保护（canary 检查）
- **SMAP/SMEP**: 按 CPUID 能力启用（CR4.SMEP/SMAP，STAC/CLAC 经 user_access.h 集中管理）；QEMU 需 `-cpu max` 才能暴露这些特性，否则按能力降级（不会假装启用）
- **seccomp**: 经典 BPF 解释器 + `prctl(PR_SET_SECCOMP)` 安装路径；位图 384 位 + BPF 两级强制，边界比较已改为 64 位（v4.6.0，修复 32 位回绕）；仅对已安装过滤器的任务生效，无 TSYNC/多线程继承模型
- **Capability**: 满能力仅 init 进程持有；其余进程从 0 能力起步，fork/exec 不继承。`kill/setuid/setgid/chown` 按 uid 与能力位强制；fd 表用六类标签（FILE/CAP/CONSOLE/UNIX/UDP/TCP）区分，禁止把标签当指针解引用（v4.6.0）
- **内核模块签名**: ECDSA P-256 (secp256r1) 验证路径真实（自研大数/椭圆曲线 + RFC 6979 向量），`-DMODULE_SIGN_CHECK` 默认编译进内核。v4.8.0 起不再使用开发公钥 `0xDEADBEEF...`：`tools/keys/module_signing_key.hex` 是用自研 `tools/module_sign.py` 生成的**发布测试密钥**（私钥在仓库里、没有安全性，仅用于演示完整链路），内核嵌入其公钥头 `tools/keys/module_pubkey.h`；默认构建会把签名后的 `/mod_hello.ko` 嵌进镜像，`mod load /mod_hello.ko` 实测成功，未签名/篡改模块仍然 fail-closed。**演示性质（v4.14.0 复核）**：仓库内的私钥是公开测试材料，任何拿到仓库的人都能签出被内核接受的模块——因此这里的 fail-closed 只验证链路完整性，**不构成对恶意模块的信任边界**。生产部署必须换入不在仓库中的密钥对（`tools/module_sign.py gen-key` + `emit-header` 两个子命令，或 `make module-rotate`）并重新构建镜像；发布说明也应显著标注“模块签名链路为演示，非信任链”。
- **整数溢出保护**: 关键内存分配路径溢出检查
- **NULL 指针保护**: 系统调用关键路径 NULL 检查

### 性能监控
- **性能计数器**: 上下文切换、系统调用、缺页、COW、IRQ 等指标；/* FIXED (v4.5.1): DOC-PERF-PCPU — 计数器按 CPU 本地槽位累积（普通自增、零锁竞争），读取时聚合 */
- **IRQ 追踪**: 256 向量中断计数器（受 CoolPotOS /proc/interrupts 启发）
- **TSC 校准**: 基于 PIT 的高精度时间戳计数器校准
- **内核日志环形缓冲**: 持久化日志存储，支持 /proc/kmsg 导出

### 内核模块系统
- **ELF 可重定位模块加载**: 支持 `.ko` 文件动态加载
- **符号解析**: 内核符号表 + 模块间符号引用
- **x86_64 重定位**: R_X86_64_64/PC32/32/32S/RELATIVE（v4.8.0 修正了 8 字节硬编码上界拒绝合法 4 字节 PLT32、STB_LOCAL 段符号解析成 0 两个真实 bug）
- **模块签名**: ECDSA P-256 验证路径（`module_sign.c`），编译时 `-DMODULE_SIGN_CHECK` 启用；v4.8.0 起内核嵌入发布测试公钥（`tools/keys/module_pubkey.h`），镜像自带签名后的 `/mod_hello.ko`，`mod load /mod_hello.ko` 实测成功；未签名/篡改模块 fail-closed
- **模块卸载**: 基于引用计数的安全卸载（`mod unload`）
- **模块导出**: 内核符号导出与查找（`module_register_symbol` / `module_lookup_symbol`）
- **示例模块**: `modules/mod_hello.c`，`make modules` 构建 + 签名（`build/modules/mod_hello.ko`），默认 `make`/`make iso` 会把它嵌入镜像；`make check-module-key` 校验密钥一致性

### GUI / 窗口系统（v4.2.6 起；v4.8.0 输入接线）
- **GOP 帧缓冲 + DRM 合成器**: 真实 back buffer + 窗口树（z-order）+ cursor 位图 +
  render/swap；内核 shell `gui` 命令在 UEFI/GOP 路径打开两个演示窗口
- **鼠标/按键输入**: PS/2 辅助口鼠标（IRQ12 三字节包、9 位有符号增量、按键锁存）与
  USB HID 鼠标事件队列统一汇聚到 `drm_input_handle_mouse_move/button()`：光标跟随、
  点击提升并聚焦窗口、Alt+Tab 切换焦点；验收见 `scripts/verify_s1_gui_mouse.sh`
  （QMP 注入 + screendump 光标位图定位 + 焦点日志）
- **限制**: 仅 GOP 帧缓冲直写（无 GPU 加速）、无 GUI 应用生态；BIOS/GRUB 路径无
  framebuffer，`gui` 会如实报错

### 时间与时区（v4.8.0 S7）
- **时间源**: UEFI 运行期服务 `GetTime`（UEFI loader 路径）或 CMOS RTC，统一成 UTC epoch
- **时区**: 自研 TZif v1/v2 与 POSIX-TZ 解析（`kernel/tz.c`），`/etc/localtime` 由
  `scripts/gen_localtime.py` 生成真实 TZif v2（Asia/Shanghai，POSIX 尾部 `CST-8`）并
  在 fs_init 时落到根文件系统；`date` 输出 `... CST (UTC+08:00)`，`date -u` 输出
  `... UTC`；`/etc/localtime` 缺失时如实回退 UTC

### USB 子系统（v4.2.7 新增）
- **xHCI 驱动**: USB 3.x 主机控制器初始化、设备槽位管理、端点配置
- **USB 核心**: 设备枚举、描述符解析、设备列表管理
- **HID 驱动**: 人机接口设备（键盘/鼠标）支持
- **热插拔**: 端口状态变更检测，设备连接/断开事件处理
- **DMA 分配器**: DMA 安全内存分配，确保物理连续性和 identity mapping

### ACPI 电源管理（v4.2.7 新增）
- **ACPI 表解析**: RSDP/XSDT 表定位，MADT/HPET/FADT 解析
- **DSDT \_S5 解析**: 提取 SLP_TYP 值，支持 ACPI 关机和重启
- **电源管理 syscall**: SYS_ACPI_SHUTDOWN(319) 和 SYS_ACPI_REBOOT(320)

### 内核调试（v4.2.7 起，v4.8.0 接真实 gdb）
- **KGDB 远程调试**: 内核命令行带 `kgdb`/`kgdb=1` 时，GDB RSP 目标端在**第二个串口
  COM2(0x2F8)** 就绪（QEMU 用第二个 `-serial` 接线；COM1 仍是普通控制台，零回归），
  宿主机 `gdb`（15.x 实测）可 `target remote` 后下软件断点、`stepi` 单步、`continue`、
  detach；迟到 attach/Ctrl-C 也可用。RSP 实现细节见 `kernel/kgdb.c`（legacy amd64
  `g` 包 164 字节、#BP IST 帧、#DB 帧恢复等 v4.8.0 修复）
- **断点引擎**: INT3 软件断点设置/清除，RFLAGS.TF 单步
- **寄存器转储**: 完整 x86_64 寄存器状态查看；符号表地址→函数名与栈回溯
- **内核内文本调试器**: 异常处理路径进入的 `kgdb>` 命令行（历史功能，保留）
- 验收脚本：`scripts/verify_s2_kgdb.sh`（真实 gdb 15.1 批量 transcript + 25 项断言）

### 终端与 Shell
- **VGA 文本模式**: 80×25 彩色字符
- **ANSI 转义序列**: SGR 颜色 + 光标控制 + 清屏
- **行编辑**: 光标移动、插入/删除、Home/End
- **历史记录**: 32 条环形缓冲区，上下箭头导航
- **Tab 补全**: 命令名和文件名自动补全
- **主题系统**: 3 种模式（Dark/Light/High Contrast）
- **无障碍**: 高对比度模式、减少动画

---

## 1.0 差距清单（S1–S10）完成情况

`docs/ROADMAP.md` 的 10 项 S 级差距（"实现了但没接线/文档口径漂移"）
已在 v4.8.0 全部落地。每项都有**可复跑的验收脚本** + **真实 QEMU 启动日志/截图/
gdb transcript** 证据（`docs/evidence/S*.md`），不是只改文档声称：

| 项 | 内容 | 可复跑验收 | 结果 |
|----|------|-----------|------|
| S1 | GUI 鼠标接线：PS/2（IRQ12）+ USB HID 事件队列 → 光标/点击聚焦 | `scripts/verify_s1_gui_mouse.sh` | PASS（QMP 注入 + screendump 光标位图定位；点击焦点/z-order 日志与像素双证；自检 +2） |
| S2 | KGDB RSP 接线：COM2 上的 GDB 远程调试 | `scripts/verify_s2_kgdb.sh` | PASS（真实 gdb 15.1：断点/stepi/continue/detach + 迟到 attach；25 项断言；自检 +9） |
| S3 | IPv6 收包接线：`ipv6_recv()` + ICMPv6 Echo + `ping6` | `scripts/verify_s3_ipv6.sh` | PASS（`ping6 ::1` 4/4 回包；独立校验和向量 + 注入包真实 TX 计数；自检 +8） |
| S4 | 模块投递：发布测试密钥签名、镜像自带 `/mod_hello.ko` | `scripts/verify_s4_modules.sh` | PASS（`mod load /mod_hello.ko` 成功、`mod list` LIVE；未签名/篡改 fail-closed；自检 +8） |
| S5 | ext2 根：`disk.img` + `root=ext2` | `scripts/verify_s5_ext2_root.sh` | PASS（`fs: ext2 mounted from vda` + /etc/hostname 可读；默认 ramfs 不回归；自检 +1 SKIP/4 断言） |
| S6 | squashfs：`.sqfs` 镜像 + `squashfs0` 块设备注册 + 挂载读取 | `scripts/verify_s6_squashfs.sh` | PASS（MB2 module 投递、`/squashfs` 双文件字节一致；UEFI 如实 skip；自检 +3/+1） |
| S7 | 时区：`date`/`date -u` 区分、`/etc/localtime`、TZ 标识 | `scripts/verify_s7_timezone.sh` | PASS（CMOS 与 EFI GetTime 两条路径；本地/UTC 差 08:00；自检 +5） |
| S8 | 文档口径：`make doc-check` 从构建产物反查比对 | `make doc-check` | PASS（4 种启动配置真实横幅 + TAB 枚举命令表 + `embedded_files.c` + `/proc/efi`/`ping6`/root=ext2/squashfs 实时探测） |
| S9 | `/proc/efi`：运行期服务状态用户态可查 | `scripts/verify_s9_proc_efi.sh` | PASS（BIOS `mode=off`；UEFI `mode=virtual regions=4 set_virtual=0x0`；用户态 cat 可读；自检 +5） |
| S10 | 两套 shell 命令对齐 | `scripts/verify_s10_ushell.sh` | PASS（用户态 shell 32 命令、11/11 必需命令真实往返；内核 shell 50 命令）。v4.9.2 修掉 `-smp 1` 下收不到输入的 P0 缺陷：COM1 接收中断（IRQ4）把终端输入从"只有 idle 任务轮询"中解放出来，单核调度捷径加轮询预算，脚本维持 `-smp 1` 不复掩盖问题 |

批量复跑（在 WSL 构建环境内，`AURORA_ACCEL=kvm` 可加速；默认 TCG）：

```bash
make WERROR=1 && make uefi && make sqfs && make disk && make iso
# 注意：构建整体串行（Makefile 顶部无先决条件的 .NOTPARALLEL:），-j8 不会加速
for s in scripts/verify_s*.sh; do bash "$s" || echo "FAILED: $s"; done
python3 scripts/verify_p01_latency.py   # P0-1 延迟门禁（-smp 1/2/4/8，需 KVM）
make doc-check
```

README 中会被 `make doc-check` 反查的机器可读数字（**改代码/加断言后必须同步**，
否则门禁失败；这是 S8 的目的）：

<!-- DOC-NUMBERS: checked by `make doc-check`; each value must equal the build artifact -->
bios_smp1=324
bios_smp4=326
uefi_smp1=325
uefi_smp4=327
kernel_shell_cmds=50
ushell_cmds=32
kernel_version=v4.15.0
embedded_mod_hello=yes
proc_efi=yes
ipv6_loopback=yes
squashfs=yes
ext2_root=yes
<!-- /DOC-NUMBERS -->

---

## Shell 命令参考

<!-- FIXED (v4.9.3): DOC-CMDCOUNT — 本节与 S10 行原本写 "45 个命令条目 / 唯一 43 个"，
     而 kernel/shell.c 的 cmd_table 实际是 50 条（含 la/ll 两个别名，唯一命令 48 条）；
     README 上方的 DOC-NUMBERS 机器块（kernel_shell_cmds=50）本来就是对的。 -->
> **注意**: 内核 Shell（`kernel/shell.c`）的 `cmd_table` 内置 **50 个命令条目**
> （含 `la`/`ll` 两个 `ls` 别名，实际唯一命令 48 个；v4.7.11 新增 `poweroff`/`reboot`，
> v4.8.0 S3 新增 `ping6`）。用户空间 Shell（`userspace/shell.c`，v4.8.0 重写为
> 表驱动）是独立的用户态程序（内核 shell 里 `exec /shell` 启动，`exit` 返回），
> `help` 与命令分派同表驱动、共 **32 条命令**，全部基于 libc 包装的系统调用实现：
> `help`, `echo`, `exec`, `hello`, `fork`, `bg`, `ps`, `getpid`, `exit`, `clear`,
> `ls`, `cat`, `pwd`, `cd`, `mkdir`, `rmdir`, `rm`, `touch`, `cp`, `mv`, `uname`,
> `date`, `mem`, `sysinfo`, `kill`, `head`, `wc`, `df`, `free` 等
> （`ls/cat/cp/mv/rm/mkdir/ps/kill/df/free/uname` 全部可用，v4.8.0 S10 验收见
> `scripts/verify_s10_ushell.sh`）。

| 类别 | 命令 | 功能 |
|------|------|------|
| 系统信息 | `help` | 显示帮助 |
| | `about` | 关于 AuroraOS |
| | `sysinfo` | 系统仪表盘 |
| | `uname` | 系统信息 |
| | `uptime` | 系统运行时间 |
| | `date [-u]` | 显示日期时间（v4.8.0：本地时区带 TZ 标识，`-u` 显示 UTC） |
| | `free` | 内存使用情况 |
| | `df` | 磁盘空间使用 |
| | `clear` | 清屏 |
| | `welcome` | 显示欢迎界面 |
| | `poweroff` | 关机（UEFI `ResetSystem`，否则 ACPI S5 回退；v4.7.11） |
| | `reboot` | 重启（UEFI `ResetSystem`，否则 FADT reset；v4.7.11） |
| 进程管理 | `ps` | 进程列表 |
| | `exec <prog>` | 执行程序 |
| | `wait` | 等待子进程 |
| | `kill <pid>` | 发送信号 |
| | `exit` | 退出 Shell |
| 文件系统 | `ls` / `ll` / `la` | 文件列表 |
| | `cat <file>` | 查看文件内容 |
| | `echo <text>` | 打印文本 |
| | `touch <file>` | 创建空文件 |
| | `rm <file>` | 删除文件 |
| | `cp <src> <dst>` | 复制文件 |
| | `pwd` | 当前工作目录 |
| | `cd <dir>` | 切换目录 |
| | `mkdir <dir>` | 创建目录 |
| | `wc <file>` | 行/词/字符计数 |
| | `head [-N] <file>` | 查看文件头部（v4.7.3 起支持 `-N`/`-n N`） |
| | `tail [-N] <file>` | 查看文件尾部（v4.7.3 起支持 `-N`/`-n N`） |
| 内存 | `mem` | 内存使用情况 |
| 调试 | `perf` | 性能统计 |
| | `mod list/load/unload` | 模块管理（v4.8.0：镜像自带签名 `/mod_hello.ko` 可加载） |
| | `env` | 环境变量 |
| | `which` | 命令定位 |
| 网络 | `ping <host>` | ICMP Echo（v4.7.0 起） |
| | `ping6 ::1` | ICMPv6 Echo（v4.8.0 S3，环回实测 4/4 回包） |
| 实验性 | `gui` | 启动图形界面合成器（v4.8.0：鼠标跟随/点击聚焦窗口；无 GOP 时如实报错） |
| | `autotest` | 回放命令历史作为自动化测试 |
| 个性化 | `theme [dark\|light\|hc]` | 切换主题 |
| | `a11y [hc\|motion]` | 无障碍设置 |
| | `history` | 命令历史 |
| | `lock` | 锁屏 |

---

## 常见问题 (FAQ)

### Q: 构建失败，提示 `x86_64-elf-gcc: command not found`
A: 需要安装交叉编译器。运行 `which x86_64-elf-gcc` 检查。如果未安装，参考[环境要求](#环境要求)中的安装方法。

### Q: macOS 上 `grub-mkrescue` 失败
A: macOS **不是受支持的构建环境**（未验证；原 macOS CI 作业已删除）。请在 Ubuntu 或 WSL2 中构建与验证。

### Q: QEMU 启动后显示黑屏
A: 检查 QEMU 版本（`qemu-system-x86_64 --version`），确保 >= 6.0。尝试添加 `-vga std` 参数。

### Q: 如何在实体机上运行？
A: 将 `os.iso` 写入 U 盘：
```bash
sudo dd if=os.iso of=/dev/sdX bs=4M status=progress
```
**注意**: `os.iso` 支持传统 BIOS 和 UEFI 固件启动，两种方式都由 GRUB 加载
multiboot2 内核；UEFI 路径已在 OVMF 下实测通过（内核自检通过并进入 Shell）。
v4.14.0 起 grub.cfg 的 EFI 分支会加载 `all_video` 并按 GOP 支持的模式设置
`gfxmode`/`gfxpayload=keep`，同时先启用 COM1 串口；固件没有可用视频模式时
gfxterm 初始化失败但 console/serial 仍保留，内核自检可继续在串口完成。
项目另有一个自研 UEFI loader（`boot/efi_main.c`，产物 `build/BOOTX64.EFI`，
`make uefi` 构建）：v4.7.1 起已在 OVMF + FAT ESP 下真实启动到内核登录界面，
2026-10-30 的第三方验证（beifen11）再次独立复现（自检 206/206，为当时的数字；
v4.7.9 实测 240/240）。它不是 ISO 的
默认启动方式（ISO 走 GRUB→multiboot2），但已是可用的第二条路径；构建与 OVMF
手动测试方法见 [UEFI 应用（实验）](#uefi-应用实验)。

### Q: 如何添加新的系统调用？
A: 1) 在 `kernel/include/syscall_numbers.h` 中添加编号（192 个 `SYS_*` 编号全部集中在这里，`kernel/syscall.h` 只是分发接口）；2) 在 `kernel/syscall.c` 中实现处理函数；3) 在 `handle_syscall` 的 switch 中添加 case。

### Q: 如何添加新的文件系统？
A: 实现 `struct super_block_operations` 和 `struct inode_operations` 接口，在 `kernel/fs.c` 中注册。

### Q: 如何查看调试日志？
A: 用 `make BUILD_TYPE=debug iso` 构建 debug ISO（只跑 `make debug` 不会更新 `os.iso`）。日志级别可通过 `log_set_level(LOG_LEVEL_*)` 控制。

---

## 项目结构

```
```
AuroraOS/
├── kernel/              # 内核源码
│   ├── include/         # 公共头文件（theme, errno, portio, log, user_access 等）
│   ├── usb/             # USB 子系统（xhci.c, usb.c, hid.c, xhci_dma.h）
│   ├── *.c, *.h         # 核心模块（83 个 C 文件 + 82 个头文件）
│   └── *.S              # 汇编文件（entry.S, irq_handler.S）
├── arch/                 # 架构相关（仅 x86_64 参与构建；其余为占位骨架）
│   ├── x86_64/           # x86_64 架构汇编（11 个文件）
│   ├── riscv64/           # RISC-V 64 架构（boot.S, context.S, pagetable.h, sbi.h）
│   ├── aarch64/           # ARM64 占位骨架（不可构建/不可运行）
│   └── loongarch64/       # LoongArch 占位骨架（不可构建/不可运行）
├── userspace/            # 用户态程序
│   ├── libc.c            # 自研 libc
│   ├── shell.c           # 用户态 Shell
│   ├── hello.c           # 测试程序
│   ├── ld-so/            # 用户态动态链接器
│   └── Makefile          # 用户态构建
├── user/                  # 静态测试程序
├── modules/               # 可加载内核模块（mod_hello.c + Makefile.template）
├── tools/                 # 辅助工具（module_sign.py 离线签名/验签）
├── boot/                  # 自研 UEFI loader（实验性，make uefi）
├── build/                 # 构建产物（debug 在 build/debug）
├── iso/                   # ISO 暂存（make clean 清理）
├── docs/                 # 文档
│   ├── architecture.md   # 架构设计 + 图示 + 关键设计决策（附录 A/B）
│   ├── api.md            # 系统调用 API 文档
│   ├── configuration.md  # 构建/模块/测试配置手册
│   ├── developer_guide.md # 开发者指南
│   ├── modules.md        # 模块功能说明
│   ├── user_manual.md    # 用户手册
│   ├── ROADMAP.md        # 路线图 + 1.0 差距清单（附录）
│   ├── evidence/         # 验收证据（ACCEPTANCE-LOG / S-SERIES / M-SERIES / 性能与基线）
│   ├── release-notes/    # 各版本说明（v4.1.6 / v4.1.7 / v4.8.0 / v4.9.3）
│   └── archive/          # 历史快照（v2.5–v4.6 的审查/调研/调试记录）+ 修复报告索引
├── scripts/              # 构建辅助脚本
│   ├── wsl-setup.sh      # WSL 环境安装
│   ├── embed_binary.py   # 二进制文件嵌入
│   ├── clean_generated.sh # 清理本地产物（拒绝删除 tracked 文件）
│   ├── audit_changelog.sh # 版本/CHANGELOG 一致性门禁
│   └── run_qemu_test.py  # QEMU 自动化测试
├── .github/workflows/    # CI/CD（build/release/daily-build + checkstyle.sh）
├── Dockerfile            # 可复现构建环境（基础镜像/包快照可用 ARG 固定）
├── Makefile              # 构建系统
├── linker.ld             # 链接脚本
├── README.md             # 本文件
├── CHANGELOG.md          # 版本更新日志
├── CONTRIBUTING.md       # 贡献指南
├── LIMITATIONS.md        # 限制说明
└── LICENSE               # MIT 许可证
```

---

## 测试

### 内核自测试

内核内置自测试框架（`kernel/selftest.c`），在启动时自动运行。**断言数量以内核自己
打印的收尾行为准**，v4.8.0 参考运行：BIOS/GRUB 单核 **278** 项、BIOS `-smp 4`
**280** 项、UEFI loader 单核 **279** 项、UEFI loader `-smp 4` **281** 项（多核启动
再加 2 项 SMP stress 断言；缓存容量 384，记录不完整时内核不会打印 "All Tests Passed"）。
其中 UEFI `-smp 4` 路径受已知 TLB-flush 抖动影响（偶发 boot 停在 flush 重试环，
见 LIMITATIONS.md 的 SMP/TLB 一节），**不作为文档门禁**；`make doc-check`（S8）真实
启动并反查的是稳定路径：BIOS smp1/smp4 与 UEFI smp1（UEFI smp4 只采集/提示）。
文档漂移即失败：

```
======== Kernel Self-Test ========
--- Buddy Allocator Tests ---
  [PASS] alloc_page/free_page single page
  [PASS] stress alloc: N pages, all freed
  [PASS] re-alloc after stress
--- Slab Allocator Tests ---
  [PASS] kmalloc/kfree all size classes
  [PASS] kmalloc(0) handled
--- Page Table Tests ---
  [PASS] get_kernel_cr3
  [PASS] clone_current_pml4 (COW deep copy)
  [PASS] free_pagetable (COW-aware)
--- Scheduler Tests ---
  [PASS] current task exists
  [PASS] create_task
  [PASS] waitpid + exit code collection
--- VFS / RamFS Tests ---
  [PASS] root filesystem mounted
  [PASS] vfs_lookup(/)
  [PASS] vfs_lookup nonexistent returns NULL
--- Pipe Tests ---
  [PASS] sys_pipe create
  [PASS] pipe write + read roundtrip
======== All Tests Passed (278 executed, 278 recorded, 0 failed) ========
```

多核运行（`-smp 2/4/8`）时自检同样全量执行，`executed` 数字以该次启动日志为准
（v4.8.0：BIOS `-smp 4` = 280 项、UEFI `-smp 4` = 281 项；后者受已知 TLB-flush
抖动影响，仅作参考数字，不作发布门禁）；`smp stress` 会把 4 个 worker 放到不同 CPU
上执行并断言至少两个 CPU 真实参与（单核启动时该测试跳过）。

### 逐项验收脚本与证据（v4.8.0）

除内核自检外，1.0 差距清单的每一项都有独立验收脚本与证据文档（真实 QEMU 启动、
串口 transcript、QMP 截图、gdb transcript 等）：

```bash
# 每项一个脚本，打印 "RESULT: PASS (...)" 并只在真实通过时退出 0
ls scripts/verify_s*.sh
docs/evidence/S-SERIES.md   # 实现说明 + 命令 + 证据摘录
```

这些脚本会自己构建所需产物并在私有临时目录里生成 ISO/ESP，不会污染仓库里的
`os.iso`/`iso/`（v4.8.0 修复过旧脚本重写共享 GRUB 菜单导致后续 boot 少 2 项自检的
问题）。

### CI 自动化

GitHub Actions 在每次 push 和 PR 时执行**真实门禁**（不是表演式通过）：

- 代码风格门禁（制表符/混排/头文件守卫为硬失败，行长与命名只报告不失败）
- 汇编逐文件真实汇编、cppcheck 错误数真实判定、自检函数数量下限
- Release + Debug 双构建（各自独立对象目录），`WERROR=1` 零告警构建
- 字节级可复现构建校验；QEMU 启动并等待内核自己的
  `All Tests Passed (N executed, M recorded, 0 failed)` 收尾行；由串口日志生成
  JUnit 报告并校验 0 failure
- 本地另有两道 v4.8.0 门禁可随时复跑：`make doc-check`（从构建产物反查
  README/LIMITATIONS 的断言数/命令数/特性声明/版本号，漂移即失败）与
  `scripts/audit_self_developed.sh`（自研来源审计，排除 build/.wt/.git 等非源码目录）
- 安全公告：CI 已修复为真实门禁，但**不宣称当前全绿**；最近一次本地验证的构建与
  自检结果见 [docs/archive/test_report.md](docs/archive/test_report.md)，以该文档与启动横幅为准

---

## 贡献指南

欢迎贡献！请阅读 [CONTRIBUTING.md](CONTRIBUTING.md) 了解：
- 代码风格规范
- 提交 PR 流程
- 如何添加新功能
- 测试要求

---

## 版本历史

详见 [CHANGELOG.md](CHANGELOG.md)。v4.6.0 的逐条修复记录见
[docs/archive/FIX-REPORTS-INDEX.md](docs/archive/FIX-REPORTS-INDEX.md)。

---

## 设计原则

1. **独立编写**: 代码从零编写，不包含 Linux/BSD/xv6 等任何第三方内核代码；设计理念参考公开教材与规范。血统审计是 [docs/archive/self_development_audit.md](docs/archive/self_development_audit.md) 的 **2026-07 历史快照**，覆盖范围以该文档开头的审计日期/文件清单为准，不代表其后新增文件（网络栈/UEFI/xHCI）也被该次审计覆盖
2. **无外部依赖**: 仅依赖 GCC/LD 交叉编译器 + GRUB2 引导器（行业标准）
3. **模块化**: 清晰的模块边界，头文件接口明确
4. **可测试**: 内置自测试框架，CI 会真实执行构建、自检与 QEMU 启动判定（失败即失败）
5. **可移植性**: 已验证 Linux/Ubuntu 与 WSL2；macOS 未经本仓库验证，不作为受支持平台

---

## 免责声明

**AuroraOS 是一个实验性的业余操作系统项目 (Hobby OS)，旨在用于学习和研究目的。**

- 本软件按"原样"提供，不提供任何形式的明示或暗示担保，包括但不限于适销性、特定用途适用性和非侵权性的担保。
- 在任何情况下，作者或版权持有人均不对因使用本软件而产生的任何索赔、损害或其他责任负责。
- 本操作系统不适用于生产环境、关键任务系统或任何可能造成人身伤害或财产损失的场景。
- 用户应自行承担在虚拟机或物理硬件上运行本操作系统的所有风险。

详细的许可条款请参阅 [LICENSE](LICENSE) 文件。

## 许可证

MIT License — 详见 [LICENSE](LICENSE)

### 随发布 ISO 分发的第三方组件与测试密钥声明（v4.15.0）

- **GRUB2（GPLv3）**：`make iso` 用 `grub-mkrescue` 生成可引导 ISO，因此发布镜像
  内含三个 GRUB 二进制副本（`efi.img` 中的 `BOOTX64.EFI`、`/EFI1/BOOT/BOOTX64.EFI`
  与 `/System/Library/CoreServices/boot.efi`，合计约 630 KB）。项目**源代码**仅
  MIT；随 ISO 分发的 GRUB 按其 **GNU GPLv3** 授权，对应源码以发行版软件包形式提供
  （Ubuntu/Debian：`apt-get source grub2`），上游地址 <https://www.gnu.org/software/grub/>。
  ISO 的 UEFI 启动路径走的是这份 GRUB，**不是**本项目的自研 loader；自研
  `BOOTX64.EFI` 只作为独立构建产物（`make uefi`）发布。
- **UEFI 平台测试密钥（`tools/keys/sb/PK.key`、`KEK.key`、`db.key`）与模块签名
  测试私钥（`tools/keys/module_signing_key.hex`）**：均为仓库内**公开的测试材料，
  等同已泄露**（详见 [tools/keys/README.md](tools/keys/README.md)），仅用于演示
  Secure Boot 变量/签名链路，不构成任何信任边界。正式部署前必须整套换钥
  （`make module-rotate`、`tools/secboot.py gen-platform` 等）并禁止私钥入库。
  发行包内的私钥文件在类 Unix 检出后应 `chmod 600`（`make module-audit` 会对
  过宽的权限告警）。

---

## 致谢

- [OSDev Wiki](https://wiki.osdev.org/) — 操作系统开发知识库
- [Intel® 64 and IA-32 Architectures Software Developer Manuals](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)
- [AMD64 Architecture Programmer's Manual](https://www.amd.com/en/support/tech-docs)

---

*"Simplicity is the ultimate sophistication."* — Leonardo da Vinci
