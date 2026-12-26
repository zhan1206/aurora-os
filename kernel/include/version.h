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

#define AURORAOS_MAJOR      0
#define AURORAOS_MINOR      0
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
 * Source annotations for this batch read "FIXED (v4.10.1)".
 * v4.11.0 repairs the 2026-12-12 independent deep audit (12 P0 / 42 P1 /
 * 65 P2 / ~95 P3): the pipe() EFAULT rollback and half-failure paths that
 * double-freed pipe inodes (P0-1/P0-2), the user-pointer dereferences in
 * symlinkat/newfstatat (P0-3/P0-4), the TLB-shootdown give-up path that
 * freed pages a remote CPU still translated (P0-5, plus an exception-table
 * fixup layer so user copies can no longer panic the kernel on a racing
 * munmap), the panic-frame enum that had been two slots behind the assembly
 * frame since v4.9.3 (P0-6), fsck_fat32's fixed 512-byte sector buffer and
 * LBA arithmetic (P0-7), the lock-less GUI compositor (P0-8), xHCI timeout /
 * USB unplug lifespans (P0-9/P0-10), the unlocked shared fd-table mutations
 * (P0-11) and the leaked Secure Boot platform test keys (P0-12).  The P1
 * batch fixes the poll/EINTR, rlimit, journal-owner, FAT32/EXT2 lock scope,
 * W^X, module-lock, IPv6 parser, TCP reliability, ld.so slot and kernel
 * shell borrowed-inode defects; P2/P3 items are listed in the changelog.
 * Source annotations for this batch read "FIXED (v4.11.0)".
 * v4.12.0 closes everything the 2026-12-12 verification of that batch left
 * open.  Of its §8 list ("problems introduced or exposed by the repair
 * itself") all 16 items are addressed: the vfork lost-wakeup window made
 * sharper by the v4.11.0 reordering (task_block_current_unless() re-tests the
 * handshake inside the rq->lock critical section that publishes BLOCKED, and
 * the wakeup is gated on the pid of the child this vfork is actually waiting
 * for), the last raw stac/memcpy user write (signal.c's sigframe now goes
 * through the exception-table primitive), the four FAT32 spinlocks that
 * spanned sleepable disk I/O (replaced by a shared blocking sleep_mutex_t,
 * which also turned block_dev's LIFO waiter list into a FIFO one), the
 * Secure Boot toolchain's rotate-without-payload hole (revocation entries
 * now carry the certificate themselves and enroll fails closed instead of
 * emitting a dbx.auth that silently omits a revocation), recv()/recvfrom()
 * false EOFs, the two contradictory irqsave orderings (unified on CLI-first;
 * "lock then cli" lets an IRQ be mistaken for recursion and walk into the
 * critical section), the dropped FIN when the TX queue was full, the global
 * task ceiling that let one process starve the system (per-thread-group cap,
 * EAGAIN vs ENOMEM), fd_udp_set_port's unlocked slot write, the misleading
 * compositor "damage consumed" comment, and the deferred-TLB counters that
 * the ledger claimed were visible in /proc (now /proc/tlb).  The five items
 * the verifier downgraded to "partially fixed" (P1-1, P1-9, P1-20, P1-36,
 * P2-15) are finished.  P3 work in the same pass: FIONREAD reports real
 * available bytes, kill(-pgid)/kill(0)/kill(-1) and the kill(pid,0) liveness
 * probe follow POSIX (with per-target authority checks), strtok_r(), the dead
 * UDP fd-encoding macros are gone, /dev/random is a genuinely blocking device
 * over the ChaCha20 pool instead of a second name for /dev/urandom (and no
 * longer a TSC-seeded xorshift), the lock screen requires a passphrase,
 * dynamic exec forwards argv, PAGE_SIZE has one definition, the MCS holder
 * frames are stamped before a diagnostic can read them as all-zero, and
 * kmalloc carries the malloc attribute.  Structural refactors the report asks
 * for (fs lookup dual-write, the fs.h/fat32.h reshape, the seven emit_dirent
 * copies, the ECDSA/ASN.1/RFC-6979 hardening) remain registered as open work
 * in LIMITATIONS.md rather than being claimed as done.
 * Source annotations for this batch read "FIXED (v4.12.0)".
 * v4.14.0 is the first-release repair batch driven by the 2026-12-19
 * "首发正式版·终极审查报告" (4 P0 blockers, 10 P1 items and the key P2
 * findings, plus the release-process hygiene items).  The four P0 fixes
 * are the journal commit-record stack over-read, the dead journal dirty
 * recovery path, the guest/root privilege boundary (guest sessions now
 * really run as uid 1000 with no capabilities) and the missing FPU restore
 * on a task's first run.  The per-item list lives in CHANGELOG.md; what is
 * still open is registered in LIMITATIONS.md.  The same batch corrects the
 * UEFI/ISO GRUB video path, pins squashfs/ISO timestamps, fixes the stale
 * serial-build comment and brings version.h / README / CHANGELOG back into
 * agreement on v4.14.0.
 * Source annotations for this batch read "FIXED (v4.14.0)".
 * v4.15.0 is the release-blocker repair batch driven by the 2026-12-19
 * "AuroraOS v4.14.0 首发正式版 · 终极发布审查报告" (3 P0, 11 P1, 19 P2,
 * 24 P3 + release-artifact remediation): kernel-mode COW faults on user
 * pages (fork + read() back-fill), ext2 directory-walk infinite loops,
 * journaled ext2_create rollback, journal ring-full ambiguity, O_APPEND
 * atomicity, mknod DAC, syslog privilege, kernel-mode demand paging for
 * user copies, journal-before-mount ordering, pthread cond cancellation,
 * AF_UNIX DAC, xHCI event copy under lock, GUI framebuffer page leak,
 * NVMe teardown fence, and the release pipeline itself (signed module
 * asset, SHA256SUMS, QA gates on tags, reproducible-build wording).
 * The per-item list lives in CHANGELOG.md; residual limits are registered
 * in LIMITATIONS.md.  Source annotations for this batch read
 * "FIXED (v4.15.0)".
 * v4.15.1 (2026-12-25) is the full remediation of the independent final
 * review of the v4.15.0 release (2 P0, 11 P1, 12 P2, 30 P3): thread-group
 * exit semantics / COW PML4 lifetime (leader exiting before workers no
 * longer frees the shared address space), ext2/FAT32 POSIX unlink-while-open
 * (inode/cluster reference tracking and deferred release), fcntl F_SETFL
 * mask, timer-IRQ user-return signal/preemption checkpoint, VFS search (X)
 * permission, mprotect huge-page split + COW-safe write grants, swap-in CAS
 * race retry, real ftruncate for ext2/FAT32, persistent ext2 chmod/chown,
 * sticky-bit enforcement, selftest VMA/ext2-mount leaks, xHCI event queue
 * and wait fixes, IPv4 fragment send errors, GUI ownership by thread group,
 * and release/CI/doc evidence repairs.  Source annotations for this batch
 * read "FIXED (v4.15.1)".
 * v0.0.1 (2026-12-26) is the first public official release.  Its code is
 * the v4.15.1 tree; the version number restarts for the public release and
 * the v4.x line stays as the internal development numbering, so the source
 * annotations up to v4.15.1 are legacy and the changelog archive keeps
 * every v4.x entry.  No kernel behaviour changed in this batch: the
 * evidence logs are tracked with the tree, the release notes carry the
 * hardware/key/performance declarations, and the reproducible build was
 * re-run on the tagged commit. */
#define AURORAOS_VERSION    "AuroraOS v0.0.1"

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
