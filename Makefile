# ================================================================
# AuroraOS Makefile — WSL(Ubuntu) 构建 + QEMU 运行
#
# 【实测构建链】
#   * 编译/链接/QEMU 全部在 WSL(Ubuntu) 内完成：x86_64-elf-gcc（缺省回退
#     gcc/ld）产出 build/kernel.elf（Multiboot2 ELF）。
#   * 引导：GRUB2(multiboot2) + ISO（grub-mkrescue），QEMU 以 -cdrom 启动；
#     Windows 侧不参与编译（MinGW ld 不支持 elf_x86_64）。
#   * 目标平台仅 x86_64 真实可用；arch/ 下 aarch64/riscv64/loongarch64
#     是占位骨架，没有构建目标，见 LIMITATIONS.md。
#
# 【用法】（WSL 内，或 Windows 侧 `wsl make ...`）
#   make                       # release 构建（-O2）
#   make debug                 # debug 构建（-g -O0，独立 build/debug 目录）
#   make BUILD_TYPE=debug iso  # 用 debug 内核生成 ISO
#   make run                   # 构建 ISO 并 QEMU 运行（串口输出）
#   make uefi                  # 实验性 UEFI loader（build/BOOTX64.EFI）
#   make modules               # 样例内核模块（构建 + 签名；镜像内嵌 /mod_hello.ko）
#   make check-module-key      # 校验内嵌模块公钥与 tools/keys/ 的密钥对一致
#   make disk                  # ext2 根磁盘镜像（build/disk.img，S5）
#   make iso KCMDLINE="root=ext2"  # 带内核命令行生成 ISO（S5）
#   make clean / distclean     # 清理构建产物
# ================================================================

# ---------- 工具链（WSL 内）：优先 x86_64-elf 交叉编译器 ----------
CC      := $(or $(shell which x86_64-elf-gcc 2>/dev/null), gcc)
# Host compiler for build-time helpers (scripts/fixed_time.c -> fixed_time.so).
# Never used for AuroraOS code; x86_64-elf-gcc cannot build a host shared lib.
HOST_CC := $(or $(shell which gcc 2>/dev/null), cc)
LD      := $(or $(shell which x86_64-elf-ld  2>/dev/null), ld)
OBJCOPY := $(or $(shell which x86_64-elf-objcopy 2>/dev/null), objcopy)

QEMU := $(or $(shell which qemu-system-x86_64 2>/dev/null), /usr/bin/qemu-system-x86_64)

SRCDIR   := kernel
ARCH     ?= x86_64

# Recursive assignment: BUILDDIR is selected below by BUILD_TYPE, after the
# CFLAGS block (FIXED v4.6.0: separate debug/release object trees).
KERNEL = $(BUILDDIR)/kernel.elf

# M10：整个构建必须串行（P3 修正注释，v4.14.0）。
#
# 实测（2026-11-14）：同一份源码
#   make clean && make -j1  -> 启动正常，300 项自检全过；
#   make clean && make -j8  -> 启动停在 logo 之后，串口刷出 2 MiB 页表项
#                              的十六进制 dump（可重复，非偶发）。
# 说明并行构建存在竞态，产出的 kernel.elf 是坏的。在定位到具体目标之前，
# 这里用**无先决条件**的 `.NOTPARALLEL:` 让整个 make 实例串行——GNU make
# 手册对此的语义是：没有先决条件时，该 make 的所有目标都串行执行。因此
# 并不存在“只构建用户态程序时仍可并行”的例外：`make -j8 userspace`、
# `make -j$(nproc)` 同样会被串行化（CI 的写法无害，但不会带来加速）。
# 正确性优先于构建速度（全量约 2-3 分钟）；在竞态根因定位并修复之前，
# 不要放开并行，也不要删除下面这条规则。
.NOTPARALLEL:

# ---------- 编译标志（freestanding 裸机） ----------
# 关键：-mno-red-zone（长模式红区禁）、-mno-sse/-mgeneral-regs-only（内核态禁 SSE）、
#       -fpie（L1：位置无关内核，配合 entry.S 的自重定位 + .rela.dyn）
# 注意：保留 -fstack-protector-strong（main.c:stack_protect_init 依赖它插入 canary）。
#       FIXED (v4.15.0): P3-6 — -DMODULE_SIGN_CHECK 已删除：模块签名校验自
#       v4.9.3 起默认开启（module_sign_is_enabled() 恒为 1，除非显式
#       -DMODULE_SIGN_SKIP），这个宏是死旗，留着会让人误以为"删掉就关了校验"。
# M（2026-11-14）：**必须** -fno-builtin。
#
# -ffreestanding 并不阻止 GCC 用内建替换 strcmp/memcpy 这类调用。实测：
# selftest 里 `strcmp(用户页, "hello shared memory")` 返回 1，而同一块内存
# 手写逐字节循环判定相等、memcmp 也返回 0 —— GCC 把调用换成了自己的 SIMD
# 实现，内核那份带边界检查的 strcmp 从未生效。内核的字符串函数跑在
# 特殊上下文里（stac/clac 包裹的用户页、恒等映射区、高位窗口），内建版
# 不认这些前提，轻则误判，重则 #PF。
CFLAGS_BASE := -ffreestanding -fno-builtin -fpie -fstack-protector-strong \
               -mstack-protector-guard=global \
               -mstack-protector-guard-symbol=__stack_chk_guard \
               -m64 -mno-red-zone -mno-sse -mgeneral-regs-only \
               -std=gnu17 -Wall -Wextra -Ikernel/include

# FIXED (v4.6.0): RPT-§13.1 — pass the architecture explicitly instead of
# relying on the compiler target macros alone (arch.h validates the match).
ifeq ($(ARCH),x86_64)
CFLAGS_BASE += -DARCH_X86_64
endif

# ---------- 构建标识：-DBUILD_DATE / -DBUILD_TIME / -DGIT_HASH ----------
# FIXED (v4.9.3): BUILD-STAMP — kernel/include/version.h 声称这几个宏“由
# Makefile 通过 -D 传入”，并用 #ifndef 保护各自的回退值，但 Makefile 从来没
# 传过：BUILD_DATE 静默退回 __DATE__（编译当天），GIT_HASH 恒为 "unknown"，
# 于是启动横幅随日历变化，"逐字节可复现构建"的声明不成立（panic.c 还把
# __TIME__ 编进了 .rodata，每次构建都不同）。
#
# 文本格式必须与 __DATE__/__TIME__ 完全一致（"Mmm dd yyyy"，日号空格填充；
# "HH:MM:SS"），因为 version.h 把 BUILD_DATE 直接当 C 字符串字面量拼接。
# 设置 SOURCE_DATE_EPOCH 时用它（可复现构建约定），否则取当前 UTC 时间；
# LC_ALL=C 固定月份缩写，避免构建机的 locale 改变镜像字节；date 不可用时
# 退化为 "unknown"。
#
# BUILD_TIME 只在 SOURCE_DATE_EPOCH 存在时注入：秒级变化的宏会进入
# CFLAGS_SIG，让每次 make 都全量重编；未设置时保持 version.h 的 __TIME__
# 回退（与历史行为一致）。
SOURCE_DATE_EPOCH ?=
ifneq ($(strip $(SOURCE_DATE_EPOCH)),)
BUILD_DATE  := $(shell LC_ALL=C date -u -d @$(SOURCE_DATE_EPOCH) '+%b %e %Y' 2>/dev/null)
BUILD_TIME  := $(shell LC_ALL=C date -u -d @$(SOURCE_DATE_EPOCH) '+%H:%M:%S' 2>/dev/null)
endif
ifeq ($(strip $(BUILD_DATE)),)
BUILD_DATE  := $(shell LC_ALL=C date -u '+%b %e %Y' 2>/dev/null)
endif
ifeq ($(strip $(BUILD_DATE)),)
BUILD_DATE  := unknown
endif
GIT_HASH := $(shell git rev-parse --short HEAD 2>/dev/null)
ifeq ($(strip $(GIT_HASH)),)
GIT_HASH := unknown
endif

CFLAGS_BASE += -DBUILD_DATE='"$(BUILD_DATE)"' -DGIT_HASH='"$(GIT_HASH)"'
ifneq ($(strip $(BUILD_TIME)),)
CFLAGS_BASE += -DBUILD_TIME='"$(BUILD_TIME)"'
endif

CFLAGS_RELEASE := -O2
CFLAGS_DEBUG   := -g -O0 -DDEBUG

# FIXED (v4.6.0): RPT-§16.2 — debug and release builds used to share build/
# and ignore CFLAGS changes, so `make` followed by `make debug` performed
# zero recompiles and shipped a release kernel labelled "debug".  Each build
# type now owns its own object directory.
# M8: GRUB video mode request (empty = firmware default / text console).
GFXPAYLOAD ?=

BUILD_TYPE ?= release
ifeq ($(BUILD_TYPE),debug)
BUILDDIR := build/debug
CFLAGS   := $(CFLAGS_BASE) $(CFLAGS_DEBUG)
else
BUILDDIR := build
CFLAGS   := $(CFLAGS_BASE) $(CFLAGS_RELEASE)
# M 系列验收：`make iso MTEST=bench` 把模式编进内核（不经过 cmdline，
# 避免非空 KCMDLINE 覆盖内核默认参数）。
ifneq ($(MTEST),)
CFLAGS      += -DMTEST_MODE="\"$(MTEST)\""
endif
endif

# FIXED (v4.6.0): RPT-§4.21 — warnings-as-errors is an opt-in flag appended
# to the real CFLAGS.  CI used `make CFLAGS="-Werror -Wall -Wextra"`, which
# replaced every freestanding/include flag and could never compile.
WERROR ?= 0
ifeq ($(WERROR),1)
CFLAGS += -Werror
endif

# 链接标志：显式 elf_x86_64（x86_64-elf-ld 默认即 elf_x86_64，显式更稳）
# L1：-pie 生成 ET_DYN 镜像 + .rela.dyn（R_X86_64_RELATIVE），
#     entry.S 在进入 C 代码前完成搬运与重定位。
LDFLAGS := -nostdlib -m elf_x86_64 -pie --no-dynamic-linker -T linker.ld

# ---------- 源码发现 ----------
# FIXED (v4.6.0): RPT-§16.2 — `find` order is filesystem-dependent; the
# unsorted object list made the link order (and therefore the ELF layout)
# vary between machines.  LC_ALL=C sort makes it deterministic.
K_C_SRCS := $(shell find $(SRCDIR) -type f -name '*.c' 2>/dev/null | LC_ALL=C sort)
K_S_SRCS := $(shell find $(SRCDIR) arch/$(ARCH) -type f -name '*.S' 2>/dev/null | LC_ALL=C sort)

OBJS := $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(K_C_SRCS))
OBJS += $(patsubst arch/%.S,$(BUILDDIR)/arch/%.o,$(filter arch/%,$(K_S_SRCS)))
OBJS += $(patsubst $(SRCDIR)/%.S,$(BUILDDIR)/%.o,$(filter $(SRCDIR)/%,$(K_S_SRCS)))

.DEFAULT_GOAL := all

.PHONY: all debug run iso clean distclean embed userspace uefi modules sign-kernel \
        check-module-key disk

# ---------- 用户态程序与嵌入 ----------
# 关键（F-06 / R-09）：kernel/embedded_files.c 是生成文件，且被 .gitignore
# 排除。原 Makefile 既不生成它、也不依赖它，于是“干净 clone 单命令构建”
# 得到的镜像里没有任何用户态程序（0 次 Embedded file 日志），README 的
# 《快速开始》产出是不完整的系统。这里把“构建用户态 → 生成嵌入源码”接进
# 默认目标，使干净 checkout 也能得到完整系统镜像。
USER_CC      := $(or $(shell which x86_64-linux-gnu-gcc 2>/dev/null), gcc)
# FIXED (v4.6.0): RPT-§16.2 — the kernel's ELF loader/entry contract requires
# user code to avoid SSE and the x86-64 red zone (kernel switches stacks
# around the user entry without an aligned SSE frame).
USER_CFLAGS  := -O2 -nostdlib -ffreestanding -fno-stack-protector \
                -fno-pie -fno-pic \
                -mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only -mno-red-zone
# M 系列验收模式（必须在 USER_CFLAGS 定义之后追加）
ifneq ($(MTEST),)
USER_CFLAGS += -DMTEST_MODE="\"$(MTEST)\""
endif

# FIXED (v4.6.0): RPT-§4.1 — user images must live ABOVE the kernel's shared
# 0-1GiB identity map.  The old static rules produced ET_EXEC at 0x400000,
# which the hardened map_page() correctly refuses (it would overwrite the
# kernel direct map in the shared CR3).  Non-PIE static code still uses
# 32-bit absolute relocations, so the load base has to stay in the low 4GiB:
# 1GiB (= KERNEL_PHYS_MAX) is the first legal page and remains reachable with
# R_X86_64_32 relocations (0x40000000 + small image < 4GiB).
USER_LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x40000000

# FIXED (v4.5.2): V-05 — the default build had silently dropped the
# dynamic-linking demo (dynhello + libdyn.so + ld.so) added in v4.5.1:
# USER_BINS listed only three programs while scripts/build_all.sh still
# embedded six, so `make` and build_all.sh produced different systems and
# the README's dynamic-linking feature was missing from the `make` image.
# The full set is restored here, with the PIC/shared/PIE rules they need.
USER_BINS    := userspace/hello userspace/shell userspace/syscall_test \
                userspace/cat userspace/echo userspace/ls userspace/edit \
                userspace/fault_test userspace/stub_test \
                userspace/mstress userspace/pthread_test \
                userspace/dynhello userspace/libdyn.so userspace/ld-so/ld.so
EMBED_SRC    := $(SRCDIR)/embedded_files.c

# S4 (1.0 backlog): the signed sample kernel module is an embedded file too,
# so a plain `make`/`make iso` image carries /mod_hello.ko.  These variables
# are defined here (before the $(EMBED_SRC) rule); the build/sign rules live
# in the "Kernel modules" section below.
MODULES_OUT       := $(BUILDDIR)/modules
MODULE_NAME       := mod_hello
MODULE_KO         := $(MODULES_OUT)/$(MODULE_NAME).ko
MODULE_KO_SIGNED  := $(MODULES_OUT)/signed/$(MODULE_NAME).ko
MODULE_SIGN_KEY   ?= tools/keys/module_signing_key.hex
MODULE_SIGN_PUB   ?= tools/keys/module_signing_pub.hex
MODULE_PUBKEY_H   := tools/keys/module_pubkey.h

# PIC/shared/PIE rules must not inherit the explicit non-PIC flags.
USER_PIC_CFLAGS := $(filter-out -fno-pie -fno-pic,$(USER_CFLAGS)) -fPIC

# FIXED (v4.9.3): LDSO-FLAGS — the ld.so compile flags existed in three
# copies (this file, userspace/Makefile's LDSO_CFLAGS, userspace/ld-so/
# Makefile's CFLAGS) and had drifted: the copy below was missing
# -mno-mmx -mno-80387 -Wall -Wextra, so the same interpreter source produced
# a different image depending on which Makefile built it.  This is the
# canonical set; the other two files carry the identical option string and
# must be kept in sync with it.  Only the include path differs per build
# directory, so it stays on the rule line.
LDSO_CFLAGS := -fPIC -ffreestanding -nostdlib -fno-stack-protector \
               -mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only \
               -mno-red-zone -O2 -std=gnu17 -Wall -Wextra

# FIXED (v4.7.2): rebuild the user-space programs whenever their SOURCE
# CONTENT changes, not just when mtimes do.
#
# A zip snapshot that ships prebuilt binaries with mtimes newer than the
# sources defeats make's timestamp rules, so an obsolete ld.so can be embedded
# into a freshly built kernel (the 2026-10-30 audit observed exactly the
# pre-v4.7.1 PLT crash in a tree whose kernel was current).  The stamp stores
# a hash of every user-space source; a mismatch rewrites it, which makes all
# USER_BINS out of date and forces a real rebuild.  Normal builds are not
# affected: an unchanged hash leaves the stamp untouched.
# FIXED (v4.7.6): include user/ as well — cat/echo/ls are built from
# user/*.c, so a stale userspace/ls binary with a newer mtime could survive a
# change to user/ls.c (exactly the zip-snapshot scenario this stamp exists
# for; audit v4.7.5 P1).
USER_SRC_HASH := $(shell cat $(wildcard userspace/*.c userspace/*.h \
                                 userspace/ld-so/*.c userspace/ld-so/*.h \
                                 user/*.c user/*.h) \
                       2>/dev/null | sha256sum | cut -d' ' -f1)

$(BUILDDIR)/userspace.sha: FORCE
	@mkdir -p $(dir $@)
	@if ! echo '$(USER_SRC_HASH)' | cmp -s - $@; then \
	    echo '$(USER_SRC_HASH)' > $@; \
	    echo "  USR   source hash changed: rebuilding user programs"; \
	fi

.PHONY: FORCE
FORCE:

# FIXED (v4.7.3): the hash stamp must be an actual prerequisite, otherwise
# make never runs its recipe and the mechanism is dead code — exactly what
# the 2026-10-30 audit found (B-01).
#
# FIXED (M10): the recipe used to `rm -f $(USER_BINS)` when the hash changed.
# Under `make -j` that deletion could happen after another target had already
# decided the binaries were up to date, and embed_binary.py then died with
# "FileNotFoundError: userspace/hello" (observed twice while building this
# series).  The stamp is now a NORMAL prerequisite: a hash change rewrites
# the stamp (newer mtime) and every binary rebuilds; an unchanged hash leaves
# the mtime alone, so nothing is deleted and the race cannot exist.
$(USER_BINS): $(BUILDDIR)/userspace.sha

# The stamp is a build-order prerequisite, not a link input.
USER_BIN_SRCS = $(filter-out $(BUILDDIR)/userspace.sha,$^)

# P3 (v4.14.0): this used to carry a second
# `.NOTPARALLEL: $(USER_BINS) $(EMBED_SRC)` rule.  The unconditional
# `.NOTPARALLEL:` at the top of this file already serialises the whole make
# instance, so that per-target rule never had any additional effect and is
# removed.  The build still needs to be serial; before relaxing the global
# rule, re-verify the ordering guarantees for the user programs, the hash
# stamp and $(EMBED_SRC) (embed_binary.py reads every binary in $(USER_BINS)).

userspace: $(USER_BINS)

userspace/hello: userspace/hello.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

userspace/shell: userspace/shell.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

userspace/syscall_test: userspace/syscall_test.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# FIXED (v4.7.7): regression program for the syscalls that used to be stubs.
userspace/stub_test: userspace/stub_test.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# FIXED (v4.7.0): regression program for the user-fault / MAP_FIXED P0s.
userspace/fault_test: userspace/fault_test.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# M1/M3/M4/M5: user-space stress/acceptance program (see mstress.c).
userspace/mstress: userspace/mstress.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# L8: self-developed pthread (create/join/TLS/mutex/cancel) acceptance program.
userspace/pthread_test: userspace/pthread_test.c userspace/pthread.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# FIXED (v4.6.0): RPT-§14.3 — the user/{cat,echo,ls} sources were dead code
# (no build entry, README claimed them).  Build them into /cat /echo /ls.
userspace/cat: user/cat.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

userspace/echo: user/echo.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

userspace/ls: user/ls.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# L3: reference GUI application (window + mapped buffer + event loop).
userspace/edit: userspace/edit.c userspace/libc.c
	$(USER_CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(USER_BIN_SRCS)

# Dynamic-linking chain: libdyn.so is a shared library, dynhello is a PIE
# whose PT_INTERP requests /ld.so and whose DT_NEEDED requests libdyn.so.
userspace/libdyn.so: userspace/libdyn.c
	$(USER_CC) $(USER_PIC_CFLAGS) -shared -Wl,-soname,libdyn.so -o $@ $(USER_BIN_SRCS)

userspace/dynhello: userspace/dynhello.c userspace/libdyn.so
	$(USER_CC) $(USER_PIC_CFLAGS) -pie \
		-Wl,--dynamic-linker=/ld.so -Wl,-e,_start \
		-Wl,-rpath-link,userspace \
		-o $@ userspace/dynhello.c -Luserspace -ldyn

userspace/ld-so/ld.so: userspace/ld-so/ld-so.c userspace/ld-so/ld-so.h
	$(USER_CC) $(LDSO_CFLAGS) -Iuserspace/ld-so -shared -Bsymbolic \
		-Wl,-soname,ld.so -o $@ userspace/ld-so/ld-so.c

# 嵌入源码由用户态二进制与已签名的内核模块派生；缺失或不新于输入时重新生成。
# 顺序由 make 保证：$(EMBED_SRC) 依赖已签名的 mod_hello.ko。
$(EMBED_SRC): $(USER_BINS) $(MODULE_KO_SIGNED) scripts/embed_binary.py
	python3 scripts/embed_binary.py $(USER_BINS) $(MODULE_KO_SIGNED) $@

embed: $(EMBED_SRC)

# ---------- S7: self-written timezone data (/etc/localtime) ----------
# scripts/gen_localtime.py writes a real TZif v2 image for Asia/Shanghai
# ("CST-8"): one local time type (UTC+08:00, "CST"), no transitions and a
# POSIX-TZ footer.  The same bytes are also emitted as a C header, because
# the kernel has no ISO9660 reader: the blob is compiled into the kernel and
# kernel/tz.c materialises it as /etc/localtime during fs_init(), after which
# the ordinary VFS/TZif reader path is used at runtime.
TZIF_BIN := $(BUILDDIR)/localtime.tzif
TZIF_HDR := $(BUILDDIR)/localtime_tzif.h

$(TZIF_BIN) $(TZIF_HDR): scripts/gen_localtime.py
	@mkdir -p $(dir $@)
	python3 scripts/gen_localtime.py --binary $(TZIF_BIN) --header $(TZIF_HDR)

# tz.o includes the generated header; compile it with the build directory on
# its include path (target-specific so no other translation unit changes).
$(BUILDDIR)/tz.o: $(TZIF_HDR)
$(BUILDDIR)/tz.o: CFLAGS += -I$(BUILDDIR)

# ── Kernel modules: build + sign + embed (S4) ────────────────────────
# FIXED (v4.6.0): RPT-§4.22 — the release workflow called `make modules`,
# a target that did not exist, so the release pipeline could never run.
# S4 (1.0 backlog): `make modules` used to stop at an UNSIGNED
# build/modules/mod_hello.ko that never entered the image, and the kernel
# embedded the legacy 0xDEADBEEF development public key, so `mod load`
# always failed closed.  The default build (all/iso) now:
#   1. builds the relocatable module (modules/Makefile.template),
#   2. signs it with the committed release test-deployment key
#      (tools/keys/, ECDSA P-256, self-written tools/module_sign.py),
#   3. feeds the SIGNED image to scripts/embed_binary.py, which makes it
#      "/mod_hello.ko" in the kernel image's embedded-file registry.
# The kernel verifies the signature at `mod load` against the matching
# generated public key (tools/keys/module_pubkey.h); unsigned/tampered
# modules stay rejected.  See tools/keys/README.md and docs/evidence/S4.md.
# (MODULES_OUT / MODULE_* variables are defined next to USER_BINS above,
# because the $(EMBED_SRC) rule needs $(MODULE_KO_SIGNED).)

# Unsigned relocatable object.  The sub-make owns the C compile; these
# prerequisites make a source/header change visible to the top-level build.
$(MODULE_KO): modules/$(MODULE_NAME).c modules/Makefile.template \
              $(SRCDIR)/module.h $(SRCDIR)/include/version.h
	@mkdir -p $(MODULES_OUT)
	$(MAKE) -C modules -f Makefile.template MODULE=$(MODULE_NAME) \
		BUILDDIR=$(abspath $(MODULES_OUT))

# Signed module: tools/module_sign.py appends the ECDSASIG v2 header, then
# immediately verifies it with the public key to fail the build (not the
# boot) if the committed key pair is inconsistent.
$(MODULE_KO_SIGNED): $(MODULE_KO) tools/module_sign.py $(MODULE_SIGN_KEY) $(MODULE_SIGN_PUB)
	@mkdir -p $(dir $@)
	python3 tools/module_sign.py sign $(MODULE_KO) \
		--key $(MODULE_SIGN_KEY) --output $@
	python3 tools/module_sign.py verify $@ --key $(MODULE_SIGN_PUB)
	@echo "  MOD   $(MODULE_KO_SIGNED)  (signed; embedded as /$(MODULE_NAME).ko)"

# The generated public key header is committed (so a plain build needs no
# key-generation step); this rule only regenerates it when the key is
# rotated.  `make check-module-key` proves it matches the committed pair.
$(MODULE_PUBKEY_H): $(MODULE_SIGN_PUB) tools/module_sign.py
	python3 tools/module_sign.py emit-header $(MODULE_SIGN_PUB) --output $@
	@echo "  KEY   regenerated $(MODULE_PUBKEY_H) from $(MODULE_SIGN_PUB)"

modules: $(MODULE_KO) $(MODULE_KO_SIGNED)

# ---- L4: module signing lifecycle (tools/module_chain.py) ----
# KEYDIR holds the signing keypair.  The tree ships a development key so that
# `make` works out of the box; release builds point KEYDIR at an external
# 0600 key (see tools/keys/README.md) and gate on `module-audit`.
KEYDIR ?= tools/keys

.PHONY: module-key-init module-audit module-rotate

module-key-init:
	python3 tools/module_chain.py --keydir $(KEYDIR) init

# Regenerate the manifest from the current module, then audit the whole
# delivery (header <-> key <-> signed modules <-> revocation state).
module-audit: $(MODULE_KO) $(MODULE_PUBKEY_H)
	@mkdir -p $(dir $(MODULE_KO_SIGNED))
	python3 tools/module_chain.py --keydir $(KEYDIR) sign $(MODULE_KO) \
		--outdir $(dir $(MODULE_KO_SIGNED))
	python3 tools/module_chain.py --keydir $(KEYDIR) audit \
		--header $(MODULE_PUBKEY_H) --signed-dir $(dir $(MODULE_KO_SIGNED))

# Rotate: new key id, re-sign, regenerate the kernel header.  The previous
# key is archived and recorded as revoked.
module-rotate:
	python3 tools/module_chain.py --keydir $(KEYDIR) rotate
	python3 tools/module_chain.py --keydir $(KEYDIR) sign $(MODULE_KO) \
		--outdir $(dir $(MODULE_KO_SIGNED)) --fresh
	python3 tools/module_chain.py --keydir $(KEYDIR) emit \
		--output $(MODULE_PUBKEY_H)
	@echo "  KEY   rotated; rebuild so the kernel compiles in the new public key"

# Verify (not regenerate) that the embedded public key matches the committed
# public key file: a drifted header would silently break every mod load.
.PHONY: check-module-key
check-module-key: $(MODULE_PUBKEY_H)
	@mkdir -p $(BUILDDIR)
	python3 tools/module_sign.py emit-header $(MODULE_SIGN_PUB) \
		--output $(BUILDDIR)/module_pubkey.check.h
	@if cmp -s $(MODULE_PUBKEY_H) $(BUILDDIR)/module_pubkey.check.h; then \
	    echo "  KEY   module public key header matches $(MODULE_SIGN_PUB)"; \
	else \
	    echo "  KEY   ERROR: $(MODULE_PUBKEY_H) does not match $(MODULE_SIGN_PUB)" >&2; \
	    echo "        regenerate: python3 tools/module_sign.py emit-header $(MODULE_SIGN_PUB) --output $(MODULE_PUBKEY_H)" >&2; \
	    exit 1; \
	fi

# ── S6: demo squashfs image ──────────────────────────────────────────
# The self-written squashfs driver was dead code: fs.c only mounts when a
# block device named "squashfs0" exists, and nothing registered one.  The
# archive is now built from a tiny staging tree (scripts/build_squashfs_image.sh
# uses mksquashfs as build infrastructure), shipped on the ISO at
# /boot/aurora.sqfs, loaded by GRUB2 as a Multiboot2 module (module2 line
# below), captured by kernel/mb2_modules.c into a static kernel buffer and
# registered as the read-only "squashfs0" block device before fs_init().
SQFS_IMG := $(BUILDDIR)/aurora.sqfs

.PHONY: sqfs
sqfs: $(SQFS_IMG)

$(SQFS_IMG): scripts/build_squashfs_image.sh
	@mkdir -p $(BUILDDIR)
	@# P2-21: the script pins every staged timestamp and passes -mkfs-time/
	@# -all-time to mksquashfs; hand it the same fixed epoch the ISO uses.
	@SOURCE_DATE_EPOCH=$(ISO_EPOCH) sh scripts/build_squashfs_image.sh $(SQFS_IMG)

# ---------- 构建规则 ----------
all: $(KERNEL)

# FIXED (v4.6.0): RPT-§16.2 — debug builds go through a sub-make with a
# separate BUILD_TYPE so they never reuse release objects.
debug:
	$(MAKE) BUILD_TYPE=debug all

# ---------- 头文件依赖 ----------
# 关键：原规则没有头文件依赖，改动 kernel/*.h（如 mcs_lock.h）不会触发任何
# .c 重新编译，产物会静默地停留在旧版本上——曾导致“修好的内核其实没被编进
# 去”，浪费整轮调试。这里用 -MMD -MP 让编译器为每个 .o 生成 .d 依赖文件。
# 注意：单独一个变量，避免被 target-specific 的 CFLAGS 覆盖掉。
DEPFLAGS := -MMD -MP

-include $(OBJS:.o=.d)

# M10：编译选项变化必须触发重编。
#
# 这条链路上踩过两次：`make MTEST=bench` 之后再用默认参数构建，fs.o 仍是
# 带 -DMTEST_MODE 的旧对象（它的源文件没改，make 认为无需重编），于是
# "默认构建"实际仍会自动启动测试程序；反过来去掉宏也一样。把 CFLAGS 的
# 内容哈希做成 stamp，内容变了就更新 mtime，所有 .o 作为**普通先决条件**
# 依赖它（$< 仍是源文件，编译命令不变），配置切换即可靠地全量重编。
CFLAGS_STAMP := $(BUILDDIR)/cflags.sha
# FIXED (v4.9.3): BUILD-STAMP — the injected build identity (date/time/git
# hash) is part of the signature, so a new commit or a different pinned
# SOURCE_DATE_EPOCH forces a rebuild of every object.  Unchanged values leave
# the stamp (and therefore every object) untouched: repeated invocations on
# the same day with the same HEAD stay incremental.
CFLAGS_SIG   := $(shell printf '%s' '$(CFLAGS)|$(USER_CFLAGS)|$(LDFLAGS)|$(BUILD_DATE)|$(BUILD_TIME)|$(GIT_HASH)' | sha256sum | cut -d' ' -f1)

$(CFLAGS_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if ! printf '%s' '$(CFLAGS_SIG)' | cmp -s - $@; then \
	    printf '%s' '$(CFLAGS_SIG)' > $@; \
	    echo "  FLAGS compile flags changed: rebuilding all objects"; \
	fi

$(BUILDDIR)/%.o: $(SRCDIR)/%.c $(CFLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILDDIR)/%.o: $(SRCDIR)/%.S $(CFLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# 嵌入源码由规则生成，因此必须在 SOURCES 展开时不存在的情况下也被编译。
# 显式补进 OBJS，并声明它依赖生成文件；否则干净 clone 下该对象不会被编译，
# 内核将没有 embed_init() 可用。
OBJS += $(BUILDDIR)/embedded_files.o
$(BUILDDIR)/embedded_files.o: $(EMBED_SRC)

$(BUILDDIR)/arch/%.o: arch/%.S $(CFLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# FIXED (v4.7.0): linker.ld is an input to the link.  Without it a change to
# the kernel's link base left build/kernel.elf (and every ISO made from it)
# silently at the OLD address — which is exactly what happened while moving
# the image out of OVMF's reserved regions.
$(KERNEL): $(OBJS) linker.ld
	@echo "  LD    $(KERNEL)"
	$(LD) $(LDFLAGS) -o $@ $(sort $(OBJS))
	@# L1: GRUB refuses ELF images that still carry SHT_RELA sections.  The
	@# table is only read by kernel/entry.S, so its section type is rewritten
	@# to SHT_PROGBITS (contents, offsets and symbols unchanged).
	python3 tools/elf_embed_relocs.py $@

# ---------- UEFI 应用（F-07）：boot/efi_main.c ----------
# boot/efi_main.c 是独立 UEFI 应用（PE32+ EFI binary），不是 multiboot 内核的
# 一部分，因此单独建目标、不进入 all/iso：已验证的启动链仍是 GRUB2(multiboot2)
# -> kernel（含 OVMF 下的 multiboot2 启动）。本目标是实验性 EFI loader 的构建
# 入口，产物 build/BOOTX64.EFI 需拷到 FAT ESP 的 EFI/BOOT/BOOTX64.EFI 后在
# OVMF 下运行（见 README 的 UEFI 小节）。
#
# 构建链：
#   boot/efi_main.c --gcc -fpic -fshort-wchar--> build/efi_main.o
#     --ld -shared -Bsymbolic -T boot/uefi.lds --emit-relocs--> build/efi_app.elf
#     --python3 scripts/elf2efi.py--> build/BOOTX64.EFI（PE32+，含 .reloc）
# 注：不使用 objcopy -O efi-app-x86_64 —— 该路径依赖 binutils 的 EFI BFD 目标
# （很多发行版未编译进去，且新版本有回归），并且不会把 ELF 重定位翻译成 PE 基址
# 重定位；固件无法重定位这样的镜像。scripts/elf2efi.py 自己生成 PE32+ 头部和
# .reloc，并在产物不合法（头部/入口/.reloc/段布局）时大声失败。
EFI_CFLAGS := -std=gnu17 -O2 -Wall -Wextra -Iboot \
              -ffreestanding -fno-builtin -fshort-wchar -fpic \
              -m64 -mno-red-zone -mno-sse -mno-mmx -mno-80387 \
              -mgeneral-regs-only -fno-stack-protector -fno-stack-check \
              -fno-asynchronous-unwind-tables -fno-unwind-tables \
              -fcf-protection=none -fno-tree-loop-distribute-patterns

# FIXED (v4.7.9): the loader is now built from several translation units
# (loader core + the self-written SHA-256/RSA verifier), so every boot/*.c
# is compiled with the EFI flags and linked into the PE32+ image.
EFI_CSRCS := $(wildcard boot/*.c)
EFI_OBJS  := $(patsubst boot/%.c,$(BUILDDIR)/efi_%.o,$(EFI_CSRCS))
EFI_LDFLAGS := -shared -Bsymbolic -z defs -m elf_x86_64 --emit-relocs \
               -T boot/uefi.lds
EFI_ELF := $(BUILDDIR)/efi_app.elf
EFI_APP := $(BUILDDIR)/BOOTX64.EFI

# FIXED (v4.7.9): secure-boot tests need a loader built with kernel-image
# signature enforcement forced on even when OVMF's SecureBoot variable is 0:
#   make uefi SB_FORCE=1
# The normal `make uefi` only enforces when the firmware reports Secure Boot.
#
# A flag that only changes CFLAGS is invisible to make, so switching
# SB_FORCE=0<->1 used to link a stale loader (crypto-sb hit this: the forced
# test silently produced the non-forced image).  A stamp file records the
# current value; it is rewritten only when the value changes, which makes
# every EFI object rebuild exactly once per switch.
ifeq ($(SB_FORCE),1)
EFI_CFLAGS += -DLOADER_FORCE_SB=1
endif
EFI_FLAGS_STAMP := $(BUILDDIR)/efi_flags.stamp
$(EFI_FLAGS_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if ! echo '$(SB_FORCE)' | cmp -s - $@ 2>/dev/null; then \
		echo '$(SB_FORCE)' > $@; \
	fi

uefi: $(EFI_APP)

$(BUILDDIR)/efi_%.o: boot/%.c boot/uefi.h boot/boot_info.h $(EFI_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(EFI_CFLAGS) -c $< -o $@

$(EFI_ELF): $(EFI_OBJS) boot/uefi.lds
	$(LD) $(EFI_LDFLAGS) -o $@ $(EFI_OBJS)

$(EFI_APP): $(EFI_ELF) scripts/elf2efi.py
	python3 scripts/elf2efi.py $(EFI_ELF) $@
	@echo "  UEFI  $(EFI_APP)  (experimental EFI loader; see README)"

# ---------- Signed kernel image (self-written RSA-2048/SHA-256) ----------
# The loader verifies build/kernel.elf.sig next to the kernel image when
# Secure Boot is on (or when built with SB_FORCE=1).  The signing key is a
# development TEST key; see docs/FIX_REPORT-v4.7.9.md for how to replace it.
SB_SIGN_KEY ?= tools/keys/aurora_test_signing_key.json
SB_SIGNATURE := $(BUILDDIR)/kernel.elf.sig

sign-kernel: $(SB_SIGNATURE)

$(SB_SIGNATURE): $(KERNEL) tools/sign_kernel.py $(SB_SIGN_KEY)
	python3 tools/sign_kernel.py --key $(SB_SIGN_KEY) \
		--kernel $(KERNEL) --out $(SB_SIGNATURE)

# ---------- 行尾门禁（audit B-02） ----------
.PHONY: check-eol normalize-eol
check-eol:
	@sh scripts/check_eol.sh

normalize-eol:
	@python3 scripts/normalize_eol.py

# ---------- 文档口径反查（S8） ----------
# Derives the numbers documented in README.md / LIMITATIONS.md from the real
# build artifacts (QEMU boots of build/kernel.elf, the live shell command
# tables, the generated kernel/embedded_files.c) and fails on drift.
# Requires a built image:  make && make uefi && make iso.
# (The build is serial by design; see the `.NOTPARALLEL:` note at the top.)
#   make doc-check       full run: four QEMU boots (BIOS/UEFI x smp1/smp4)
#   make doc-check-fast  reuse the fingerprinted boot results in build/doc_check
.PHONY: doc-check doc-check-fast
doc-check:
	@python3 scripts/doc_check.py

doc-check-fast:
	@DOC_CHECK_FAST=1 python3 scripts/doc_check.py

# ---------- 运行：GRUB2 + ISO 引导 ----------
# 说明：QEMU 内置 multiboot 加载器（-kernel）拒绝 64 位 ELF 内核
# （"Cannot load x86-64 image"），因此必须走 GRUB2(multiboot2) + ISO 引导。
# WSL 内已装 grub-mkrescue/xorriso/mtools，可直接生成混合 ISO。
ISODIR := iso
ISO    := os.iso

# S5 (1.0 backlog): kernel command line written into the GRUB menu entry.
# Empty by default (historical behaviour: the kernel's built-in default
# command line, i.e. the in-memory ramfs root).  e.g.
#     make iso KCMDLINE="root=ext2"
# to get the ext2 root disk mounted from the virtio-blk disk.img.
KCMDLINE ?=

# P2-21: fixed timestamp for the ISO metadata and the squashfs staging tree
# (2026-01-01 01:01:01 UTC, the same fixed point as scripts/mk_ext2_disk.sh).
# A user-supplied SOURCE_DATE_EPOCH (which also pins the kernel's BUILD_DATE)
# overrides it, so `SOURCE_DATE_EPOCH=0 make iso` stays consistent end to end;
# otherwise the kernel build date is still the current UTC day (as before).
ISO_EPOCH ?= $(if $(strip $(SOURCE_DATE_EPOCH)),$(SOURCE_DATE_EPOCH),1767229261)

# P2-21: upstream grub-mkrescue (GRUB 2.12) ignores SOURCE_DATE_EPOCH and
# stamps time(NULL) into the ISO volume date AND into a time-derived UUID
# embedded in the GRUB core images / a .disk/<uuid>.uuid filename.  The
# Debian/Ubuntu 2.12 packages used here do not carry the reproducible-rescue
# patch, so exporting the environment alone is not enough.  fixed_time.so is
# a build-time-only LD_PRELOAD shim (never linked into AuroraOS) that makes
# time() return SOURCE_DATE_EPOCH for grub-mkrescue and its mtools/xorriso
# children.  TZ=UTC keeps mtools' FAT timestamps locale-independent.
FIXED_TIME_SO := $(BUILDDIR)/fixed_time.so

$(FIXED_TIME_SO): scripts/fixed_time.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -shared -fPIC -O2 -Wall -Wextra -o $@ $<

iso: $(KERNEL) $(SQFS_IMG) $(FIXED_TIME_SO)
	@echo "  ISO   $(ISO)  (kernel cmdline='$(KCMDLINE)')"
	@mkdir -p $(ISODIR)/boot/grub
	cp $(KERNEL) $(ISODIR)/boot/kernel.elf
	@# S6: ship the demo squashfs image and load it as a Multiboot2 module;
	@# the kernel captures it early and registers "squashfs0" so fs.c mounts
	@# it at /squashfs.  An ISO built without the module still boots (the
	@# mount is skipped honestly).
	cp $(SQFS_IMG) $(ISODIR)/boot/aurora.sqfs
	printf 'set timeout=0\nset default=0\n' > $(ISODIR)/boot/grub/grub.cfg
	@# M8: a non-empty GFXPAYLOAD asks GRUB for a real VBE mode, which is
	@# what makes the Multiboot2 framebuffer tag appear (and therefore the
	@# 24/16bpp pixel paths run on real scanout).  Example:
	@#   make iso GFXPAYLOAD=1024x768x24
	@if [ -n "$(GFXPAYLOAD)" ]; then \
	    { printf 'serial --unit=0 --speed=115200\n'; \
	      printf 'terminal_output console serial\n'; \
	      printf 'insmod all_video\n'; \
	      printf 'set gfxmode=$(GFXPAYLOAD)\n'; \
	      printf 'terminal_output gfxterm serial\n'; \
	      printf 'set gfxpayload=$(GFXPAYLOAD)\n'; } \
	      >> $(ISODIR)/boot/grub/grub.cfg; \
	fi
	@# P2-17 (v4.14.0): GRUB's UEFI build has no VGA text console, and the
	@# old grub.cfg never loaded a video driver.  OVMF then printed
	@# "no suitable video mode found", drew no menu, and multiboot2 got no
	@# framebuffer tag: the kernel had no GOP framebuffer and the GUI fell
	@# back to serial-only.  The EFI branch below first enables the serial
	@# console (the diagnostic channel that survives any video failure),
	@# then loads all available video drivers (all_video pulls in efi_gop
	@# on UEFI), asks for the first supported mode (gfxmode is a fallback
	@# list ending in auto), and only sets gfxpayload=keep when gfxterm
	@# actually initialised.  `terminal_output --append gfxterm` is
	@# deliberate: on init failure GRUB returns before touching the active
	@# terminal list, so console+serial stay usable.  The default BIOS path
	@# is unchanged (VGA text console, no framebuffer); GFXPAYLOAD still
	@# forces a VBE mode on BIOS exactly as before.
	@printf 'if [ "x$$grub_platform" = "xefi" ]; then\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    insmod serial\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    serial --unit=0 --speed=115200\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    terminal_input console serial\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    terminal_output console serial\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    insmod all_video\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    insmod gfxterm\n' >> $(ISODIR)/boot/grub/grub.cfg
	@if [ -n "$(GFXPAYLOAD)" ]; then \
	    printf '    set gfxmode=$(GFXPAYLOAD)\n' >> $(ISODIR)/boot/grub/grub.cfg; \
	 else \
	    printf '    set gfxmode=1024x768x32,800x600x32,640x480x32,auto\n' >> $(ISODIR)/boot/grub/grub.cfg; \
	 fi
	@printf '    if terminal_output --append gfxterm; then\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '        set gfxpayload=keep\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf '    fi\n' >> $(ISODIR)/boot/grub/grub.cfg
	@printf 'fi\n' >> $(ISODIR)/boot/grub/grub.cfg
	printf '\nmenuentry "AuroraOS" {\n    multiboot2 /boot/kernel.elf $(KCMDLINE)\n    module2 /boot/aurora.sqfs aurora.sqfs\n    boot\n}\n' >> $(ISODIR)/boot/grub/grub.cfg
	# FIXED (v4.6.0): RPT-§4.22 — the release pipeline expected the UEFI app
	# inside the ISO tree, but the iso target never copied it.  Copy it when
	# the (experimental) EFI application has been built with `make uefi`.
	@mkdir -p $(ISODIR)/EFI/BOOT
	@if [ -f $(EFI_APP) ]; then cp $(EFI_APP) $(ISODIR)/EFI/BOOT/BOOTX64.EFI; \
	  echo "  UEFI  $(ISODIR)/EFI/BOOT/BOOTX64.EFI"; fi
	@# P2-21: pin the mtimes of the staging tree (kernel, squashfs, grub.cfg,
	@# optional BOOTX64.EFI) and ask grub-mkrescue/xorriso/mtools to stamp
	@# the ISO and its generated files with the same fixed epoch.  Byte
	@# equality across two `make iso` runs also needs an unchanged kernel
	@# (same day or same SOURCE_DATE_EPOCH, same commit, same toolchain)
	@# and tool versions that honour SOURCE_DATE_EPOCH; see README
	@# "可复现构建" for the exact scope.
	@find $(ISODIR) -exec touch -h -d @$(ISO_EPOCH) {} +
	TZ=UTC SOURCE_DATE_EPOCH=$(ISO_EPOCH) \
	    LD_PRELOAD=$(abspath $(FIXED_TIME_SO)) \
	    grub-mkrescue -o $(ISO) $(ISODIR)
	@# P2-21 follow-up: grub-mkrescue creates its UEFI El Torito FAT image
	@# (efi.img) with mformat/mcopy, which leave allocator residue in the
	@# unallocated clusters at the end of that image.  Zero ONLY clusters
	@# whose FAT entry is 0 (free); allocated files/metadata are untouched.
	@# See scripts/normalize_iso.py.  This is what makes two runs byte-equal.
	@python3 scripts/normalize_iso.py $(ISO) $(ISO_EPOCH)
	@# FIXED (v4.7.2): grub-mkrescue exits 0 even when no platform modules
	@# are installed (rootless prefix / minimal CI image), producing an ISO
	@# with a protective MBR and no El Torito catalog.  Verify before use.
	@sh scripts/verify_iso.sh $(ISO) $(ISODIR)/boot/kernel.elf

run: iso
	@echo "  QEMU  (GRUB2 multiboot2 + ISO)"
	# FIXED (v4.6.0): RPT-§16.2 — match run.sh (-cpu max: RDRAND/TSC features
	# the kernel uses for ASLR and calibration) and keep the echo test port
	# on loopback only.
	$(QEMU) -m 256M -cpu max -cdrom $(ISO) -nographic -no-reboot \
		-netdev user,id=net0,hostfwd=tcp:127.0.0.1:8080-:7 -device virtio-net-pci,netdev=net0

# ---------- ext2 root disk image (S5) ----------
# Deterministic ext2 image carrying /etc/hostname, /hello.txt and
# /docs/readme.txt.  Boot it as "/" with:
#     make disk
#     make iso KCMDLINE="root=ext2"
#     qemu ... -cdrom os.iso -drive file=build/disk.img,format=raw,if=virtio
# scripts/mk_ext2_disk.sh is self-written and byte-reproducible (fixed
# UUID/hash seed/timestamps); kernel/fs.c mounts it only when the kernel
# command line says root=ext2 (default boot keeps the ramfs root).
DISK_IMG := $(BUILDDIR)/disk.img

disk: $(DISK_IMG)

$(DISK_IMG): scripts/mk_ext2_disk.sh
	@mkdir -p $(BUILDDIR)
	sh scripts/mk_ext2_disk.sh $@
	@echo "  DISK  $@"

# FIXED (v4.6.0): RPT-§16.2 — `clean` did not remove the ISO, the iso/
# staging tree, the userspace binaries or the generated embedded_files.c,
# so stale artifacts (including an old BOOTX64.EFI) leaked into later builds.
clean:
	rm -rf $(BUILDDIR) build/debug
	rm -f $(ISO)
	rm -rf $(ISODIR)/boot $(ISODIR)/EFI
	rm -f $(USER_BINS) $(EMBED_SRC)

distclean: clean
	rm -rf iso os.iso build build/debug
	# FIXED (v4.7.2): the clean list was incomplete (audit S-D13): the
	# interpreter object, QEMU logs and the ESP test images survived
	# `distclean` and could be packed into a snapshot.
	rm -f userspace/hello userspace/shell userspace/syscall_test \
	      userspace/fault_test \
	      userspace/cat userspace/echo userspace/ls \
	      userspace/dynhello userspace/libdyn.so userspace/ld-so/ld.so \
	      userspace/ld-so/ld-so.o userspace/*.o
	rm -f kernel/embedded_files.c
	rm -f qemu_serial.log qemu_test.log ovmf_vars.fd nvme.img esp.img
	rm -f build/BOOTX64.EFI
