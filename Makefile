# ================================================================
# AuroraOS Makefile — Windows(MinGW) + WSL(QEMU) 跨环境构建
#
# 【已实测的关键事实，决定本 Makefile 的设计】
#   * MinGW ld 2.42 仅支持 PE emulation（i386pep / i386pe），
#     不支持 elf_x86_64 —— 无法链接出 Multiboot 所需的 ELF 内核。
#   * MinGW objcopy 支持 elf64-x86-64 输出（可转格式，但缺 ELF 链接器）。
#   * WSL(Ubuntu) 的 gcc/ld 支持 elf_x86_64，且 QEMU 就装在 WSL。
#
# 【结论】编译 + 链接 + QEMU 运行全部在 WSL 内完成（唯一可靠链路）：
#   1. 编译   -> WSL gcc 产出 build/*.o
#   2. 链接   -> WSL ld -m elf_x86_64 产出 build/kernel.elf（Multiboot1 ELF）
#   3. 引导   -> WSL qemu-system-x86_64 -kernel 直载（Multiboot1，
#                免 grub-mkrescue / ISO；entry.S 的 .multiboot 头已满足）
#
# 【用法】在 WSL 内执行（Windows 侧可运行 run.bat 或直接 wsl make）：
#   wsl make            # 构建（release -O2）
#   wsl make debug      # 调试构建（-g -O0）
#   wsl make run        # 构建 + QEMU 运行（串口输出）
#   wsl make clean      # 清理
#
# 说明：本精简版聚焦 x86_64 主流程（编译/链接/运行/调试/清理）。
#   原 Makefile 的多架构(riscv64/aarch64/loongarch64)、模块签名
#   (gen-key/sign-module)、checksum/ci 等高级 target 未被破坏，
#   需要时按原文件逻辑单独恢复。
# ================================================================

# ---------- 工具链（WSL 内）：优先 x86_64-elf 交叉编译器 ----------
CC      := $(or $(shell which x86_64-elf-gcc 2>/dev/null), gcc)
LD      := $(or $(shell which x86_64-elf-ld  2>/dev/null), ld)
OBJCOPY := $(or $(shell which x86_64-elf-objcopy 2>/dev/null), objcopy)

QEMU := $(or $(shell which qemu-system-x86_64 2>/dev/null), /usr/bin/qemu-system-x86_64)

SRCDIR   := kernel
BUILDDIR := build
ARCH     ?= x86_64

KERNEL := $(BUILDDIR)/kernel.elf

# ---------- 编译标志（freestanding 裸机） ----------
# 关键：-mno-red-zone（长模式红区禁）、-mno-sse/-mgeneral-regs-only（内核态禁 SSE）、
#       -fno-pic/-fno-pie（位置无关禁，配合 Multiboot 固定载入 0x100000）
# 注意：保留 -fstack-protector-strong（main.c:stack_protect_init 依赖它插入 canary），
#       保留 -DMODULE_SIGN_CHECK（模块签名 fail-closed，与原 Makefile 行为一致）
CFLAGS_BASE := -ffreestanding -fno-pie -fno-pic -fstack-protector-strong \
               -m64 -mno-red-zone -mno-sse -mgeneral-regs-only \
               -std=gnu17 -Wall -Wextra -Ikernel/include \
               -DMODULE_SIGN_CHECK

CFLAGS_RELEASE := -O2
CFLAGS_DEBUG   := -g -O0 -DDEBUG

CFLAGS := $(CFLAGS_BASE) $(CFLAGS_RELEASE)

# 链接标志：显式 elf_x86_64（x86_64-elf-ld 默认即 elf_x86_64，显式更稳）
LDFLAGS := -nostdlib -m elf_x86_64 -T linker.ld

# ---------- 源码发现 ----------
K_C_SRCS := $(shell find $(SRCDIR) -type f -name '*.c' 2>/dev/null)
K_S_SRCS := $(shell find $(SRCDIR) arch/$(ARCH) -type f -name '*.S' 2>/dev/null)

OBJS := $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(K_C_SRCS))
OBJS += $(patsubst arch/%.S,$(BUILDDIR)/arch/%.o,$(filter arch/%,$(K_S_SRCS)))
OBJS += $(patsubst $(SRCDIR)/%.S,$(BUILDDIR)/%.o,$(filter $(SRCDIR)/%,$(K_S_SRCS)))

.DEFAULT_GOAL := all

.PHONY: all debug run iso clean

# ---------- 构建规则 ----------
all: $(KERNEL)

debug: CFLAGS := $(CFLAGS_BASE) $(CFLAGS_DEBUG)
debug: $(KERNEL)

$(BUILDDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/%.o: $(SRCDIR)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/arch/%.o: arch/%.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL): $(OBJS)
	@echo "  LD    $(KERNEL)"
	$(LD) $(LDFLAGS) -o $@ $^

# ---------- 运行：GRUB2 + ISO 引导 ----------
# 说明：QEMU 内置 multiboot 加载器（-kernel）拒绝 64 位 ELF 内核
# （"Cannot load x86-64 image"），因此必须走 GRUB2(multiboot2) + ISO 引导。
# WSL 内已装 grub-mkrescue/xorriso/mtools，可直接生成混合 ISO。
ISODIR := iso
ISO    := os.iso

iso: $(KERNEL)
	@echo "  ISO   $(ISO)"
	@mkdir -p $(ISODIR)/boot/grub
	cp $(KERNEL) $(ISODIR)/boot/kernel.elf
	printf 'set timeout=0\nset default=0\n\nmenuentry "AuroraOS" {\n    multiboot2 /boot/kernel.elf\n    boot\n}\n' > $(ISODIR)/boot/grub/grub.cfg
	grub-mkrescue -o $(ISO) $(ISODIR) 2>/dev/null

run: iso
	@echo "  QEMU  (GRUB2 multiboot2 + ISO)"
	$(QEMU) -m 256M -cdrom $(ISO) -nographic -no-reboot

clean:
	rm -rf $(BUILDDIR)
