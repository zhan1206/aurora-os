<!-- FIXED (v4.3.6): DOC-001 -->
# AuroraOS Architecture Design Decisions

> 文档基线 v4.6.0：第 1、2、5、6 节按代码事实重写（模块签名默认开发公钥、
> AP 不执行任务、seccomp 64 位边界、KASLR 未实现）。

## 1. Module Signing: ECDSA P-256

### Decision
Use ECDSA on the NIST P-256 (secp256r1) curve for kernel module signature verification.

### Rationale
- P-256 offers 128-bit security level, sufficient for hobby OS
- ECDSA signatures are compact (64 bytes for r||s)
- No external dependencies: all big-integer and EC operations are self-implemented
- Replaced XOR-based placeholder (v4.2.0)

### Implementation
- File: `kernel/module_sign.c` (1300+ lines)
- SHA-256 hash of module data
- ECDSA_verify(P256, pubkey, SHA-256(data), (r, s))
- Solinas reduction for fast modular arithmetic
- Compile-time public key, injectable via `-DMODULE_PUBKEY_QX0..QY3`
  (`build/pubkey.h`, generated offline by `tools/module_sign.py --emit-header`)
- Enabled via `-DMODULE_SIGN_CHECK` in Makefile
- **Default key is the unprovisioned development value (0xDEADBEEF...)**, so
  verification fails closed until a real key is injected.  Earlier revisions
  generated a key pair at boot and discarded the private half; that made every
  externally-signed module unloadable, so it was removed (v4.6.0, RPT-§4.10/§16.4).

### Limitations
- Private key management is external (`tools/module_sign.py` performs signing
  offline; private keys must never be committed)
- No CRL/revocation mechanism
- No key rotation support

## 2. SMP Scheduling: Per-CPU Run Queues, Real AP Scheduling

### Decision (v4.7.5)
Every online CPU owns a run queue and drains it with its own `schedule()` loop.
APs are full scheduler owners, not parked interrupt sinks.

### Rationale
- A task only ever executes the kernel stack published for its CPU, so each CPU
  must publish its own `current`, idle context, `kernel_stack` and TSS.RSP0.
- Cross-CPU wakeups must target the owning CPU (IPI_RESCHED), and a reschedule
  request is per-CPU (`cpu_data.resched_pending`) — a global flag lets the wrong
  CPU reschedule while the CPU with new work keeps running.
- Migration must never resume a live stack elsewhere: `task_struct.on_cpu`
  marks a task that is executing (or already committed to run).  Work stealing
  and affinity migration refuse anything with `on_cpu != 0`.
- A donor keeps at least one runnable task; otherwise two idle CPUs steal the
  same task back and forth without making progress.

### Implementation
- File: `kernel/smp.c`, `kernel/sched.c`
- `ap_idle_loop()`: adopts the AP's own idle task and calls `schedule()`
- `schedule()`: picks from the local rb-tree; when the CPU is about to idle it
  calls `smp_schedule()` (pull-based steal, two rq locks in CPU-id order)
- `task_wakeup()`: inserts on the owner CPU and sends IPI_RESCHED; honors affinity
- `smp_migrate_task()`: atomic move of a READY task (used by `sched_setaffinity`)
- Per-CPU MSR/CR setup in `ap_entry()`: EFER/STAR/LSTAR/FMASK and
  CR0/CR4 (OSFXSR, SMEP/SMAP) are per-core and were previously BSP-only

### Limitations
- A RUNNING task cannot be migrated (no stop-the-world IPI protocol); affinity
  changes take effect at its next wakeup
- No NUMA awareness, no periodic load balancer, no RT classes
- Preemption still happens at syscall-return checkpoints, not on every IRET

## 3. TCP Congestion Control: NewReno

### Decision
Implement NewReno as the primary congestion control algorithm.

### Rationale
- NewReno is simple, well-understood, and widely deployed
- Handles partial ACKs in Fast Recovery (unlike basic Reno)
- Sufficient for hobby OS networking needs

### Implementation
- File: `kernel/net/tcp_cong.c`
- States: SLOW_START, AVOIDANCE, FAST_RECOVERY, LOSS
- SACK support for selective acknowledgment
- RTT estimation via EWMA
- Retransmit timeout with exponential backoff

### Limitations
- No CUBIC or BBR
- No ECN support
- No pacing

## 4. BSS Stack Overflow: Root Cause Fix

### Decision
Move kernel stack from .bss to a separate .stack section with guard page.

### Rationale
- Original 32KB stack in .bss overflowed into adjacent BSS variables
- This caused BUG-CURRENT-NULL and BUG-CR3-CACHE
- Moving to .stack section with 64KB + 4KB guard page prevents overflow

### Implementation
- File: `linker.ld` — `.stack` section after `.bss`, 4KB guard page
- File: `kernel/entry.S` — stack canary 0xDEAD0000BEEFCAFE at boot
- File: `kernel/sched.c` — canary check in scheduler_init() and schedule()

## 5. Seccomp: Per-Task BPF Filter

### Decision
Per-task seccomp filter using BPF bytecode, installed via prctl(PR_SET_SECCOMP).

### Rationale
- Thread-safe: per-task filter storage with seccomp_lock
- BPF provides flexible filtering (syscall number + arguments)
- Minimal overhead: check at syscall entry point

### Implementation
- File: `kernel/seccomp.c`
- `prctl(PR_SET_SECCOMP, filter_ptr)` installs filter
- `seccomp_check(task, syscall_num, args)` called at syscall entry
- Bounds/limit comparisons are 64-bit (v4.6.0 fixed a 32-bit wrap that let
  oversized syscall-number/instruction-pointer values bypass the checks)
- Returns SECCOMP_RET_ALLOW or SECCOMP_RET_KILL
- Scope: only tasks that install a filter are filtered; there is no TSYNC or
  thread-inheritance model

## 6. KASLR: Deliberately Not Implemented

### Decision
Do **not** randomize the kernel .text/.data base.  Only user-space ASLR (stack,
mmap base, PIE load base) is implemented.

### Rationale
- The kernel is linked as a non-PIE image at a fixed physical address and is
  identity-mapped; there is no `.rela.dyn` processing at boot.
- Generating a "kernel slide" that nothing consumes produced a false security
  claim (the boot banner used to announce KASLR).  Honest reporting replaces it.

### Implementation
- File: `kernel/aslr.c`
- `kaslr_init()` logs `KASLR: not applied — ...` and leaves `kaslr_offset = 0`
- `kaslr_get_slide()` returns 0; `kaslr_apply_slide()` is the identity
- A real implementation needs: PIE kernel link, random physical load address,
  and relocation processing — tracked as future work, not claimed today.

## 7. User Memory Access: Safe Copy Wrappers

### Decision
All copy_from_user/copy_to_user must go through safe_copy_* wrappers that validate pointer ranges.

### Rationale
- Prevents TOCTOU attacks
- Catches NULL pointer dereferences
- Prevents kernel address space access through user pointers

### Implementation
- File: `kernel/include/user_access.h`
- `validate_user_range()`: checks NULL, kernel-space, overflow
- `safe_copy_from_user()` / `safe_copy_to_user()`: validated wrappers

## 8. Panic: Register Dump + Stack Backtrace

### Decision
On kernel panic, dump all registers and walk the stack frame chain.

### Rationale
- Essential for debugging
- Frame pointer walking works with -fno-omit-frame-pointer
- No external debugger needed for basic crash analysis

### Implementation
- File: `kernel/panic.c`
- `panic_dump_registers()`: CR2, CR3, RIP, RSP, RBP
- `panic_stack_backtrace()`: walk frame pointer chain (max 32 frames)
- `panic_crash_dump()`: unified crash dump with all information