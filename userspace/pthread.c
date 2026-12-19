/*
 * pthread.c - AuroraOS 自研 POSIX 线程实现（范围见 pthread.h）
 *
 * 全部通过原始 syscall 实现，不依赖任何外部库：
 *   SYS_clone(56)          线程创建（CLONE_VM|CLONE_FILES|CLONE_SIGHAND|
 *                          CLONE_THREAD + SETTID/CLEARTID）
 *   SYS_futex(202)         互斥量 / 条件变量 / 读写锁 / once / barrier
 *   SYS_exit(60)           线程退出（内核把 tid 字清零并唤醒 join 者）
 *   SYS_getpid(39)         线程自身标识（本内核 getpid 返回**任务** id）
 *   SYS_tgkill(234)        pthread_kill（只投递给指定线程）
 *
 * 1.0 补齐的部分（相对 v4.9.3）：
 *   - 条件变量：绝大多数真实多线程程序第一句就是 cond，缺了它在**链接阶段**
 *     就失败；这里用"代次序列号 + futex"实现，signal/broadcast 只递增序列号，
 *     等待者以自己的代次 futex_wait，因此无丢失唤醒；
 *   - timedwait 走 FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME（绝对时钟）；
 *   - rwlock / spin / once / barrier / equal / kill / attr_setstacksize；
 *   - 取消：cleanup 清理栈、cancelstate/type、退出时按 POSIX 顺序执行；
 *   - CLONE_FILES 现在由内核真共享 fd 表（本层的 clone 标志一直带着它）；
 *   - detached 回收：只在 waitpid 真的回收到该 tid 时才释放槽位
 *     （原实现把 waitpid 的任何失败都当成"已回收"，会把仍在运行的线程栈
 *      立刻分配给新线程）；
 *   - join 自身返回 EDEADLK，未知 tid 返回 ESRCH，detached 返回 EINVAL。
 */
#include "libc.h"
#include "pthread.h"

/* ---- 原始系统调用 ------------------------------------------------------ */
static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8  __asm__("r8")  = e;
    register long r9  __asm__("r9")  = f;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c),
                        "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return ret;
}
#define SYS_mmap             9
#define SYS_mprotect        10
#define SYS_munmap          11
#define SYS_getpid          39
#define SYS_clone           56
#define SYS_exit            60
#define SYS_futex          202
#define SYS_set_tid_address 218
#define SYS_tgkill         234

#define FUTEX_WAIT              0
#define FUTEX_WAKE              1
#define FUTEX_WAIT_BITSET       9
#define FUTEX_CLOCK_REALTIME  256

/*
 * clone 标志：0x1D00 = VM|FILES|SIGHAND|0x1000，内核 sys_fork 在这一组下置
 * child->is_thread 并共享 cr3；CLONE_FILES 现在由内核真共享 fd 表。
 *   CLONE_CHILD_SETTID   0x01000000  内核把子 tid 写进 ctid
 *   CLONE_CHILD_CLEARTID 0x00200000  线程退出时清零并 futex 唤醒
 * 合起来就是 pth_spawn 内联汇编里的立即数 0x01211D00。
 */

void pthread_testcancel(void);

/*
 * FIXED (v4.15.0): P1-I — raw waits without the built-in cancellation check.
 * pthread_cond_wait/timedwait must reacquire the mutex BEFORE cancellation
 * runs cleanup handlers (POSIX), so they use the raw variants and perform
 * the cancellation check themselves after re-locking; every other caller
 * keeps the slicing wrapper (a bounded wait that checks cancellation after
 * each 50 ms slice, because futex_wake(&s->cancel) wakes nobody waiting on
 * another futex).
 */
static long futex_wait_raw(int *uaddr, int val, long timeout_ms) {
    struct { long sec; long nsec; } ts;
    long tptr = 0;
    if (timeout_ms < 0) timeout_ms = 50;
    ts.sec  = timeout_ms / 1000;
    ts.nsec = (timeout_ms % 1000) * 1000000L;
    tptr = (long)&ts;
    return sys6(SYS_futex, (long)uaddr, FUTEX_WAIT, (long)val, tptr, 0, 0);
}

static long futex_wait(int *uaddr, int val, long timeout_ms) {
    long r = futex_wait_raw(uaddr, val, timeout_ms);
    pthread_testcancel();
    return r;
}

static long futex_wake(int *uaddr, int n) {
    return sys6(SYS_futex, (long)uaddr, FUTEX_WAKE, (long)n, 0, 0, 0);
}

static long futex_wait_abs_raw(int *uaddr, int val,
                               const struct timespec *abs) {
    return sys6(SYS_futex, (long)uaddr,
                FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME,
                (long)val, (long)abs, 0, ~0);
}

/* 绝对实时时钟上的等待（FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME）。 */
static long futex_wait_abs(int *uaddr, int val, const struct timespec *abs) {
    long r = futex_wait_abs_raw(uaddr, val, abs);
    pthread_testcancel();
    return r;
}

/* True when the calling thread has a pending, enabled cancellation.
 * Defined after the slot helpers below. */
static int pth_cancel_pending_self(void);

/* struct pth_cleanup 与两个 impl 原型现在在 pthread.h 里声明（宏需要完整的
 * 类型，才能把清理节点放在调用者的栈帧上）。 */

/* ---- 线程槽位表（静态，避免多线程竞争 libc 的 malloc） ------------------ */
struct pth_slot {
    volatile int tid;        /* 内核维护：CLONE_CHILD_SETTID 写入，退出时清零 */
    volatile int used;       /* 1 = 已分配（join 或 detach 后释放） */
    volatile int detached;
    volatile int cancel;     /* 延迟取消标志 */
    volatile int self_tid;   /* 稳定标识（tid 字退出后会被清零，不能当身份） */
    volatile int reapable;   /* 1 = 该槽位对应一个任务，需要 waitpid 回收 */
    int  reap_tid;           /* detached 线程：待 waitpid 回收的任务 id */
    int  cancel_state;       /* PTHREAD_CANCEL_ENABLE / DISABLE */
    int  cancel_type;        /* 只支持 PTHREAD_CANCEL_DEFERRED */
    struct pth_cleanup *cleanup;  /* 清理栈顶 */
    void *(*start)(void *);
    void *arg;
    void *retval;
    void *tsd[PTHREAD_KEYS_MAX];
    /*
     * FIXED (v4.14.0): AUDIT-P1-8 — the thread stack no longer lives inside
     * this metadata struct.  Each stack is its own anonymous mmap of
     * [guard page | usable stack]; the lowest page is mprotect(PROT_NONE)
     * so a downward overflow faults on the guard page instead of silently
     * overwriting the neighbouring slot's tid/used/retval fields.
     */
    void  *stack_map;        /* mmap base (guard page at the lowest address) */
    size_t stack_map_len;    /* total mapped bytes, guard page included */
};

static struct pth_slot g_slots[PTHREAD_MAX];
static volatile int     g_slot_lock;     /* 0 = 空闲，1 = 已占用 */
static volatile int     g_next_key;      /* pthread_key_create 的分配游标 */
static void           (*g_key_dtor[PTHREAD_KEYS_MAX])(void *);

static void slot_lock(void) {
    while (__atomic_exchange_n(&g_slot_lock, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_slot_lock, __ATOMIC_RELAXED)) {
            __asm__ volatile ("pause" ::: "memory");
        }
    }
}
static void slot_unlock(void) { __atomic_store_n(&g_slot_lock, 0, __ATOMIC_RELEASE); }

/* FIXED (v4.14.0): AUDIT-P1-8 — one PROT_NONE guard page per thread stack. */
#define PTHREAD_GUARD_SIZE 4096

/*
 * Allocate [guard page | want bytes of stack].  Both pages come from one
 * anonymous private mmap so the guard is directly below the stack (which
 * grows downward); mprotect(PROT_NONE) on the lowest page makes it
 * supervisor-only in the page table (the v4.13.0 AUDIT-P1-21 semantics:
 * PROT_NONE maps the page present without PTE_USER, so user access faults
 * and the page-fault handler delivers SIGSEGV).  Returns 0 on success.
 */
static int pth_stack_alloc(struct pth_slot *s, size_t want) {
    if (!s || want == 0) return -1;
    long total = (long)(PTHREAD_GUARD_SIZE + want);
    long base = sys6(SYS_mmap, 0, total, 3 /*PROT_READ|PROT_WRITE*/,
                     0x22 /*MAP_PRIVATE|MAP_ANONYMOUS*/, -1, 0);
    if (base <= 0) return -1;
    if (sys6(SYS_mprotect, base, (long)PTHREAD_GUARD_SIZE, 0 /*PROT_NONE*/,
             0, 0, 0) != 0) {
        (void)sys6(SYS_munmap, base, total, 0, 0, 0, 0);
        return -1;
    }
    s->stack_map = (void *)(unsigned long)base;
    s->stack_map_len = (size_t)total;
    return 0;
}

/*
 * Release a thread stack.  mprotect() split the original VMA at the guard
 * page boundary (vma_set_prot_range), and sys_munmap() only accepts a range
 * that exactly matches one registered VMA — so unmap the guard page and the
 * usable stack with two calls.  Called only after the owning task has been
 * reaped (pthread_join / pth_sweep_detached / pthread_detach).
 */
static void pth_stack_free(struct pth_slot *s) {
    if (!s || !s->stack_map) return;
    long base = (long)(unsigned long)s->stack_map;
    long total = (long)s->stack_map_len;
    (void)sys6(SYS_munmap, base, (long)PTHREAD_GUARD_SIZE, 0, 0, 0, 0);
    (void)sys6(SYS_munmap, base + (long)PTHREAD_GUARD_SIZE,
               total - (long)PTHREAD_GUARD_SIZE, 0, 0, 0, 0);
    s->stack_map = 0;
    s->stack_map_len = 0;
}

static struct pth_slot *slot_alloc(void) {
    struct pth_slot *s = 0;
    slot_lock();
    for (int i = 0; i < PTHREAD_MAX; i++) {
        if (!g_slots[i].used) { s = &g_slots[i]; break; }
    }
    if (s) {
        s->used = 1;
        s->tid = 0;
        s->detached = 0;
        s->cancel = 0;
        s->self_tid = 0;
        s->reapable = 1;
        s->reap_tid = 0;
        s->cancel_state = PTHREAD_CANCEL_ENABLE;
        s->cancel_type  = PTHREAD_CANCEL_DEFERRED;
        s->cleanup = 0;
        s->start = 0;
        s->arg = 0;
        s->retval = 0;
        for (int k = 0; k < PTHREAD_KEYS_MAX; k++) s->tsd[k] = 0;
        s->stack_map = 0;
        s->stack_map_len = 0;
    }
    slot_unlock();
    return s;
}

static void slot_free(struct pth_slot *s) {
    if (!s) return;
    /* FIXED (v4.14.0): AUDIT-P1-8 — unmap the slot's stack (guard + usable)
     * outside the slot lock, only after the task has really been reaped. */
    pth_stack_free(s);
    slot_lock();
    s->used = 0;
    s->tid = 0;
    s->self_tid = 0;
    s->reapable = 0;
    s->reap_tid = 0;
    s->cleanup = 0;
    s->start = 0;
    s->arg = 0;
    s->retval = 0;
    slot_unlock();
}

static struct pth_slot *slot_by_tid(int tid) {
    for (int i = 0; i < PTHREAD_MAX; i++) {
        if (g_slots[i].used &&
            __atomic_load_n(&g_slots[i].self_tid, __ATOMIC_ACQUIRE) == tid)
            return &g_slots[i];
    }
    return 0;
}

/*
 * self_slot — 调用线程自己的槽位，必要时为"主线程"懒分配一个。
 *
 * FIXED (1.0): 主线程此前没有槽位，于是 pthread_setspecific /
 * pthread_getspecific / pthread_testcancel 在主线程上直接失败 —— 而 POSIX
 * 要求主线程同样是一个（隐式的）线程。为它分配的槽位不参与 waitpid 回收
 * （reapable = 0），也永远不会被 join。
 */
/*
 * FIXED (v4.15.0): P3-8 — the implicit main-thread slot lives OUTSIDE the
 * PTHREAD_MAX pool.  It used to be allocated lazily from g_slots[] on the
 * first pthread_getspecific/testcancel call, so a process could create at
 * most PTHREAD_MAX-1 (7) threads even though the header documents 8.
 */
static struct pth_slot g_main_slot;

static struct pth_slot *self_slot(void) {
    int me = (int)sys6(SYS_getpid, 0, 0, 0, 0, 0, 0);
    struct pth_slot *s = slot_by_tid(me);
    if (s) return s;

    if (__atomic_exchange_n(&g_main_slot.used, 1, __ATOMIC_ACQ_REL) == 0) {
        g_main_slot.tid = 0;
        g_main_slot.detached = 1;
        g_main_slot.cancel = 0;
        g_main_slot.reapable = 0;
        g_main_slot.reap_tid = 0;
        g_main_slot.cancel_state = PTHREAD_CANCEL_ENABLE;
        g_main_slot.cancel_type = PTHREAD_CANCEL_DEFERRED;
        g_main_slot.cleanup = 0;
        g_main_slot.start = 0;
        g_main_slot.arg = 0;
        g_main_slot.retval = 0;
        g_main_slot.stack_map = 0;
        g_main_slot.stack_map_len = 0;
    }
    g_main_slot.self_tid = me;
    return &g_main_slot;
}

/* True when the calling thread has a pending, enabled cancellation. */
static int pth_cancel_pending_self(void) {
    struct pth_slot *s = self_slot();
    if (!s) return 0;
    if (s->cancel_state != PTHREAD_CANCEL_ENABLE) return 0;
    return __atomic_load_n(&s->cancel, __ATOMIC_ACQUIRE) != 0;
}

/* ---- 线程入口 ---------------------------------------------------------- */
/*
 * POSIX 规定线程退出时要为每个仍有非 NULL 值的 key 调用析构函数，
 * 且可重复若干轮（析构函数自己又设值的情况）。这里最多跑 4 轮。
 */
static void pth_run_dtors(struct pth_slot *s) {
    if (!s) return;
    for (int round = 0; round < 4; round++) {
        int ran = 0;
        for (int k = 0; k < PTHREAD_KEYS_MAX; k++) {
            void *v = s->tsd[k];
            if (v && g_key_dtor[k]) {
                s->tsd[k] = 0;
                g_key_dtor[k](v);
                ran = 1;
            }
        }
        if (!ran) break;
    }
}

/* 执行并清空清理栈（取消 / pthread_exit 都要走）。 */
static void pth_run_cleanups(struct pth_slot *s) {
    if (!s) return;
    while (s->cleanup) {
        struct pth_cleanup *c = s->cleanup;
        s->cleanup = c->prev;
        if (c->routine) c->routine(c->arg);
    }
}

void pth_cleanup_push_impl(struct pth_cleanup *c,
                           void (*routine)(void *), void *arg) {
    if (!c) return;
    c->routine = routine;
    c->arg = arg;
    struct pth_slot *s = self_slot();
    c->prev = s ? s->cleanup : 0;
    if (s) s->cleanup = c;
}

void pth_cleanup_pop_impl(struct pth_cleanup *c, int execute) {
    if (!c) return;
    struct pth_slot *s = slot_by_tid((int)sys6(SYS_getpid, 0, 0, 0, 0, 0, 0));
    if (s && s->cleanup == c) s->cleanup = c->prev;
    if (execute && c->routine) c->routine(c->arg);
}

/*
 * 子任务从 clone 返回后直接跳到这里（见 pth_spawn 的内联汇编）。
 * noinline+used：汇编里的 `call pth_trampoline` 必须有一个稳定的符号。
 */
static void *pth_trampoline(void *p) __attribute__((noinline, used));
static void *pth_trampoline(void *p) {
    struct pth_slot *s = (struct pth_slot *)p;
    void *ret = 0;
    /*
     * 再显式挂一次 tid 地址：内核在 clone 时已经按 CLONE_CHILD_CLEARTID
     * 记过一遍，这里重复设置同一个地址是幂等的，但可以消除"SMP 下父任务
     * 回填 clear_child_tid 之前子线程就退出"这一极小窗口 —— join 侧因此
     * 永远不会漏掉清零+唤醒。
     */
    if (s) {
        s->self_tid = (int)sys6(SYS_getpid, 0, 0, 0, 0, 0, 0);
        sys6(SYS_set_tid_address, (long)&s->tid, 0, 0, 0, 0, 0);
    }
    if (s && s->start) ret = s->start(s->arg);
    if (s) {
        s->retval = ret;
        pth_run_cleanups(s);
        pth_run_dtors(s);
    }
    sys6(SYS_exit, 0, 0, 0, 0, 0, 0);
    for (;;) { sys6(SYS_exit, 0, 0, 0, 0, 0, 0); }   /* 不会到达 */
    return 0;
}

/* 栈顶放在 @stack_base + @stack_size，16 字节对齐。 */
static long pth_spawn(void *stack_top, void *ctid, void *slot) {
    long ret;
    register void *stk    __asm__("r14") = stack_top;
    register void *ctid_r __asm__("r8")  = ctid;
    register void *slot_r __asm__("r15") = slot;
    __asm__ volatile (
        "mov  %[stk], %%rsi\n"            /* clone 的 arg2：新用户栈顶 */
        "mov  $0x01211D00, %%rdi\n"       /* PTH_CLONE_FLAGS (0x1D00|SETTID|CLEARTID) */
        "xor  %%rdx, %%rdx\n"             /* ptid = NULL */
        "xor  %%r10, %%r10\n"             /* tls  = NULL（FS 基址归内核金丝雀） */
        "mov  $56, %%rax\n"               /* SYS_clone */
        "syscall\n"
        "test %%rax, %%rax\n"
        "jnz  1f\n"                       /* 父：rax = 子 tid */
        "mov  %%r15, %%rdi\n"             /* 子：arg = slot */
        "xor  %%rbp, %%rbp\n"             /* 栈回溯终止 */
        "call pth_trampoline\n"
        "xor  %%rdi, %%rdi\n"             /* 兜底：trampoline 不应返回 */
        "mov  $60, %%rax\n"
        "syscall\n"
        "1:\n"
        : "=a"(ret)
        : [stk] "r" (stk), "r" (ctid_r), "r" (slot_r)
        : "rcx", "r11", "memory", "rdx", "r10", "rdi", "rsi");
    return ret;
}

/* ---- 属性 -------------------------------------------------------------- */
int pthread_attr_init(pthread_attr_t *attr) {
    if (!attr) return PTHREAD_EINVAL;
    attr->detach_state = PTHREAD_CREATE_JOINABLE;
    attr->stack_size   = PTHREAD_STACK_SIZE;
    return 0;
}
int pthread_attr_destroy(pthread_attr_t *attr) { (void)attr; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t *attr, int state) {
    if (!attr) return PTHREAD_EINVAL;
    if (state != PTHREAD_CREATE_JOINABLE && state != PTHREAD_CREATE_DETACHED)
        return PTHREAD_EINVAL;
    attr->detach_state = state;
    return 0;
}
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize) {
    if (!attr) return PTHREAD_EINVAL;
    /* 本层的栈来自静态池，超过上限无法满足 —— 明确失败，而不是静默截断。 */
    if (stacksize < 16 * 1024 || stacksize > PTHREAD_STACK_SIZE)
        return PTHREAD_EINVAL;
    attr->stack_size = stacksize;
    return 0;
}
int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize) {
    if (!attr || !stacksize) return PTHREAD_EINVAL;
    *stacksize = attr->stack_size ? attr->stack_size : PTHREAD_STACK_SIZE;
    return 0;
}

/* ---- 线程生命周期 ------------------------------------------------------ */
/*
 * detached 线程没有人 join，它的 task_struct / 内核栈靠 waitpid 回收；
 * 这里在每次库调用时顺带扫一遍。
 *
 * FIXED (1.0): 原实现把 `waitpid(...) < 0` 也当成"已回收"并立刻
 * slot_free —— waitpid 出错（例如被信号打断、或 tid 根本不在本进程名下）
 * 时线程可能还在跑，槽位被复用就等于把**正在运行的栈**交给新线程覆写。
 * 现在只有 waitpid 真的返回该 tid 才释放；否则保留槽位（宁可晚一点回收，
 * 也不能把活线程的栈分出去）。判断退出用的是 tid 字（CLONE_CHILD_CLEARTID），
 * 它先于 waitpid 成功，因此"tid 已清零但回收失败"表现为推迟一轮。
 */
static void pth_sweep_detached(void) {
    for (int i = 0; i < PTHREAD_MAX; i++) {
        struct pth_slot *s = &g_slots[i];
        if (!s->used || !s->detached || !s->reapable || s->reap_tid <= 0) continue;
        int st = 0;
        int r = waitpid(s->reap_tid, &st, 1 /* WNOHANG */);
        if (r == s->reap_tid) {
            s->reap_tid = 0;
            slot_free(s);
        }
    }
}

int pthread_create(pthread_t *tid, const pthread_attr_t *attr,
                   void *(*start_routine)(void *), void *arg) {
    if (!start_routine) return PTHREAD_EINVAL;
    pth_sweep_detached();
    struct pth_slot *s = slot_alloc();
    if (!s) return PTHREAD_EAGAIN;           /* 槽位用尽（相当于 EAGAIN） */

    s->start = start_routine;
    s->arg   = arg;
    if (attr && attr->detach_state == PTHREAD_CREATE_DETACHED) s->detached = 1;

    /*
     * FIXED (1.0): attr->stack_size 参与栈顶计算。
     * FIXED (v4.14.0): AUDIT-P1-8 — 每线程栈改为独立匿名 mmap（大小
     * want，向上取整到页），并在最低地址额外映射一页 PROT_NONE 保护页。
     * 栈向下增长，溢出落到保护页 → 用户态访问 fault → SIGSEGV，不再
     * 破坏相邻 g_slots[] 的元数据。mmap/mprotect/munmap 失败则明确让
     * pthread_create 失败（返回 PTHREAD_EAGAIN），不做无保护的降级。
     */
    size_t want = (attr && attr->stack_size) ? attr->stack_size : PTHREAD_STACK_SIZE;
    /*
     * FIXED (v4.15.0): P3-7 — pthread.h documents that an out-of-range
     * stack size returns EINVAL, but pthread_create silently clamped it to
     * 16 KiB..64 KiB.  Honour the documented contract.
     */
    if (want < 16 * 1024 || want > PTHREAD_STACK_SIZE) {
        slot_free(s);
        return PTHREAD_EINVAL;
    }
    want = (want + 0xFFFUL) & ~(size_t)0xFFFUL;   /* whole pages, 16-byte aligned */
    if (pth_stack_alloc(s, want) != 0) {
        slot_free(s);
        return PTHREAD_EAGAIN;
    }
    void *top = (void *)((char *)s->stack_map + PTHREAD_GUARD_SIZE + want);

    long pid = pth_spawn(top, (void *)&s->tid, s);
    if (pid <= 0) {                         /* clone 失败：归还槽位 */
        slot_free(s);
        return PTHREAD_EAGAIN;
    }
    /*
     * s->self_tid 是"这个线程是谁"的稳定标识（tid 字会被内核在退出时清零，
     * 不能拿它当身份）。子线程的 trampoline 也会写同一个值，先写后返回，
     * 两边一致。
     */
    s->self_tid = (int)pid;
    /* FIXED (v4.13.0): AUDIT-P1-19 — an attr-detached thread had no reap_tid,
     * so pth_sweep_detached() never reaped it: its kernel task and slot
     * leaked until PTHREAD_MAX creations failed with EAGAIN. */
    if (s->detached) s->reap_tid = (int)pid;
    if (tid) *tid = (pthread_t)pid;
    return 0;
}

pthread_t pthread_self(void) {
    /* 本内核的 getpid() 返回的是**任务** id，正好可以当 tid 用。 */
    return (pthread_t)sys6(SYS_getpid, 0, 0, 0, 0, 0, 0);
}

int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

void pthread_exit(void *retval) {
    struct pth_slot *s = slot_by_tid((int)pthread_self());
    if (s) {
        s->retval = retval;
        pth_run_cleanups(s);
        pth_run_dtors(s);
    }
    sys6(SYS_exit, 0, 0, 0, 0, 0, 0);
    for (;;) { sys6(SYS_exit, 0, 0, 0, 0, 0, 0); }   /* 不会到达 */
}

int pthread_join(pthread_t tid, void **retval) {
    if (tid == pthread_self()) return PTHREAD_EDEADLK;

    struct pth_slot *s = slot_by_tid((int)tid);
    if (!s) return PTHREAD_ESRCH;
    if (s->detached) return PTHREAD_EINVAL;

    /* 等内核把 tid 字清零（线程退出的 CLONE_CHILD_CLEARTID 契约） */
    while (__atomic_load_n(&s->tid, __ATOMIC_ACQUIRE) != 0) {
        int v = __atomic_load_n(&s->tid, __ATOMIC_ACQUIRE);
        if (v == 0) break;
        futex_wait((int *)&s->tid, v, -1);
    }
    if (retval) *retval = s->retval;
    /* 线程已经是 ZOMBIE：用 waitpid 回收它的 task_struct 与内核栈
     * （join 者就是创建者，也就是它的父任务）。
     * FIXED (v4.15.0): P3-9 — only free the slot when waitpid really reaped
     * THIS task.  A join from a non-creator task gets ECHILD (or another
     * error); the old code ignored the return value, reported success and
     * freed/unmapped the stack of a task that was still an unreaped zombie
     * (slot reuse handed that stack to a new thread). */
    {
        int st = 0;
        int wr = (int)waitpid((int)tid, &st, 0);
        if (wr != (int)tid) return PTHREAD_ESRCH;
    }
    slot_free(s);
    return 0;
}

int pthread_detach(pthread_t tid) {
    struct pth_slot *s = slot_by_tid((int)tid);
    if (!s) return PTHREAD_ESRCH;
    s->detached = 1;
    if (__atomic_load_n(&s->tid, __ATOMIC_ACQUIRE) == 0) {
        /* 已经退出：立刻回收任务与槽位 */
        int st = 0;
        if (waitpid((int)tid, &st, 0) == (int)tid) slot_free(s);
        else s->reap_tid = (int)tid;      /* 推迟到下次扫描 */
    } else {
        /* 还没退出：记下 id，后续库调用用 WNOHANG 扫掉 */
        s->reap_tid = (int)tid;
    }
    return 0;
}

/* ---- 取消 -------------------------------------------------------------- */
int pthread_kill(pthread_t tid, int sig) {
    long r = sys6(SYS_tgkill, (long)sys6(SYS_getpid, 0, 0, 0, 0, 0, 0),
                  (long)tid, (long)sig, 0, 0, 0);
    return r == 0 ? 0 : PTHREAD_ESRCH;
}

int pthread_cancel(pthread_t tid) {
    struct pth_slot *s = slot_by_tid((int)tid);
    if (!s) return PTHREAD_ESRCH;
    __atomic_store_n(&s->cancel, 1, __ATOMIC_RELEASE);
    /* 叫醒可能正阻塞的等待者一次，让它自己走到取消点；本层不做异步打断
     * （PTHREAD_CANCEL_ASYNCHRONOUS 在 setcanceltype 处被明确拒绝）。 */
    futex_wake((int *)&s->cancel, 1);
    return 0;
}

int pthread_setcancelstate(int state, int *oldstate) {
    if (state != PTHREAD_CANCEL_ENABLE && state != PTHREAD_CANCEL_DISABLE)
        return PTHREAD_EINVAL;
    struct pth_slot *s = self_slot();
    if (!s) return PTHREAD_EAGAIN;
    if (oldstate) *oldstate = s->cancel_state;
    s->cancel_state = state;
    /* 从 DISABLE 切到 ENABLE 时，挂起的取消必须在一个取消点生效。 */
    if (state == PTHREAD_CANCEL_ENABLE &&
        __atomic_load_n(&s->cancel, __ATOMIC_ACQUIRE)) {
        pthread_testcancel();
    }
    return 0;
}

int pthread_setcanceltype(int type, int *oldtype) {
    struct pth_slot *s = self_slot();
    if (!s) return PTHREAD_EAGAIN;
    if (oldtype) *oldtype = s->cancel_type;
    /* 异步取消需要在任意指令处打断线程，本内核做不到；宁可返回 EINVAL
     * 也不假装支持（见 pthread.h 的范围声明）。 */
    if (type == PTHREAD_CANCEL_ASYNCHRONOUS) return PTHREAD_EINVAL;
    if (type != PTHREAD_CANCEL_DEFERRED) return PTHREAD_EINVAL;
    s->cancel_type = type;
    return 0;
}

void pthread_testcancel(void) {
    struct pth_slot *s = self_slot();
    if (!s) return;
    if (s->cancel_state != PTHREAD_CANCEL_ENABLE) return;
    if (!__atomic_load_n(&s->cancel, __ATOMIC_ACQUIRE)) return;

    /* 取消：先跑清理栈，再跑 TSD 析构，最后以 PTHREAD_CANCELED 退出。 */
    s->retval = PTHREAD_CANCELED;
    pth_run_cleanups(s);
    pth_run_dtors(s);
    sys6(SYS_exit, 0, 0, 0, 0, 0, 0);
    for (;;) { sys6(SYS_exit, 0, 0, 0, 0, 0, 0); }
}

/* ---- 互斥量：三态 futex 锁（0 空闲 / 1 锁定无等待者 / 2 锁定有等待者） -- */
int pthread_mutex_init(pthread_mutex_t *m, const void *attr) {
    (void)attr;
    if (!m) return PTHREAD_EINVAL;
    m->lock = 0;
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }

int pthread_mutex_lock(pthread_mutex_t *m) {
    if (!m) return PTHREAD_EINVAL;
    int c = 0;
    if (__atomic_compare_exchange_n(&m->lock, &c, 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    for (;;) {
        if (__atomic_exchange_n(&m->lock, 2, __ATOMIC_ACQUIRE) == 0) return 0;
        futex_wait((int *)&m->lock, 2, -1);
    }
}

int pthread_mutex_trylock(pthread_mutex_t *m) {
    if (!m) return PTHREAD_EINVAL;
    int c = 0;
    if (__atomic_compare_exchange_n(&m->lock, &c, 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    return PTHREAD_EBUSY;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    if (!m) return PTHREAD_EINVAL;
    if (__atomic_exchange_n(&m->lock, 0, __ATOMIC_RELEASE) == 2)
        futex_wake((int *)&m->lock, 1);
    return 0;
}

/* ---- 条件变量 ---------------------------------------------------------- */
int pthread_cond_init(pthread_cond_t *c, const void *attr) {
    (void)attr;
    if (!c) return PTHREAD_EINVAL;
    c->seq = 0;
    return 0;
}
int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }

/*
 * FIXED (v4.15.0): P1-I — cancellation during pthread_cond_wait/timedwait.
 *
 * The old code called futex_wait()/futex_wait_abs(), which ran
 * pthread_testcancel() internally: when the thread was cancelled while
 * blocked on the condition variable, the cleanup stack was popped and the
 * thread exited with the MUTEX STILL UNLOCKED.  POSIX requires the mutex to
 * be reacquired before cancellation takes effect; the classic
 * pthread_cleanup_push(unlock, &m) pattern then unlocked a lock it no longer
 * held (or the next unlock released a lock owned by another thread).
 * Use the raw waits, and on a pending cancellation re-lock first, then run
 * pthread_testcancel() (which never returns when it really cancels; if
 * cancellation was disabled in the meantime, unlock and keep waiting).
 */
static void pth_cond_cancel_check(pthread_mutex_t *m) {
    if (!pth_cancel_pending_self()) return;
    pthread_mutex_lock(m);
    pthread_testcancel();
    pthread_mutex_unlock(m);
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    if (!c || !m) return PTHREAD_EINVAL;
    int seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
    /* 先记代次再解锁：signal 发生在"解锁之后、等待之前"也不会丢 ——
     * 它已经改变了 seq，下面的循环条件直接不成立。 */
    pthread_mutex_unlock(m);
    while (__atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) == seq) {
        futex_wait_raw((int *)&c->seq, seq, -1);
        pth_cond_cancel_check(m);
    }
    pthread_mutex_lock(m);
    return 0;
}

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m,
                           const struct timespec *abstime) {
    if (!c || !m) return PTHREAD_EINVAL;
    if (!abstime) { pthread_mutex_unlock(m); return PTHREAD_EINVAL; }

    int seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(m);
    int timed_out = 0;
    while (__atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) == seq) {
        long r = futex_wait_abs_raw((int *)&c->seq, seq, abstime);
        pth_cond_cancel_check(m);
        if (r < 0 && __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) == seq) {
            timed_out = 1;      /* 内核只有在被唤醒或超时时才返回 */
            break;
        }
    }
    pthread_mutex_lock(m);
    return timed_out ? PTHREAD_ETIMEDOUT : 0;
}

int pthread_cond_signal(pthread_cond_t *c) {
    if (!c) return PTHREAD_EINVAL;
    __atomic_fetch_add(&c->seq, 1, __ATOMIC_RELEASE);
    futex_wake((int *)&c->seq, 1);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *c) {
    if (!c) return PTHREAD_EINVAL;
    __atomic_fetch_add(&c->seq, 1, __ATOMIC_RELEASE);
    futex_wake((int *)&c->seq, 0x7FFFFFFF);
    return 0;
}

/* ---- 读写锁：state >= 0 读者数，-1 写者独占 ---------------------------- */
int pthread_rwlock_init(pthread_rwlock_t *l, const void *attr) {
    (void)attr;
    if (!l) return PTHREAD_EINVAL;
    l->state = 0;
    return 0;
}
int pthread_rwlock_destroy(pthread_rwlock_t *l) { (void)l; return 0; }

int pthread_rwlock_rdlock(pthread_rwlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    for (;;) {
        int s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
        if (s >= 0) {
            if (__atomic_compare_exchange_n(&l->state, &s, s + 1, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                return 0;
            continue;                       /* 竞态：重读 */
        }
        futex_wait((int *)&l->state, s, -1);
    }
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    int s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
    if (s < 0) return PTHREAD_EBUSY;
    if (__atomic_compare_exchange_n(&l->state, &s, s + 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    return PTHREAD_EBUSY;
}

int pthread_rwlock_wrlock(pthread_rwlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    for (;;) {
        int s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
        if (s == 0) {
            if (__atomic_compare_exchange_n(&l->state, &s, -1, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                return 0;
            continue;
        }
        futex_wait((int *)&l->state, s, -1);
    }
}

int pthread_rwlock_trywrlock(pthread_rwlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    int s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
    if (s != 0) return PTHREAD_EBUSY;
    if (__atomic_compare_exchange_n(&l->state, &s, -1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    return PTHREAD_EBUSY;
}

int pthread_rwlock_unlock(pthread_rwlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    int s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
    if (s == -1) {
        __atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
        futex_wake((int *)&l->state, 0x7FFFFFFF);   /* 读者和写者都可能被唤醒 */
        return 0;
    }
    if (s > 0) {
        if (__atomic_fetch_sub(&l->state, 1, __ATOMIC_RELEASE) == 1) {
            /* 最后一个读者离开：唤醒一个写者 */
            futex_wake((int *)&l->state, 1);
        }
        return 0;
    }
    return PTHREAD_EINVAL;
}

/* ---- 自旋锁 ------------------------------------------------------------ */
int pthread_spin_init(pthread_spinlock_t *l, int pshared) {
    (void)pshared;
    if (!l) return PTHREAD_EINVAL;
    l->lock = 0;
    return 0;
}
int pthread_spin_destroy(pthread_spinlock_t *l) { (void)l; return 0; }
int pthread_spin_lock(pthread_spinlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    while (__atomic_exchange_n(&l->lock, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&l->lock, __ATOMIC_RELAXED)) {
            __asm__ volatile ("pause" ::: "memory");
        }
    }
    return 0;
}
int pthread_spin_trylock(pthread_spinlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    int c = 0;
    return __atomic_compare_exchange_n(&l->lock, &c, 1, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)
           ? 0 : PTHREAD_EBUSY;
}
int pthread_spin_unlock(pthread_spinlock_t *l) {
    if (!l) return PTHREAD_EINVAL;
    __atomic_store_n(&l->lock, 0, __ATOMIC_RELEASE);
    return 0;
}

/* ---- once -------------------------------------------------------------- */
int pthread_once(pthread_once_t *o, void (*init_routine)(void)) {
    if (!o) return PTHREAD_EINVAL;
    int s = __atomic_load_n(&o->state, __ATOMIC_ACQUIRE);
    if (s == 2) return 0;
    if (s == 0) {
        int expect = 0;
        if (__atomic_compare_exchange_n(&o->state, &expect, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (init_routine) init_routine();
            __atomic_store_n(&o->state, 2, __ATOMIC_RELEASE);
            futex_wake((int *)&o->state, 0x7FFFFFFF);
            return 0;
        }
    }
    /* 别人正在执行（1）或已完成（2）：等它变成 2。 */
    while (__atomic_load_n(&o->state, __ATOMIC_ACQUIRE) != 2) {
        futex_wait((int *)&o->state, 1, -1);
    }
    return 0;
}

/* ---- barrier ----------------------------------------------------------- */
int pthread_barrier_init(pthread_barrier_t *b, const void *attr, unsigned count) {
    (void)attr;
    if (!b || count == 0) return PTHREAD_EINVAL;
    b->total = count;
    b->count = 0;
    b->waiting = 0;
    b->seq = 0;
    return 0;
}
int pthread_barrier_destroy(pthread_barrier_t *b) { (void)b; return 0; }

int pthread_barrier_wait(pthread_barrier_t *b) {
    if (!b) return PTHREAD_EINVAL;
    /*
     * FIXED (v4.13.0): AUDIT-P1-18 — read the generation BEFORE bumping the
     * count.  The old order (count++ then seq read) let a preempted thread
     * read the NEXT generation after the last arriver had already reset the
     * count and moved seq on: it then waited for a generation change that
     * nobody could produce until it arrived again — a barrier-reuse
     * deadlock.  Also publish the reset with an atomic store before the seq
     * bump (release) so a waiter never observes seq advanced with a stale
     * non-zero count.
     */
    int seq = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
    unsigned idx = __atomic_fetch_add(&b->count, 1, __ATOMIC_ACQ_REL);
    if (idx + 1 == b->total) {
        /* 最后一个到达者：重置计数、推进代次、唤醒所有人。 */
        __atomic_store_n(&b->count, 0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&b->seq, 1, __ATOMIC_RELEASE);
        futex_wake((int *)&b->seq, 0x7FFFFFFF);
        return 0;                            /* 该线程返回 -1 以外的特殊值无必要 */
    }
    while (__atomic_load_n(&b->seq, __ATOMIC_ACQUIRE) == seq) {
        futex_wait((int *)&b->seq, seq, -1);
    }
    return 0;
}

/* ---- 线程私有数据（POSIX TLS 接口） ----------------------------------- */
int pthread_key_create(int *key, void (*destructor)(void *)) {
    if (!key) return PTHREAD_EINVAL;
    slot_lock();
    int k = g_next_key;
    if (k >= PTHREAD_KEYS_MAX) { slot_unlock(); return PTHREAD_EAGAIN; }
    g_next_key = k + 1;
    g_key_dtor[k] = destructor;
    slot_unlock();
    *key = k;
    return 0;
}

/*
 * FIXED (1.0): 删除的 key 可以被重新分配。原实现只递增游标、从不回收，
 * 8 次 create 之后永久失败（而 "8 个 key 用完了" 在多线程库里很快就会发生）。
 */
int pthread_key_delete(int key) {
    if (key < 0 || key >= PTHREAD_KEYS_MAX) return PTHREAD_EINVAL;
    slot_lock();
    g_key_dtor[key] = 0;
    /* FIXED (v4.13.0): AUDIT-P2-41 — drop every thread's value for the key;
     * a value left in a slot reappeared for a later thread that was assigned
     * the recycled key number. */
    for (int i = 0; i < PTHREAD_MAX; i++) g_slots[i].tsd[key] = 0;
    /* 游标回退到最低的空闲 key（只影响后续分配顺序，不改变已发出的编号）。 */
    int lowest_free = g_next_key;
    for (int k = 0; k < g_next_key; k++) {
        if (!g_key_dtor[k]) { lowest_free = k; break; }
    }
    g_next_key = lowest_free;
    slot_unlock();
    return 0;
}

int pthread_setspecific(int key, const void *value) {
    if (key < 0 || key >= PTHREAD_KEYS_MAX) return PTHREAD_EINVAL;
    struct pth_slot *s = self_slot();
    if (!s) return PTHREAD_EAGAIN;
    s->tsd[key] = (void *)value;
    return 0;
}

void *pthread_getspecific(int key) {
    if (key < 0 || key >= PTHREAD_KEYS_MAX) return 0;
    struct pth_slot *s = self_slot();
    return s ? s->tsd[key] : 0;
}
