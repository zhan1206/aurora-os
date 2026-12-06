/*
 * version.h - AuroraOS version management
 *
 * Provides version information for the kernel and build system.
 * Version format: MAJOR.MINOR.PATCH
 *
 * The build system auto-generates BUILD_DATE and GIT_HASH from
 * the build environment. If not available, defaults are used.
 */
#ifndef VERSION_H
#define VERSION_H

#define AURORAOS_MAJOR      4
#define AURORAOS_MINOR      10
#define AURORAOS_PATCH      1

/* Version is the single source of truth for the boot banner, uname and
 * /proc/version.  Keep it in sync with CHANGELOG.md and the
 * "FIXED (vX.Y.Z)" annotations in the source.
 *
 * History: the tree carried v4.5.2 fix annotations while still reporting
 * v4.5.1 here, and CHANGELOG.md had no v4.5.2 entry at all, so one source
 * tree answered "what version is this?" three different ways (audit
 * finding V-10).  v4.6.0 was the deep-audit repair release; v4.7.0 fixed
 * the boot-time panic, the SMP TLB deadlock, syscall return values, the
 * second-exec crash and the virtio-net transport.  v4.7.1 is the
 * verification-report repair: user-triggerable kernel panics, the EFI
 * boot chain (now actually boots under OVMF), PS/2 keyboard delivery via
 * the IOAPIC, the echo-server lifetime, journal ring wrap and the
 * documentation/claim audit.  v4.7.2 repairs the 2026-10-30 deep-audit
 * findings: the waitpid(-1) console hang, the doubled wall clock, the
 * mprotect/sbrk correctness bugs, the EFI-path selftest baseline and the
 * test/build tooling that reported success without testing anything.
 * v4.7.3 repairs the 2026-10-30 verification findings: scheduler starvation
 * after exec, the NVMe BAR/queue crash, the dead hash stamp, CRLF litter,
 * head/tail -N parsing and the unpopulated /proc files.
 * v4.7.5 completes per-CPU scheduling: every online CPU owns its run queue,
 * idle context and scheduler loop, APs really execute tasks, and work
 * stealing / affinity migration are wired and verified on -smp 1/2/4/8.
 * v4.7.9 closes the four remaining UEFI items from the v4.7.8 report: the
 * Runtime Services handoff (SetVirtualAddressMap + a real kernel call layer),
 * GOP pixel formats other than 32bpp BGRA (24bpp/16bpp/BitMask, plus a
 * kernel-half framebuffer mapping so drawing keeps working after exec()),
 * self-written signed-kernel verification (SHA-256 + RSA-2048) and
 * multi-ESP/multi-path kernel discovery in the loader.
 * v4.8.0 clears the entire S-level 1.0 backlog from
 * docs/RELEASE-1.0-BACKLOG.md (S1-S10): GUI mouse/PS2+HID input wiring, a
 * working KGDB GDB-RSP target over the second serial port, the IPv6 receive
 * path with ping6/ICMPv6 echo, production-key module delivery (signed
 * /mod_hello.ko in the image), ext2 disk root (root=ext2 + disk.img),
 * squashfs delivery as a Multiboot2 module, timezone-aware date (+ /etc/
 * localtime), /proc/efi runtime-service status, userspace-shell command
 * parity (32 commands), and the artifact-driven `make doc-check` gate.
 * v4.9.0 finishes the M-series branch: the 10 ms system-call latency
 * (schedule() no longer hands the CPU to idle on every syscall), M3's
 * user-space 100000 socketpair+close, M4 CLONE_VM threads, the KASLR
 * image-reservation and pipe inode-leak fixes that made the 100k stress test
 * stable, a blocking connect() that really waits for the handshake, and a
 * self-developed pthread layer (create/join/TLS/mutex/deferred cancel).
 * v4.9.2 repairs everything the third-party 1.0 acceptance report left open:
 * P0-2 single-CPU console input (COM1 RX interrupt + a poll-liveness budget
 * for the single-core scheduler shortcut), P2-1 guest TCP loopback
 * (INADDR_ANY bind + the accepted socket takes the reached address), and M8's
 * real 16bpp scanout (Bochs VBE DISPI mode set, plus the Multiboot2
 * framebuffer-mask fix that had made every 16bpp descriptor invalid).
 * v4.10.0 is the 1.0 release-candidate repair batch: the multi-core syscall
 * latency (the single-core scheduler shortcut now applies on every CPU, with
 * per-CPU vruntime inheritance), the SMP fork frame race that made L8 crash
 * on multi-core boots, CLONE_FILES thread-group semantics, IPv6 NDP
 * recursion, GUI_FILL heap overrun, capability reference leak, mprotect
 * locking/TLB shootdown, ramfs/tmpfs ftruncate overflow, journal capacity
 * bypass, rmdir("..") metadata corruption, the two syscall ABI headers, the
 * pthread condition-variable/cleanup/attribute surface, and the documentation
 * claims that contradicted the code (KASLR, selftest counts, ABI conflicts).
 * Source annotations for this batch read "FIXED (1.0)".
 * v4.9.3 repairs the external-audit findings: squashfs-tools added to every
 * build environment (Dockerfile, CI workflows, build.sh, README), the
 * BUILD_DATE/GIT_HASH -D injection that version.h always claimed but the
 * Makefile never performed (SOURCE_DATE_EPOCH honoured), the ld.so flag
 * drift, the kernel-shell command count, the stale KASLR / ENOSYS /
 * CLONE_VM / AF_UNIX documentation, and the user-space libc sprintf %s,
 * stdio buffering and getenv/setenv defects.
 * v4.10.1 repairs the 2026-12-06 third-party acceptance regression: the
 * single-core syscall latency regression (the v4.10.0 "no other runnable
 * task" gate was always false on one CPU because the echo service is
 * permanently READY), the raw #PF COM1 diagnostic that printed on every
 * handled COW fault (now behind PF_RAW_DIAG), the doc-check WARN residue,
 * and the v4.6 SMP exec-frame race that could permanently lose a CPU
 * (user_trampoline hlt loop with IF=0) on roughly one in four -smp 4 boots.
 * Source annotations for this batch read "FIXED (v4.10.1)". */
#define AURORAOS_VERSION    "AuroraOS v4.10.1"

/* These are set by the Makefile via -D flags */
#ifndef BUILD_DATE
#define BUILD_DATE          __DATE__
#endif

#ifndef GIT_HASH
#define GIT_HASH            "unknown"
#endif

#ifndef BUILD_TYPE
#define BUILD_TYPE          "release"
#endif

/* FIXED (v4.4.1): BUILD-09 — Reproducible build via SOURCE_DATE_EPOCH */
/* FIXED (v4.5.1): P4-VERSION — guard every BUILD_DATE/BUILD_TIME define
 * with #ifndef: the Makefile already injects -DBUILD_DATE=... and the
 * unguarded redefinition produced a warning on every build. */
#ifdef BUILD_EPOCH
  /* Deterministic build: use the provided epoch */
  #ifndef BUILD_DATE
    #define BUILD_DATE        __DATE__
  #endif
  #ifndef BUILD_TIME
    #define BUILD_TIME        __TIME__
  #endif
  #define BUILD_EPOCH_VAL     BUILD_EPOCH
#else
  /* Normal build: use compiler date/time */
  #ifndef BUILD_DATE
    #define BUILD_DATE        __DATE__
  #endif
  #ifndef BUILD_TIME
    #define BUILD_TIME        __TIME__
  #endif
  #define BUILD_EPOCH_VAL     0
#endif

/* Full version string for display */
#define AURORAOS_FULL_VERSION   AURORAOS_VERSION " (" BUILD_TYPE ", " BUILD_DATE ")"

/* GitHub repository URL for update checks */
#define AURORAOS_REPO_URL       "https://github.com/zhan1206/aurora-os"
#define AURORAOS_REPO_API       "https://api.github.com/repos/zhan1206/aurora-os/releases/latest"

#endif /* VERSION_H */