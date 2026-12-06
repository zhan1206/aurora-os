# LDSO (v4.2.6)
# AuroraOS Dynamic Linker (ld.so) Makefile
# Builds a position-independent shared library that serves as the
# user-space ELF interpreter for dynamically linked executables.
#
# Usage:
#   make -f Makefile          - build ld.so
#   make -f Makefile clean    - remove build artifacts

CC       := x86_64-linux-gnu-gcc
LD       := x86_64-linux-gnu-ld
STRIP    := x86_64-linux-gnu-strip

# Fall back to native tools if cross-compiler not found
ifeq ($(shell which $(CC) 2>/dev/null),)
  CC := gcc
endif
ifeq ($(shell which $(LD) 2>/dev/null),)
  LD := ld
endif
ifeq ($(shell which $(STRIP) 2>/dev/null),)
  STRIP := strip
endif

# Build flags: position-independent, freestanding, optimized.
# FIXED (v4.6.0): RPT-S14.2 - keep these identical to userspace/Makefile's
# LDSO_CFLAGS so the kernel's -mno-sse/-mno-red-zone user-entry contract is
# never violated by one of the two build entry points.
# FIXED (v4.9.3): LDSO-FLAGS — the option string is now byte-identical to
# userspace/Makefile's LDSO_CFLAGS and the root Makefile's LDSO_CFLAGS
# (the local include path moved to the compile rule, where it belongs).
CFLAGS  := -fPIC -ffreestanding -nostdlib -fno-stack-protector \
           -mno-sse -mno-mmx -mno-80387 -mgeneral-regs-only \
           -mno-red-zone -O2 -std=gnu17 -Wall -Wextra
LDFLAGS := -nostdlib -shared -Bsymbolic

TARGET  := ld.so
SRCS    := ld-so.c
OBJS    := ld-so.o

.PHONY: all clean

all: $(TARGET)

ld-so.o: ld-so.c ld-so.h
	$(CC) $(CFLAGS) -I. -c $< -o $@

$(TARGET): $(OBJS)
	$(LD) $(LDFLAGS) -o $@ $^
	$(STRIP) --strip-all $@ 2>/dev/null || true

clean:
	rm -f $(OBJS) $(TARGET)