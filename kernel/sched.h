/*
 * sched.h - Process/task control block and scheduler interface
 *
 * Architecture:
 *   - Tasks are organized in a circular linked list (ready queue).
 *   - PID 0: idle task (always READY, loops with HLT).
 *   - PID 1: init task (never runs, reaps orphaned children).
 *   - PIDs 2+: user tasks, allocated via bitmap for O(1) lookup.
 *   - Scheduling: VRFair (CFS/EEVDF-inspired) with vruntime tracking.
 *     Falls back to Round-Robin for compatibility.
 *   - Per-task errno (t_errno) for thread safety.
 *   - COW-aware fork: child shares parent's user pages via clone_current_pml4().
 *   - waitpid: true blocking via TASK_BLOCKED; child exit wakes parent.
 *
 * Locking:
 *   - Single-core: no locks needed for scheduler data structures.
 *   - Interrupt safety: schedule() is called from yield() (syscall
 *     context), check_resched() (syscall return path) or preempt_enable().
 *
 * FIXED (v4.1.4): Added VMA (Virtual Memory Area) tracking to prevent
 *   lazy allocation from bypassing guard pages.  The page fault handler
 *   now checks that the fault address falls within a registered VMA
 *   before allocating a page.  (BUG 3.1)
 */
#ifndef SCHED_H
#define SCHED_H

#include <stdint.h>
#include <stddef.h>
#include "types.h"
#include "rbtree.h"
#include "include/trapframe.h"

struct file;  /* FIXED (v4.5.1): P1-MMAP-FILE — forward decl for vm_area */
/* FIXED (1.0): CLONE_FILES — refcounted descriptor table (kernel/file.c). */
struct fd_table_shared;

#define MAX_FDS 16
#define FD_CLOEXEC   1   /* FIXED (v4.5.0): P0-23 — close-on-exec flag */

/* Spinlock: MCS queued lock in mcs_lock.h (MCS-001, v4.5.1); this
 * header no longer defines its own copy. */
#include "mcs_lock.h"

/* CFS/EEVDF-inspired scheduling constants */
#define BASE_SLICE 10  /* base time slice in ticks */

/* Task kernel stack size.
 *
 * History: 4KB was too small (selftest overflowed it silently); 16KB was
 * still too small for the exec chain.  The v3 audit measured the kernel
 * shell's exec path at ~20KB of stack (shell_execute buffers + path
 * resolution + exec_elf's header/segment work inside a 16KB stack), i.e.
 * it already ran past the stack bottom before calling into the loader.
 * Whether that crashed depended on what the overflow landed on, which is
 * why `exec hello` panicked only sometimes (audit finding V-01).
 *
 * 32KB (order 3, 8 pages) with one guard page at the bottom gives 28KB of
 * usable stack and turns any future overflow into a clean page fault at
 * the guard instead of silent corruption of an adjacent kernel object.
 * KERNEL_STACK_GUARD_BYTES is carved out of the allocation. */
#define KERNEL_STACK_SIZE       32768   /* 32 KB allocation per task */
#define KERNEL_STACK_ORDER      3       /* 8 pages */
#define KERNEL_STACK_GUARD_SIZE 4096    /* unmapped page below the stack */

/* Task states */
typedef enum {
    TASK_RUNNING = 0,  /* currently executing */
    TASK_READY   = 1,  /* runnable, in ready queue */
    TASK_BLOCKED = 2,  /* waiting for event (includes SIGSTOP-stopped tasks) */
    TASK_ZOMBIE  = 3,  /* exited, awaiting parent waitpid */
    TASK_DEAD    = 4,  /* fully cleaned up */
} task_state_t;

/* Task flags */
#define TASK_SECCOMP  0x100  /* task has seccomp filter installed */

/* Resource limit indices (rlimit_cur/rlimit_max arrays in task_struct) */
#define RLIMIT_CPU      0
#define RLIMIT_DATA     2
#define RLIMIT_STACK    3
#define RLIMIT_NOFILE   7
#define RLIMIT_AS       9
#define RLIMIT_NLIMITS  16     /* FIXED (v4.2.7): BUG-PRLIMIT-BOUNDS — max rlimit array size */

/* Forward declaration for linked list */
struct task_struct;

/* Children list node */
struct child_node {
    struct task_struct *child;
    struct child_node *next;
};

/*
 * Virtual Memory Area (VMA) - tracks a contiguous region of virtual
 * address space with uniform permissions.  Used by the page fault
 * handler to validate fault addresses before lazy allocation.
 *
 * FIXED (v4.1.4): Added to prevent lazy allocation from bypassing
 * guard pages.  (BUG 3.1)
 */
#define VM_READ       0x1
#define VM_WRITE      0x2
#define VM_EXEC       0x4
#define VM_GROWSDOWN  0x100   /* stack-like: grows downward on fault */
#define VM_SHM        0x200   /* System V shared memory (swap must skip) */

struct vm_area {
    uint64_t vm_start;        /* start address (page-aligned) */
    uint64_t vm_end;          /* end address (page-aligned, exclusive) */
    uint64_t vm_flags;        /* VM_* flags */
    /* FIXED (v4.5.1): P1-MMAP-FILE — file backing for mmap()d regions.
     * vm_file is NULL for anonymous mappings.  vm_offset is the byte
     * offset into the file for vm_start.  vm_shared selects MAP_SHARED
     * write-back semantics (munmap/msync flush dirty pages to the
     * file); MAP_PRIVATE never writes back. */
    struct file *vm_file;
    uint64_t     vm_offset;
    int          vm_shared;
    struct vm_area *next;     /* linked list */
};

/* Task control block */
struct task_struct {
    /* --- Context --- */
    uint64_t *rsp;             /* saved stack pointer */
    uint64_t  cr3;             /* physical PML4 base for this task */
    void     *stack_phys;      /* kernel stack page (from create_task, freed at exit) */
    void     *stack_phys2;     /* user stack second page (for freeing) */
    /* FIXED (v4.5.0): P0-2 — user_stack_phys: user stack FIRST page.
     * Previously create_user_task_from_entry() stored both user pages
     * in stack_phys/stack_phys2, clobbering the kernel stack pointer
     * (leak + wrong kernel_stack for syscall entry). */
    void     *user_stack_phys; /* user stack first page (for freeing) */
    struct trapframe *current_tf; /* FIXED (v4.1.4): per-task trapframe ptr (was global, BUG 4.4)
                                   * FIXED (v4.1.6): changed from void* to proper type (BUG 6.2) */

    /* --- Identity --- */
    int       pid;             /* task ID (what clone returns; per-thread) */
    /*
     * FIXED (1.0): THREAD-GROUP — thread group id.
     *
     * `pid` identifies a single task (a thread), which is what clone()
     * returns and what CLONE_CHILD_SETTID writes.  POSIX signal delivery is
     * per *process*: kill(pid) must reach every thread of the group, and
     * SIGTERM sent to the leader must terminate its threads too.  tgid is
     * the leader's pid and is inherited by every thread created from it.
     * Process creation (fork/clone without CLONE_THREAD) starts a new group.
     */
    int       tgid;            /* thread group ID (== leader's pid) */
    char      name[32];        /* process name */
    /* FIXED (v4.3.9): BUILD-02 — Add UID/GID fields to task_struct */
    uint32_t  uid;             /* User ID */
    uint32_t  gid;             /* Group ID */
    uint32_t  euid;            /* Effective UID */
    uint32_t  egid;            /* Effective GID */
    /* FIXED (v4.5.1): SEC-IDS — saved UID/GID for setresuid/setresgid.
     * Previously the setres* syscalls were no-ops and getres* returned
     * hardcoded zeros, so capability.c's euid checks were meaningless. */
    uint32_t  suid;            /* Saved UID */
    uint32_t  sgid;            /* Saved GID */
    /* FIXED (v4.5.1): P0-PGID — process group and session ids.
     * Defaults: pgid = own pid at creation (no job control inheritance
     * yet, see sys_setpgid); session_id = own pid (see sys_setsid). */
    int       pgid;            /* process group ID */
    int       session_id;      /* session ID */

    /* --- State machine --- */
    task_state_t state;        /* current task state */
    int       exit_code;       /* exit status (valid when ZOMBIE) */

    /* --- Process tree --- */
    struct task_struct *parent;          /* parent process */
    struct child_node   *children;       /* linked list of children */
    struct task_struct  *sibling_next;   /* next sibling */

    /* --- Scheduling --- */
    struct task_struct *next;  /* ready queue link (circular, kept for compatibility) */
    struct rb_node    rb_node; /* red-black tree node for vruntime-ordered ready queue */
    int       priority;        /* scheduling priority (0=lowest, 255=highest) */
    int       time_slice;      /* remaining ticks in current time slice */
    int       cpu_mask;        /* allowed CPU mask (bitmap, for SMP) */
    int       cpu_id;          /* FIXED (v4.3.4): SMP-001 — CPU this task is assigned to */
    /* FIXED (v4.7.5): on_cpu = CPU id + 1 while this task is EXECUTING on a
     * CPU (or selected to run there and not yet switched away); 0 otherwise.
     *
     * state alone cannot answer this: check_resched()/yield() mark a task
     * TASK_READY before schedule() actually saves its context, so during
     * that window it is still running on its kernel stack while sitting in
     * the ready tree.  A cross-CPU stealer used to pick it up in that window
     * and resume the same stack on another core — observed on -smp 4 as
     * "KERNEL PANIC: Unhandled exception 6 (#UD) at RIP=0x200002f" (execution
     * ran into the multiboot header).  Work stealing and migration now
     * require on_cpu == 0. */
    int       on_cpu;
    uint64_t  vruntime;        /* virtual runtime for CFS/EEVDF fair scheduling */
    int       need_resched;    /* set to 1 when this task should be preempted */
    int       preempt_count;   /* preemption disable count (>0 = preemption disabled) */
    /* FIXED (v4.6.0): RPT-§6.1 — explicit ready-tree membership.
     * task_block_current()/task_wakeup() are the only legal ownership
     * transfer points; keeping this flag lets them be idempotent and
     * prevents rb_insert()/rb_erase() on a node that is already
     * (un)linked (the v4.5.x "wakeup before schedule erased" double
     * insertion corrupted the RB tree).  Protected by rq->lock. */
    int       in_ready_tree;
    /* FIXED (v4.6.0): RPT-§7.3 — POSIX job control: 1 while the task is
     * stopped by SIGSTOP and waiting for SIGCONT.  A stopped task stays in
     * TASK_BLOCKED (no new task_state_t value, so procfs/shell switch
     * statements need no change); do_sys_kill(SIGCONT) clears this flag and
     * wakes the task through task_wakeup(). */
    int       stopped;

    /* --- Fork state --- */
    int       is_fork_child;   /* 1 if this task is a fresh fork child (returns 0) */
    /* FIXED (v4.2.7): BUG-VFORK-CLONE — vfork blocks parent until child execve/exit */
    int       vfork_done;      /* set to 1 when vfork child has execve'd or exited */
    /* FIXED (v4.12.0): P1-9 — identity of the child this task is waiting on.
     *
     * vfork_done alone is a value gate: "0 means nobody has signalled yet".
     * A vfork child that execs (wake #1) and later exits would, after the
     * parent has started a *second* vfork (flag cleared back to 0), be able
     * to satisfy that gate and spuriously wake the parent while the second
     * child is still running in the shared address space — exactly the
     * invariant vfork exists to uphold.  The wakeup is therefore gated on
     * (vfork_wait_pid == child->pid), and the field is cleared to 0 the
     * moment the parent resumes. */
    int       vfork_wait_pid;  /* pid of the vfork child we block on, 0 = none */
    /* FIXED (v4.2.8): BUG-VFORK-WAKE — only vfork children should wake the parent */
    int       vfork_child;     /* 1 if this task was created via vfork (CLONE_VFORK) */

    /* --- File descriptors ---
     *
     * FIXED (1.0): CLONE_FILES — the descriptor table is now indirected.
     *
     * `fd_table` used to be an inline array that every task owned outright,
     * and clone() did not even copy it, so a thread could not see a file its
     * sibling opened ("main thread accepts, worker thread reads" simply
     * could not work).  The pointers below point either at this task's own
     * inline arrays (fd_local / fd_local_flags, the default) or at a
     * refcounted fd_table_shared created by clone(CLONE_FILES).  Array
     * indexing is unchanged at every call site.
     */
    uintptr_t *fd_table;       /* -> fd_local or a shared table */
    uint32_t  *fd_flags;       /* parallel flag array (FD_CLOEXEC) */
    struct fd_table_shared *fd_shared;  /* non-NULL when shared/refcounted */
    uintptr_t  fd_local[MAX_FDS];
    uint32_t   fd_local_flags[MAX_FDS];

    /* --- Signals --- */
    struct signal_state *sig;  /* per-task signal state (lazy alloc) */

    /* --- Memory management --- */
    uint64_t  brk;             /* program break (heap end) for this process */
    uint64_t  mmap_base;       /* next mmap allocation address (ASLR-randomized) */
    struct vm_area *vm_areas;  /* FIXED (v4.1.4): VMA linked list for guard page support (BUG 3.1) */
    /* FIXED (v4.6.0): RPT-§5.5 — was `int`, cast to spinlock_t* at every use
     * site (strict-aliasing/type-punning hazard).  spinlock_t is a single
     * 32-bit word (mcs_lock.h), so the layout is unchanged, but the field is
     * now a real lock: callers no longer need casts. */
    spinlock_t vma_lock;      /* spinlock for vm_areas linked list */
    /* FIXED (v4.6.0): RPT-§4.7/§6.1 — 1 if this task OWNS the page table in
     * ->cr3 (and task_free must free it).  False for kernel tasks (they use
     * the kernel PML4) and for vfork children (they share the parent's cr3),
     * which previously made task_free() free a page table it did not own. */
    int       cr3_owned;

    /* --- Environment variables --- */
    char      env_keys[16][64];   /* environment variable keys */
    char      env_vals[16][256];  /* environment variable values */
    int       env_count;          /* number of environment variables */

    /* --- Current working directory --- */
    char      cwd[256];        /* current working directory path */

    /* --- Error handling --- */
    int       t_errno;         /* per-task errno (thread-safe) */

    /* --- FPU/SSE state --- */
    /*
     * FIXED (v4.1.4): Per-task FPU/SSE save area for context switch.
     * FXSAVE64 requires 512 bytes with 16-byte alignment.  Without this,
     * floating-point/SSE registers are not preserved across context
     * switches, causing incorrect computation results.  (BUG 4.7)
     *
     * FIXED (v4.1.9): Added fpu_used flag for lazy FPU saving.
     * FPU state is only saved when the task has actually used FPU/SSE
     * instructions.  This avoids the expensive FXSAVE/FXRSTOR on every
     * context switch.  (H-32: FPU state save)
     */
    uint8_t   fpu_state[512] __attribute__((aligned(16)));
    int       fpu_used;        /* 1 if task has used FPU/SSE instructions */

    /* --- Sleep/wakeup --- */
    uint64_t  sleep_until;     /* absolute tick when this task should wake up (0 = not sleeping) */

    /* --- Security --- */
    struct seccomp_filter *seccomp;  /* syscall filter (NULL = all allowed) */
    int       seccomp_lock; /* spinlock for seccomp filter access (FIX: UAF race) */
    uint64_t  cap_effective; /* FIXED (v4.3.2): CAP-001 — effective capability set */
    uint64_t  cap_permitted; /* FIXED (v4.3.2): CAP-001 — permitted capability set */

    /* --- Child list protection --- */
    int       child_lock;      /* spinlock for children list (FIX: waitpid race) */

    /* --- Performance counters --- */
    uint64_t  syscall_count;   /* total syscalls made by this task */
    uint64_t  page_fault_count; /* total page faults this task */
    uint64_t  cpu_ticks;       /* total ticks this task has run */
    uint64_t  cswitch_count;   /* number of context switches into this task */
    /* FIXED (v4.5.1): P2-TIMES-REAL — accumulated CPU ticks of reaped
     * children (feeds tms_cutime of times(2)); added by waitpid when a
     * zombie child is collected. */
    uint64_t  child_ticks;

    /* --- Resource limits --- */
    uint64_t  rlimit_cur[16];  /* soft resource limits (RLIMIT_*) */
    uint64_t  rlimit_max[16];  /* hard resource limits (RLIMIT_*) */

    /* POSIX (v4.2.6): Thread / CPU affinity */
    uint64_t  cpu_affinity;    /* CPU affinity mask (sched_setaffinity) */
    uintptr_t clear_child_tid; /* set_tid_address: address to clear on exit */

    /*
     * FIXED (v4.7.7): per-process POSIX identity/state that used to be
     * either global (umask), ignored (fsuid/fsgid/groups/arch_prctl) or
     * simply absent, making those syscalls fake implementations.
     */
    uint32_t  fsuid;           /* file-system uid (setfsuid) */
    uint32_t  fsgid;           /* file-system gid (setfsgid) */
    uint32_t  umask_value;     /* per-process umask, consumed by create paths */
    /* FIXED (v4.13.0): AUDIT-P2-37 — redirection descriptors handed to the
     * next task created by this task; installed on the child BEFORE it is
     * published (sh_spawn used to patch the running child's fd table after
     * sched_start_task, so on SMP the child could exec without its fds). */
    struct file *spawn_stdin;
    struct file *spawn_stdout;
    uint32_t  groups[16];      /* supplementary groups */
    int       ngroups;
    uint64_t  fs_base;         /* arch_prctl(ARCH_SET_FS) */
    uint64_t  gs_base;         /* arch_prctl(ARCH_SET_GS), the user GS base */
    int       sched_policy;    /* SCHED_OTHER/FIFO/RR as requested */
    int       nice_value;      /* POSIX nice (-20..19); priority is derived */
    uint32_t  alarm_ticks;     /* alarm() countdown, 0 = disarmed */

    /* REFCOUNT (v4.2.6): Process reference counting system.
     * ref_count tracks the number of live references to this task.
     * When it drops to 0 and the task is in TASK_ZOMBIE state,
     * task_free() is called to actually free all resources.
     * state_lock protects task state transitions (e.g., RUNNING→ZOMBIE). */
    int       ref_count;       /* reference count for task lifecycle */
    int       state_lock;      /* spinlock for state transitions */

    /* M4: CLONE_VM 线程标志。与进程的区别：地址空间是借来的
     * （cr3_owned == 0，退出时不释放）、没有自己的 VMA 副本。
     *
     * ⚠️ 必须留在结构体**最后**：arch/x86_64/ 下的汇编文件里有硬编码的
     * task_struct 字段偏移（current_tf / preempt_count / cr3 等），
     * 在中间插入字段会移动所有后续字段，导致汇编读到错误位置 ——
     * 实测表现为启动 logo 之后 kernel panic（panic 输出又依赖被破坏的
     * console，串口上只剩页表 dump）。新字段一律追加在这里。 */
    int       is_thread;
};

/* FIXED (v4.3.8): HDR-001 — Include signal.h at end of file to avoid
 * circular dependency. signal.h forward-declares struct task_struct
 * and only uses pointers to it, so including it after all struct
 * definitions are complete is safe. */
#include "signal.h"

/* ============ Per-CPU Run Queue (SMP) ============ */

#ifndef MAX_CPUS
#define MAX_CPUS 8
#endif

struct run_queue {
    struct task_struct *head;  /* circular linked list of ready tasks */
    struct rb_root ready_tree; /* red-black tree for O(log n) vruntime-ordered scheduling */
    int count;                 /* number of tasks in queue */
    spinlock_t lock;           /* FIXED (v4.1.6): proper spinlock_t instead of int */
    /* FIXED (v4.6.0): RPT-§4.7 — deferred release of the running reference
     * of a task that just left the CPU for the last time (do_exit_current).
     * The exiting task installs itself here right before its final
     * schedule(); the *next* task that schedules on this CPU drops the
     * reference (task_put) from a different kernel stack, so a concurrent
     * waitpid() can never reach ref_count 0 while the zombie is still
     * executing on its own stack.  Guarded by rq->lock. */
    struct task_struct *exit_pending;
} __attribute__((aligned(64))); /* cache-line isolation per CPU: per_cpu_rq[] is
                                   a per-CPU array, and two adjacent rq->lock
                                   words sharing a line would ping-pong */

/* ============ Scheduler API ============ */

void scheduler_init(void);
struct task_struct *create_task(void (*fn)(void));
/* FIXED (v4.12.0): §8 #8 — why the last create_task() returned NULL: EAGAIN
 * when the task table is full (retryable), ENOMEM when the allocation itself
 * failed.  Callers that surface the failure to user space (fork/clone) must
 * report the two differently; a blanket ENOMEM made a temporary thread ceiling
 * look like permanent memory exhaustion. */
int sched_create_task_errno(void);
/* FIXED (v4.12.0): §8 #8 — threads currently alive in a thread group.  Used by
 * clone() to enforce MAX_THREADS_PER_GROUP so one process cannot monopolise
 * the global task table (which it shares with kernel threads). */
int sched_thread_count(int tgid);
/* FIXED (v4.15.1): P0-A — live (non-zombie) peers of @exclude_pid in the
 * thread group @tgid.  exit() uses it to decide whether this task is the last
 * live member of its thread group: only the last one tears down the
 * process-wide resources (descriptor table, IPC attaches, VMAs) and the
 * address space (task_free), so a group leader exiting before its workers
 * can no longer free a page table that is still in use. */
int sched_group_live_peers(int tgid, int exclude_pid);
/* FIXED (v4.12.0): §8 #8 — per-thread-group ceiling.  The global task table
 * (256 slots) is shared by kernel worker threads and user processes, so a
 * single pthread-happy process could consume it entirely.  A quarter of it is
 * a generous per-process budget and leaves the rest for everyone else. */
#define MAX_THREADS_PER_GROUP 64
/* FIXED (v4.12.0): §6.A A3 — one leader pid per thread group whose pgid
 * matches; the caller then delivers through do_sys_kill() so each process is
 * signalled exactly once (per-thread fan-out happens there). */
int sched_collect_pgid_groups(int pgid, int *out, int max);
/* FIXED (1.0): FORK-FRAME-RACE — a create_task(NULL) child is created
 * TASK_BLOCKED and off every queue; sys_fork() publishes it here once its
 * trapframe has been filled from the parent. */
void sched_start_task(struct task_struct *t);
void schedule(void);
void yield(void);
void check_resched(void);
void task_wakeup(struct task_struct *t);  /* FIXED (v4.5.1): P1-CONSOLE-WAKE */

/*
 * FIXED (v4.6.0): RPT-§6.1 — atomic block protocol.
 *
 * task_block_current() removes the current task from its run queue and
 * marks it TASK_BLOCKED as one critical section under rq->lock.  This
 * closes the v4.5.x race where "state = TASK_BLOCKED" happened before
 * schedule() erased the task from the ready tree: a wakeup in that
 * window inserted the task a second time, corrupting the RB tree.
 * Callers do not hold any run-queue lock; they call schedule() right
 * after (or return to the kernel exit path, which reschedules).
 *
 * task_wakeup() is the only legal wakeup entry: it is idempotent per
 * blocked task, inserts exactly once and bumps the rq count.
 */
void task_block_current(void);

/*
 * FIXED (v4.12.0): P1-9 — "block unless the condition already fired".
 *
 * A blocking site whose wakeup condition is a plain flag written by another
 * CPU has an unavoidable lost-wakeup window: the flag is set, task_wakeup()
 * runs, sees TASK_RUNNING and is a documented no-op, and only then does the
 * waiter reach task_block_current().  The waiter then sleeps forever.
 *
 * task_block_current_unless() closes the window without changing the block
 * protocol: the flag test and the BLOCKED transition happen in the *same*
 * rq->lock critical section.  Either the producer's write is visible to that
 * test (return 1, the caller must NOT sleep), or the caller wins the lock
 * first, publishes TASK_BLOCKED, and the producer — whose task_wakeup() takes
 * the same rq->lock afterwards — is guaranteed to observe BLOCKED and re-READY
 * the task.  There is no interleaving in which both parties miss each other.
 *
 * Returns 1 if *flag was already non-zero (the task stayed RUNNING and must
 * continue), 0 if the task was blocked (the caller must call schedule()).
 * The flag must be an int/volatile-int word owned by the waiter.
 */
int task_block_current_unless(int *flag);

/*
 * FIXED (v4.15.0): P2-4 — block like task_block_current(), but the Dekker
 * re-test only honours SIGKILL.  Used by kernel-mutex waiters (sleep_mutex):
 * ordinary signals must not keep the waiter busy-spinning in the kernel; they
 * wake it once and are delivered when the wait finishes.  SIGKILL still
 * prevents the sleep so the task dies promptly.
 */
void task_block_current_killable(void);

/*
 * schedule_tick: Called from the timer interrupt (PIT/APIC) on each tick.
 * Decrements the current task's time_slice and sets need_resched when
 * the time slice is exhausted. This implements preemptive scheduling.
 */
void schedule_tick(void);

/*
 * preempt_disable / preempt_enable: Control preemption nesting.
 * When preempt_count > 0, the current task cannot be preempted.
 * preempt_enable() checks need_resched and calls schedule() if needed.
 */
void preempt_disable(void);
void preempt_enable(void);

/*
 * smp_schedule: Pull-based load balancing.
 *
 * Called by schedule() on the CPU that is about to go idle (never from
 * interrupt context).  Steals one READY task from the busiest other online
 * CPU; both run queues are locked in CPU-id order.
 */
void smp_schedule(int my_cpu_id);

/* FIXED (v4.5.1): PERF-SLEEP-GUARD — count of tasks blocked on a
 * sleep_until timeout.  sleepers_inc() must be paired with every
 * sleep_until assignment before blocking; sleepers_dec() is called by
 * the timer tick when the wake scan actually re-READYs such a task.
 * A stale positive count is harmless (the scan just runs); the guard
 * only skips the scan when nothing is sleeping anywhere. */
void sleepers_inc(void);
void sleepers_dec(void);
/* FIXED (v4.12.0): §6.B B7 — bounded kernel-context sleep (see sched.c). */
void sched_sleep_ticks(uint64_t ticks);

/* ============ Process lifecycle ============ */

void do_exit_current(int code);

/*
 * waitpid: Wait for a child process to exit.
 * @pid:  PID to wait for, or -1 for any child.
 * @status: output parameter for exit code.
 * @options: 0 for blocking wait.
 */
int waitpid(int pid, int *status, int options);

/* REFCOUNT (v4.2.6): Process reference counting API */

/*
 * task_get: Atomically increment a task's reference count.
 * Returns the task pointer.  Must be paired with task_put().
 */
static inline struct task_struct *task_get(struct task_struct *t) {
    if (t) __sync_fetch_and_add(&t->ref_count, 1);
    return t;
}

/*
 * task_put: Atomically decrement a task's reference count.
 * If ref_count reaches 0 and the task is in TASK_ZOMBIE state,
 * task_free() is called to actually free all resources.
 */
static inline void task_put(struct task_struct *t) {
    if (!t) return;
    if (__sync_sub_and_fetch(&t->ref_count, 1) == 0) {
        if (t->state == TASK_ZOMBIE || t->state == TASK_DEAD) {
            extern void task_free(struct task_struct *t);
            task_free(t);
        }
    }
}

/* Aliases for task_get / task_put */
static inline struct task_struct *task_hold(struct task_struct *t) {
    return task_get(t);
}
static inline void task_release(struct task_struct *t) {
    task_put(t);
}

/*
 * FIXED (v4.14.0): audit P0-4 / P2-23 — scheduler helpers added by the
 * v4.14.0 repair round.
 *
 * sched_first_run_fpu: called by the three first-run trampolines in
 * arch/x86_64/context.S after sched_finish_switch() published `current`
 * and before the task body / user return is entered.  Restores
 * current->fpu_state (fxrstor64) and returns @old unchanged so the
 * trampoline still has the outgoing task pointer for sched_release_prev().
 *
 * sched_task_put_irq: task_put() variant for timer-IRQ context.  Drops the
 * reference synchronously; if it was the final reference of a ZOMBIE/DEAD
 * task, the task_free() is deferred to task context instead of running
 * VFS/page-table teardown inside the IRQ handler.
 * sched_task_put_drain: runs those deferred frees; called with interrupts
 * enabled from schedule() and check_resched().
 */
struct task_struct *sched_first_run_fpu(struct task_struct *old);
void sched_task_put_irq(struct task_struct *t);
void sched_task_put_drain(void);

/* ============ Process tree ============ */

void reparent_children_to_init(struct task_struct *task);
void reap_init_zombies(void); /* FIXED (v4.5.0): P2-INIT-REAP */

/*
 * 1.0 backlog S10 — render the real system-wide process list ("PID STATE
 * NAME", current task marked with '*') into @buf for /proc/ps.  Returns the
 * produced length, or -1 for a too-small buffer.  Snapshots the PID table
 * under the scheduler's pid lock.
 */
int sched_render_task_list(char *buf, size_t size);

/*
 * DEPRECATED (v4.2.6): Use task_get_by_pid() instead.
 * Kept for backward compatibility; returns a task with ref_count
 * incremented.  Caller must release with task_put().
 */
struct task_struct *find_task_by_pid(int pid);

/*
 * task_get_by_pid: Look up a task by PID and return it with ref_count
 * incremented.  Returns NULL if not found.  Caller MUST call
 * task_put() (or task_release()) when done with the pointer.
 */
struct task_struct *task_get_by_pid(int pid);

/*
 * task_free: Actually free a task's resources (kernel stack, page
 * tables, file descriptors, signal state, VMAs, PID).  Called
 * automatically by task_put() when ref_count reaches 0 and the
 * task is in ZOMBIE or DEAD state.
 */
void task_free(struct task_struct *t);

/* ============ File descriptor API ============ */

void fd_table_init(struct task_struct *t);
/* FIXED (1.0): CLONE_FILES — reference-counted sharing of the fd table. */
int  fd_table_share(struct task_struct *parent, struct task_struct *child);
void fd_table_release(struct task_struct *t);
struct fd_table_shared *fd_table_prepare_shared(struct task_struct *parent);
void fd_table_attach(struct task_struct *child, struct fd_table_shared *sh);
void fd_table_abort_shared(struct fd_table_shared *sh);
/* FIXED (1.0): THREAD-GROUP — enumerate the live tasks of a thread group. */
int  sched_collect_thread_group(int tgid, int *out, int max);
uint32_t fd_get_flags(struct task_struct *t, int fd);   /* FIXED (v4.5.0): P0-23 */
void fd_set_flags(struct task_struct *t, int fd, uint32_t flags);
int fd_alloc(struct task_struct *t, void *filp);
int fd_file_install(struct task_struct *t, struct file *filp); /* FIXED (v4.13.0): P2-37 */
void *fd_get(struct task_struct *t, int fd);
/*
 * FIXED (v4.13.0): AUDIT-P0-1 — fd_get() returns the bare struct file*
 * with no reference taken; a concurrent close() of the same fd (possible
 * with CLONE_FILES) frees the object while the caller still uses it.
 * fd_get_file() resolves the slot AND increments filp->refcount inside
 * one fd_create_lock critical section, matching the slot read in
 * fd_close(); callers pair it with fd_put_file() (a plain vfs_close,
 * which is a refcount decrement unless this was the last reference).
 */
struct file *fd_get_file(struct task_struct *t, int fd);
void fd_put_file(struct file *filp);
int fd_close(struct task_struct *t, int fd);
int fd_open_path(struct task_struct *t, const char *path);
ssize_t fd_read_fd(struct task_struct *t, int fd, void *buf, size_t count);
int fd_dup(struct task_struct *t, int oldfd);
int fd_dup_from(struct task_struct *t, int oldfd, int minfd);  /* FIXED (v4.13.0): P2-14 */
int fd_dup2(struct task_struct *t, int oldfd, int newfd);
void fd_close_all(struct task_struct *t);

/* ============ Globals ============ */

/*
 * FIXED (v4.7.4): `current` is per-CPU.
 *
 * It used to be a single global describing whichever task the BSP was
 * running.  That is the last blocker for real AP scheduling: an AP calling
 * schedule() would read/compare a pointer to somebody else's task, and the
 * per-CPU kernel stack/TSS slots would be published for the wrong CPU.
 *
 * The per-CPU current_task lives in struct cpu_data (GS-relative), which is
 * also what the MCS lock uses as its owner identity, so lock owner and
 * `current` can no longer disagree.  Before smp_init() programs the GS base
 * (early boot, scheduler_init), `boot_current` is the fallback.
 */
extern struct task_struct *boot_current;

static inline int sched_gs_live(void);

static inline struct task_struct *sched_current(void) {
    if (sched_gs_live()) {
        struct cpu_data *me = this_cpu();
        if (me && me->self == me && me->current_task) return me->current_task;
    }
    return boot_current;
}

/*
 * FIXED (v4.7.5): boot_current is only written while GS is NOT live.
 *
 * It used to be assigned unconditionally, so an AP adopting its idle task
 * overwrote the BSP's pre-GS fallback.  That fallback is load-bearing right
 * after smp_init() memsets cpu_data: the BSP keeps running in kernel_main()
 * and its per-CPU current_task slot is briefly empty (sched_bsp_restore()
 * republishes it), and during that window `current` must still resolve to
 * the BSP's idle task.  Each CPU now writes only its own slot once GS is up.
 */
static inline void sched_set_current(struct task_struct *t) {
    if (sched_gs_live()) {
        struct cpu_data *me = this_cpu();
        if (me && me->self == me) {
            me->current_task = t;
            return;
        }
    }
    boot_current = t;
}

/*
 * FIXED (v4.7.5): per-CPU "please reschedule me" request.
 *
 * Called from the timer tick and from the IPI_RESCHED handler; consumed by
 * check_resched() on the CPU that is returning to user mode.
 */
static inline void sched_mark_resched(void) {
    if (mcs_gs_is_live()) {
        struct cpu_data *me = this_cpu();
        if (me && me->self == me) {
            __sync_lock_test_and_set(&me->resched_pending, 1);
            return;
        }
    }
    __sync_lock_test_and_set(&cpu_data[0].resched_pending, 1);
}

/* Take and clear this CPU's reschedule request (returns the old value). */
static inline int sched_take_resched(void) {
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    return __sync_lock_test_and_set(&cpu_data[cpu].resched_pending, 0);
}

/*
 * P0-2 (1.0): the idle loop calls this after servicing the device pollers.
 * It refreshes the per-CPU budget that bounds the single-core "keep current
 * running" shortcut in schedule(), so a task that never blocks cannot starve
 * the poller indefinitely.
 */
void sched_note_poll_run(int cpu);

#define current sched_current()
extern struct run_queue per_cpu_rq[MAX_CPUS];
extern uint64_t min_vruntime;  /* minimum virtual runtime across all tasks */
extern int smp_sched_ready;    /* set to 1 after smp_init configures GS */


/*
 * mcs_lock.h provides struct cpu_data, this_cpu() and mcs_gs_is_live().
 * It has no includes of its own, so pulling it in here (after <stdint.h>)
 * is safe and keeps `current` a cheap accessor rather than a call.
 */
#include "mcs_lock.h"

static inline int sched_gs_live(void) { return mcs_gs_is_live(); }

/*
 * Idle task per CPU: schedule() falls back to the *local* idle so an AP
 * never tries to resume the BSP's idle context (which lives on another
 * stack and another CPU).
 */
extern struct task_struct *idle_tasks[MAX_CPUS];
struct task_struct *sched_idle_task(int cpu);

/* Allocate and initialise the idle task for @cpu (stack, cr3, pid 0). */
struct task_struct *sched_create_idle(int cpu);

/* Republish CPU 0's current-task/stack slot after smp_init() memsets cpu_data. */
void sched_bsp_restore(void);

/* Move a READY task (queued on its current CPU) to @dst_cpu's run queue.
 * Returns 0 on success, -1 if the task is running or otherwise immovable. */
int smp_migrate_task(struct task_struct *t, int dst_cpu);

#endif /* SCHED_H */
