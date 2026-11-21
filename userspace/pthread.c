/*
 * pthread.c - AuroraOS 自研 POSIX 线程实现（见 pthread.h 的范围声明）
 *
 * 全部通过原始 syscall 实现，不依赖任何外部库：
 *   SYS_clone(56)          线程创建（CLONE_VM|CLONE_THREAD + SETTID/CLEARTID）
 *   SYS_futex(202)         互斥量与 join 的等待/唤醒
 *   SYS_exit(60)           线程退出（内核把 tid 字清零并唤醒 join 者）
 *   SYS_getpid(39)         线程自身标识（本内核 getpid 返回的是**任务** id）
 *
 * 为什么 join 能工作：clone 时把 `&slot->tid` 作为 ctid 传下去，内核在
 * 系统调用返回父任务之前把子任务的 pid 写进去（CLONE_CHILD_SETTID），
 * 在线程退出时写 0 并 futex 唤醒等待者（CLONE_CHILD_CLEARTID，见
 * kernel/syscall.c 的 sys_clear_child_tid()）。pthread_join 只是在
 * `&slot->tid` 上等它变成 0。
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
#define SYS_getpid          39
#define SYS_clone           56
#define SYS_exit            60
#define SYS_futex          202
#define SYS_set_tid_address 218

#define FUTEX_WAIT           0
#define FUTEX_WAKE           1

/*
 * clone 标志：与 userspace/mstress.c 的 M4 双线程封装保持一致
 * （0x1D00 = VM|FILES|SIGHAND|0x1000，内核 sys_fork 在这一组下置
 *  child->is_thread 并共享 cr3），另外加上本层需要的两个：
 *   CLONE_CHILD_SETTID   0x01000000  内核把子 tid 写进 ctid
 *   CLONE_CHILD_CLEARTID 0x00200000  线程退出时清零并 futex 唤醒
 * 合起来就是 pth_spawn 内联汇编里的立即数 0x01211D00。
 */

static long futex_wait(int *uaddr, int val, long timeout_ms) {
    struct { long sec; long nsec; } ts;
    long tptr = 0;
    if (timeout_ms >= 0) {
        ts.sec  = timeout_ms / 1000;
        ts.nsec = (timeout_ms % 1000) * 1000000L;
        tptr = (long)&ts;
    }
    return sys6(SYS_futex, (long)uaddr, FUTEX_WAIT, (long)val, tptr, 0, 0);
}

static long futex_wake(int *uaddr, int n) {
    return sys6(SYS_futex, (long)uaddr, FUTEX_WAKE, (long)n, 0, 0, 0);
}

/* ---- 线程槽位表（静态，避免多线程竞争 libc 的 malloc） ------------------ */
struct pth_slot {
    volatile int tid;        /* 内核维护：CLONE_CHILD_SETTID 写入，退出时清零 */
    volatile int used;       /* 1 = 已分配（join 或 detach 后释放） */
    volatile int detached;
    volatile int cancel;     /* 延迟取消标志 */
    volatile int self_tid;   /* 稳定标识（tid 字退出后会被清零，不能当身份） */
    int  reap_tid;           /* detached 线程：待 waitpid 回收的任务 id */
    void *(*start)(void *);
    void *arg;
    void *retval;
    void *tsd[PTHREAD_KEYS_MAX];
    char  stack[PTHREAD_STACK_SIZE] __attribute__((aligned(16)));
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
        s->reap_tid = 0;
        s->start = 0;
        s->arg = 0;
        s->retval = 0;
        for (int k = 0; k < PTHREAD_KEYS_MAX; k++) s->tsd[k] = 0;
    }
    slot_unlock();
    return s;
}

static void slot_free(struct pth_slot *s) {
    slot_lock();
    s->used = 0;
    s->tid = 0;
    s->self_tid = 0;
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
        pth_run_dtors(s);
    }
    sys6(SYS_exit, 0, 0, 0, 0, 0, 0);
    for (;;) { sys6(SYS_exit, 0, 0, 0, 0, 0, 0); }   /* 不会到达 */
}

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
    if (!attr) return -1;
    attr->detach_state = PTHREAD_CREATE_JOINABLE;
    return 0;
}
int pthread_attr_destroy(pthread_attr_t *attr) { (void)attr; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t *attr, int state) {
    if (!attr) return -1;
    attr->detach_state = state;
    return 0;
}

/* ---- 线程生命周期 ------------------------------------------------------ */
/*
 * detached 线程没有人 join，它的 task_struct / 内核栈靠 waitpid 回收；
 * 这里在每次库调用时顺带扫一遍已经结束的 detached 槽位（WNOHANG，不阻塞）。
 */
static void pth_sweep_detached(void) {
    for (int i = 0; i < PTHREAD_MAX; i++) {
        struct pth_slot *s = &g_slots[i];
        if (!s->used || !s->detached || s->reap_tid <= 0) continue;
        int st = 0;
        int r = waitpid(s->reap_tid, &st, 1 /* WNOHANG */);
        if (r == s->reap_tid || r < 0) {
            s->reap_tid = 0;
            slot_free(s);
        }
    }
}

int pthread_create(pthread_t *tid, const pthread_attr_t *attr,
                   void *(*start_routine)(void *), void *arg) {
    if (!start_routine) return -1;
    pth_sweep_detached();
    struct pth_slot *s = slot_alloc();
    if (!s) return -1;                      /* 槽位用尽（相当于 EAGAIN） */

    s->start = start_routine;
    s->arg   = arg;
    if (attr && attr->detach_state == PTHREAD_CREATE_DETACHED) s->detached = 1;

    void *top = (void *)((((unsigned long)s->stack) + PTHREAD_STACK_SIZE) & ~0xFUL);
    long pid = pth_spawn(top, (void *)&s->tid, s);
    if (pid <= 0) {                         /* clone 失败：归还槽位 */
        slot_free(s);
        return -1;
    }
    /*
     * s->self_tid 是"这个线程是谁"的稳定标识（tid 字会被内核在退出时清零，
     * 不能拿它当身份）。子线程的 trampoline 也会写同一个值，先写后返回，
     * 两边一致。
     */
    s->self_tid = (int)pid;
    if (tid) *tid = (pthread_t)pid;
    return 0;
}

pthread_t pthread_self(void) {
    /* 本内核的 getpid() 返回的是**任务** id，正好可以当 tid 用。 */
    return (pthread_t)sys6(SYS_getpid, 0, 0, 0, 0, 0, 0);
}

void pthread_exit(void *retval) {
    struct pth_slot *s = slot_by_tid((int)pthread_self());
    if (s) {
        s->retval = retval;
        pth_run_dtors(s);
    }
    sys6(SYS_exit, 0, 0, 0, 0, 0, 0);
    for (;;) { sys6(SYS_exit, 0, 0, 0, 0, 0, 0); }   /* 不会到达 */
}

int pthread_join(pthread_t tid, void **retval) {
    struct pth_slot *s = slot_by_tid((int)tid);
    if (!s) {                       /* 已经 join 过 / detach 且已结束 */
        if (retval) *retval = 0;
        return 0;
    }
    /* 等内核把 tid 字清零（线程退出的 CLONE_CHILD_CLEARTID 契约） */
    while (__atomic_load_n(&s->tid, __ATOMIC_ACQUIRE) != 0) {
        int v = __atomic_load_n(&s->tid, __ATOMIC_ACQUIRE);
        if (v == 0) break;
        futex_wait((int *)&s->tid, v, -1);
    }
    if (retval) *retval = s->retval;
    /* 线程已经是 ZOMBIE：用 waitpid 回收它的 task_struct 与 32 KiB 内核栈
     * （join 者就是创建者，也就是它的父任务）。 */
    {
        int st = 0;
        (void)waitpid((int)tid, &st, 0);
    }
    slot_free(s);
    return 0;
}

int pthread_detach(pthread_t tid) {
    struct pth_slot *s = slot_by_tid((int)tid);
    if (!s) return 0;
    s->detached = 1;
    if (__atomic_load_n(&s->tid, __ATOMIC_ACQUIRE) == 0) {
        /* 已经退出：立刻回收任务与槽位 */
        int st = 0;
        (void)waitpid((int)tid, &st, 0);
        slot_free(s);
    } else {
        /* 还没退出：记下 id，后续库调用用 WNOHANG 扫掉 */
        s->reap_tid = (int)tid;
    }
    return 0;
}

/* ---- 取消（延迟取消，需线程自己在取消点检查） -------------------------- */
int pthread_cancel(pthread_t tid) {
    struct pth_slot *s = slot_by_tid((int)tid);
    if (!s) return -1;
    __atomic_store_n(&s->cancel, 1, __ATOMIC_RELEASE);
    /* 把可能正阻塞在 pthread_testcancel 之外的等待者叫醒一次，让它自己
     * 走到取消点；本层不做异步打断（见 pthread.h 的范围声明）。 */
    futex_wake((int *)&s->cancel, 1);
    return 0;
}

void pthread_testcancel(void) {
    struct pth_slot *s = slot_by_tid((int)pthread_self());
    if (s && __atomic_load_n(&s->cancel, __ATOMIC_ACQUIRE)) {
        s->retval = PTHREAD_CANCELED;
        sys6(SYS_exit, 0, 0, 0, 0, 0, 0);
    }
}

/* ---- 互斥量：三态 futex 锁（0 空闲 / 1 锁定无等待者 / 2 锁定有等待者） -- */
int pthread_mutex_init(pthread_mutex_t *m, const void *attr) {
    (void)attr;
    if (!m) return -1;
    m->lock = 0;
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }

int pthread_mutex_lock(pthread_mutex_t *m) {
    if (!m) return -1;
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
    if (!m) return -1;
    int c = 0;
    if (__atomic_compare_exchange_n(&m->lock, &c, 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    return -1;                              /* EBUSY */
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    if (!m) return -1;
    if (__atomic_exchange_n(&m->lock, 0, __ATOMIC_RELEASE) == 2)
        futex_wake((int *)&m->lock, 1);
    return 0;
}

/* ---- 线程私有数据（POSIX TLS 接口） ----------------------------------- */
int pthread_key_create(int *key, void (*destructor)(void *)) {
    if (!key) return -1;
    slot_lock();
    int k = g_next_key;
    if (k >= PTHREAD_KEYS_MAX) { slot_unlock(); return -1; }
    g_next_key = k + 1;
    g_key_dtor[k] = destructor;
    slot_unlock();
    *key = k;
    return 0;
}

int pthread_key_delete(int key) {
    if (key < 0 || key >= PTHREAD_KEYS_MAX) return -1;
    g_key_dtor[key] = 0;
    return 0;
}

int pthread_setspecific(int key, const void *value) {
    if (key < 0 || key >= PTHREAD_KEYS_MAX) return -1;
    struct pth_slot *s = slot_by_tid((int)pthread_self());
    if (!s) return -1;
    s->tsd[key] = (void *)value;
    return 0;
}

void *pthread_getspecific(int key) {
    if (key < 0 || key >= PTHREAD_KEYS_MAX) return 0;
    struct pth_slot *s = slot_by_tid((int)pthread_self());
    return s ? s->tsd[key] : 0;
}
