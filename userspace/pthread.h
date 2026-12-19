/*
 * pthread.h - AuroraOS 自研的 POSIX 线程实现
 *
 * 这一层**不依赖任何第三方代码**：线程创建走 sys_clone(CLONE_VM|CLONE_FILES|
 * CLONE_SIGHAND|CLONE_THREAD)、同步走 SYS_futex、join 语义走 clone 的
 * CLONE_CHILD_SETTID / CLONE_CHILD_CLEARTID（内核在线程退出时把 tid 字清零并
 * futex 唤醒等待者）。
 *
 * 已实现：
 *   - create / join / detach / exit / self / equal / kill
 *   - mutex（三态 futex 锁）、cond（序列号 + futex）、rwlock、spin、once、
 *     barrier
 *   - key_create / setspecific / getspecific（POSIX 线程私有数据）
 *   - cancel（延迟取消）+ cleanup_push/pop + setcancelstate / setcanceltype
 *   - attr: detachstate / stacksize
 *
 * 明确的范围限制（诚实记录）：
 *   - **没有** `__thread` / `%fs` 风格的编译器 TLS：本内核用
 *     `-fstack-protector-strong`，栈保护金丝雀从 `%fs:0x28` 读取，FS 基址
 *     因此被内核占用（见 kernel/syscall.c 的 arch_prctl）。线程私有数据请用
 *     pthread_getspecific / setspecific。
 *   - **取消是延迟的**：只在线程自己调用 pthread_testcancel() 或本层的取消点
 *     时生效；PTHREAD_CANCEL_ASYNCHRONOUS 会返回 EINVAL（不做假实现）。
 *   - 线程栈大小上限为 PTHREAD_STACK_SIZE；attr 里的 stacksize 超过该上限
 *     会返回 EINVAL，不会被静默截断。FIXED (v4.14.0): AUDIT-P1-8 — 每个
 *     线程的栈不再嵌在槽位元数据里，而是独立的匿名 mmap（上限
 *     PTHREAD_STACK_SIZE），最低地址另有一页 PROT_NONE 保护页；栈溢出会
 *     在保护页上触发 SIGSEGV，而不会静默破坏相邻槽位的 tid/used/retval。
 *   - 错误码遵循 POSIX：返回 0 表示成功，返回正数 errno 表示失败（不是 -1）。
 */
#ifndef AURORAOS_PTHREAD_H
#define AURORAOS_PTHREAD_H

#include <stddef.h>

/* 本层需要的时间结构。若上层已经定义过（包含 <time.h> 的真实程序），
 * 用它自己的那份，避免重复定义。 */
#ifndef _STRUCT_TIMESPEC
#define _STRUCT_TIMESPEC
struct timespec { long tv_sec; long tv_nsec; };
#endif

typedef unsigned long pthread_t;

/* 线程数量上限与每线程栈大小上限。
 * FIXED (v4.14.0): AUDIT-P1-8 — 每线程栈由 pthread.c 用原始
 * mmap/mprotect 系统调用独立分配（底部带 PROT_NONE 保护页），不再静态
 * 内嵌于槽位结构；PTHREAD_STACK_SIZE 是单线程可用栈的上限。 */
#define PTHREAD_MAX          8
#define PTHREAD_STACK_SIZE   (64 * 1024)
#define PTHREAD_KEYS_MAX     8

#define PTHREAD_CANCELED     ((void *)-1L)

/* POSIX 返回的错误码（正的 errno 值） */
#define PTHREAD_EINVAL       22
#define PTHREAD_ESRCH         3
#define PTHREAD_EBUSY        16
#define PTHREAD_EDEADLK      35
#define PTHREAD_ETIMEDOUT   110
#define PTHREAD_EAGAIN       11

/* 取消状态 / 类型 */
#define PTHREAD_CANCEL_ENABLE         0
#define PTHREAD_CANCEL_DISABLE        1
#define PTHREAD_CANCEL_DEFERRED       0
#define PTHREAD_CANCEL_ASYNCHRONOUS   1

/* ---------------------------------------------------------------- 属性 */
typedef struct {
    int  detach_state;
    size_t stack_size;      /* 0 = 默认（PTHREAD_STACK_SIZE） */
} pthread_attr_t;
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1

int pthread_attr_init(pthread_attr_t *attr);
int pthread_attr_destroy(pthread_attr_t *attr);
int pthread_attr_setdetachstate(pthread_attr_t *attr, int state);
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize);
int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize);

/* ---------------------------------------------------------------- 线程 */
int  pthread_create(pthread_t *tid, const pthread_attr_t *attr,
                    void *(*start_routine)(void *), void *arg);
int  pthread_join(pthread_t tid, void **retval);
int  pthread_detach(pthread_t tid);
void pthread_exit(void *retval) __attribute__((noreturn));
pthread_t pthread_self(void);
int  pthread_equal(pthread_t a, pthread_t b);
int  pthread_kill(pthread_t tid, int sig);

/* ---------------------------------------------------------------- 取消 */
int  pthread_cancel(pthread_t tid);
void pthread_testcancel(void);
int  pthread_setcancelstate(int state, int *oldstate);
int  pthread_setcanceltype(int type, int *oldtype);

/*
 * 清理栈。POSIX 规定 push/pop 必须成对出现在同一作用域，宏的 do { ... }
 * while (0) 结构正好保证这一点，并在作用域退出时按 LIFO 弹出。
 */
struct pth_cleanup {
    void (*routine)(void *);
    void *arg;
    struct pth_cleanup *prev;
};
void pth_cleanup_push_impl(struct pth_cleanup *c,
                           void (*routine)(void *), void *arg);
void pth_cleanup_pop_impl(struct pth_cleanup *c, int execute);

#define pthread_cleanup_push(routine, arg) do {                    \
    struct pth_cleanup __pth_cleanup;                              \
    pth_cleanup_push_impl(&__pth_cleanup,                          \
                          (void (*)(void *))(routine), (void *)(arg));
#define pthread_cleanup_pop(execute)                               \
    pth_cleanup_pop_impl(&__pth_cleanup, (execute));               \
} while (0)

/* ------------------------------------------------------- 互斥量（futex） */
typedef struct { volatile int lock; } pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER { 0 }

int pthread_mutex_init(pthread_mutex_t *mutex, const void *attr);
int pthread_mutex_destroy(pthread_mutex_t *mutex);
int pthread_mutex_lock(pthread_mutex_t *mutex);
int pthread_mutex_trylock(pthread_mutex_t *mutex);
int pthread_mutex_unlock(pthread_mutex_t *mutex);

/* --------------------------------------------------- 条件变量（futex） */
/* seq 是"信号代次"：signal/broadcast 递增它并唤醒等待者，等待者在自己的
 * 代次上 futex_wait —— 这样既无丢失唤醒、也无从唤醒风暴。 */
typedef struct { volatile int seq; } pthread_cond_t;
#define PTHREAD_COND_INITIALIZER { 0 }

int pthread_cond_init(pthread_cond_t *cond, const void *attr);
int pthread_cond_destroy(pthread_cond_t *cond);
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                           const struct timespec *abstime);
int pthread_cond_signal(pthread_cond_t *cond);
int pthread_cond_broadcast(pthread_cond_t *cond);

/* ---------------------------------------------------------------- 读写锁 */
/* state: >= 0 为读者计数，-1 为写者独占。单个 futex 字即可表达。 */
typedef struct { volatile int state; } pthread_rwlock_t;
#define PTHREAD_RWLOCK_INITIALIZER { 0 }

int pthread_rwlock_init(pthread_rwlock_t *l, const void *attr);
int pthread_rwlock_destroy(pthread_rwlock_t *l);
int pthread_rwlock_rdlock(pthread_rwlock_t *l);
int pthread_rwlock_tryrdlock(pthread_rwlock_t *l);
int pthread_rwlock_wrlock(pthread_rwlock_t *l);
int pthread_rwlock_trywrlock(pthread_rwlock_t *l);
int pthread_rwlock_unlock(pthread_rwlock_t *l);

/* ------------------------------------------------------------- 自旋锁 */
typedef struct { volatile int lock; } pthread_spinlock_t;
#define PTHREAD_SPINLOCK_INITIALIZER { 0 }

int pthread_spin_init(pthread_spinlock_t *l, int pshared);
int pthread_spin_destroy(pthread_spinlock_t *l);
int pthread_spin_lock(pthread_spinlock_t *l);
int pthread_spin_trylock(pthread_spinlock_t *l);
int pthread_spin_unlock(pthread_spinlock_t *l);

/* -------------------------------------------------------------- once */
/* state: 0 = 未执行，1 = 执行中，2 = 已完成 */
typedef struct { volatile int state; } pthread_once_t;
#define PTHREAD_ONCE_INIT { 0 }
int pthread_once(pthread_once_t *once, void (*init_routine)(void));

/* ------------------------------------------------------------ barrier */
typedef struct {
    volatile unsigned total;
    volatile unsigned count;
    volatile unsigned waiting;
    volatile int      seq;
} pthread_barrier_t;

int pthread_barrier_init(pthread_barrier_t *b, const void *attr, unsigned count);
int pthread_barrier_destroy(pthread_barrier_t *b);
int pthread_barrier_wait(pthread_barrier_t *b);

/* ------------------------------------------------ 线程私有数据（POSIX TLS） */
int   pthread_key_create(int *key, void (*destructor)(void *));
int   pthread_key_delete(int key);
int   pthread_setspecific(int key, const void *value);
void *pthread_getspecific(int key);

#endif /* AURORAOS_PTHREAD_H */
