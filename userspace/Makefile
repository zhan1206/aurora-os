# ================================================================
# AuroraOS user-space build (single authoritative entry point)
#
# Usage (from this directory):
#   make                 - build every user program
#   make check           - compile-only syntax check with the host compiler
#   make clean
#
# Usage (from the repository root):
#   make -C userspace
#
# FIXED (v4.6.0): RPT-S14.3 - this Makefile used to build only `hello`.
# user/{cat,echo,ls} were dead code (no build entry anywhere), the ld.so
# flags drifted from the kernel's -mno-sse/-mno-red-zone contract, and the
# root Makefile carried a second, divergent copy of these rules.  Every
# user-space artifact is now built here, with the same flags the kernel's
# ELF loader/entry contract requires:
#   -mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only -mno-red-zone
# (the kernel switches stacks around the user entry and keeps user code out
# of SSE state; see .review/审查报告.md sections 4.14/14.3).
# ================================================================

CC ?= $(or $(shell which x86_64-linux-gnu-gcc 2>/dev/null), gcc)

USER_CFLAGS := -O2 -nostdlib -ffreestanding -fno-stack-protector \
               -fno-pie -fno-pic \
               -mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only \
               -mno-red-zone -std=gnu17 -Wall -Wextra
# FIXED (v4.6.0): RPT-§4.1 — user images must start above the kernel's shared
# 0-1GiB identity map (map_page() refuses lower user pages).  Stay below 4GiB
# so R_X86_64_32 absolute relocations in non-PIE code remain representable.
USER_LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x40000000

PIC_CFLAGS := $(filter-out -fno-pie -fno-pic,$(USER_CFLAGS)) -fPIC

# ld.so is a shared object, not an executable; its flags are kept identical
# to the historical ld-so/Makefile so the kernel's PT_INTERP loader sees the
# same kind of image.
# FIXED (v4.9.3): LDSO-FLAGS — this is the canonical ld.so option set (see
# the root Makefile's LDSO_CFLAGS); userspace/ld-so/Makefile carries the same
# string.  They must not drift again: the root rule used to omit
# -mno-mmx -mno-80387 -Wall -Wextra.
LDSO_CFLAGS := -fPIC -ffreestanding -nostdlib -fno-stack-protector \
               -mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only \
               -mno-red-zone -O2 -std=gnu17 -Wall -Wextra

PROGS := hello shell syscall_test cat echo ls edit

.PHONY: all clean check libs ldso

all: $(PROGS) ldso libdyn.so dynhello

# ---- statically linked libc programs (libc.c is linked exactly once) ----
hello: hello.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ hello.c libc.c

shell: shell.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ shell.c libc.c

# L3: the reference GUI application (window + mapped buffer + event loop)
edit: edit.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ edit.c libc.c

syscall_test: syscall_test.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ syscall_test.c libc.c

cat: ../user/cat.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ ../user/cat.c libc.c

echo: ../user/echo.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ ../user/echo.c libc.c

ls: ../user/ls.c libc.c libc.h
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ ../user/ls.c libc.c

# ---- dynamic-linking chain: libdyn.so <- dynhello (PT_INTERP /ld.so) ----
libdyn.so: libdyn.c
	$(CC) $(PIC_CFLAGS) -shared -Wl,-soname,libdyn.so -o $@ libdyn.c

dynhello: dynhello.c libdyn.so
	$(CC) $(PIC_CFLAGS) -pie -Wl,--dynamic-linker=/ld.so -Wl,-e,_start \
		-Wl,-rpath-link,. -o $@ dynhello.c -L. -ldyn

# ---- dynamic linker ----
ldso: ld-so/ld.so

ld-so/ld.so: ld-so/ld-so.c ld-so/ld-so.h
	$(CC) $(LDSO_CFLAGS) -Ild-so -shared -Bsymbolic -Wl,-soname,ld.so \
		-o $@ ld-so/ld-so.c

# Host-side compile check (the authoritative build runs in WSL).
check:
	$(CC) $(USER_CFLAGS) -fsyntax-only libc.c hello.c shell.c syscall_test.c \
		../user/cat.c ../user/echo.c ../user/ls.c
	$(CC) $(LDSO_CFLAGS) -fsyntax-only -Ild-so ld-so/ld-so.c
	$(CC) $(PIC_CFLAGS) -fsyntax-only libdyn.c dynhello.c

clean:
	rm -f hello shell syscall_test libdyn.so dynhello cat echo ls \
	      ld-so/ld.so ld-so/ld-so.o
