/*
 * pthread.h - AuroraOS 自研的 POSIX 线程（pthread）最小实现
 *
 * 这一层**不依赖任何第三方代码**：线程创建走 sys_clone(CLONE_VM|CLONE_THREAD)、
 * 同步走 SYS_futex、线程结束时的 join 语义走 clone 的 CLONE_CHILD_SETTID /
 * CLONE_CHILD_CLEARTID（内核在最后一个线程函数返回后把 tid 字清零并
 * futex 唤醒等待者）。
 *
 * 已实现（有 pthread_test.c 与 scripts/verify_l8_pthread.sh 验收）：
 *   - pthread_create / join / detach / exit / self
 *   - pthread_mutex_*（futex 三态互斥量）
 *   - pthread_key_create / setspecific / getspecific（POSIX 线程私有数据）
 *   - pthread_cancel / testcancel（**延迟取消**：协作式，在取消点生效）
 *
 * 明确的范围限制（诚实记录，不做超出范围的承诺）：
 *   - **没有** `__thread` / `%fs` 风格的编译器 TLS：本内核用
 *     `-fstack-protector-strong`，栈保护金丝雀从 `%fs:0x28` 读取，FS 基址
 *     因此被内核占用（见 kernel/syscall.c 的 arch_prctl 注释）。POSIX 语义
 *     的线程私有数据由 pthread_getspecific/setspecific 提供，这是可移植的
 *     标准接口，但编译器生成的 `__thread` 变量拿不到。
 *   - **CLONE_FILES 真共享未实现**：fork/clone 复制的是 fd 表，所以一个线程
 *     close() 只影响它自己那份。（内核改动需要 fd 表指针化，属后续工作。）
 *   - **取消是延迟的**：只有在线程自己调用 pthread_testcancel()（或本层提供的
 *     取消点）时才生效；无法异步打断一个纯粹在算的用户态循环。
 *   - 线程栈是静态分配的（PTHREAD_MAX × PTHREAD_STACK_SIZE），不参与 malloc。
 */
#ifndef AURORAOS_PTHREAD_H
#define AURORAOS_PTHREAD_H

#include <stddef.h>

typedef unsigned long pthread_t;

/* 线程数量上限与每线程栈大小（静态，避免多线程竞争 libc 的 malloc）。 */
#define PTHREAD_MAX          8
#define PTHREAD_STACK_SIZE   (64 * 1024)
#define PTHREAD_KEYS_MAX     8

#define PTHREAD_CANCELED     ((void *)-1L)

/* ---------------------------------------------------------------- 属性 */
typedef struct { int detach_state; } pthread_attr_t;
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1

int pthread_attr_init(pthread_attr_t *attr);
int pthread_attr_destroy(pthread_attr_t *attr);
int pthread_attr_setdetachstate(pthread_attr_t *attr, int state);

/* ---------------------------------------------------------------- 线程 */
int  pthread_create(pthread_t *tid, const pthread_attr_t *attr,
                    void *(*start_routine)(void *), void *arg);
int  pthread_join(pthread_t tid, void **retval);
int  pthread_detach(pthread_t tid);
void pthread_exit(void *retval);
pthread_t pthread_self(void);

int  pthread_cancel(pthread_t tid);
void pthread_testcancel(void);

/* ------------------------------------------------------- 互斥量（futex） */
typedef struct { volatile int lock; } pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER { 0 }

int pthread_mutex_init(pthread_mutex_t *mutex, const void *attr);
int pthread_mutex_destroy(pthread_mutex_t *mutex);
int pthread_mutex_lock(pthread_mutex_t *mutex);
int pthread_mutex_trylock(pthread_mutex_t *mutex);
int pthread_mutex_unlock(pthread_mutex_t *mutex);

/* ------------------------------------------------ 线程私有数据（POSIX TLS） */
int   pthread_key_create(int *key, void (*destructor)(void *));
int   pthread_key_delete(int key);
int   pthread_setspecific(int key, const void *value);
void *pthread_getspecific(int key);

#endif /* AURORAOS_PTHREAD_H */
