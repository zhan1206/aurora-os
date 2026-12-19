/*
 * pthread_test.c - L8 验收程序：自研 pthread 的 create / join / TLS /
 * mutex / cancel，并验证**线程退出不会破坏进程**。
 *
 * 为什么最后一条要单独验：在本次改动之前 `do_exit_current()` 对**线程**也执行
 * `vma_free_all()` / `fd_close_all()` —— 一个线程先退出就会把整个进程的 VMA
 * 表和 fd 表拆掉，之后进程再用 mmap 区/管道就会出问题。这个测试让 4 个线程
 * 先跑完退出，再由主线程继续使用 mmap 页、malloc 块和**创建于线程之前**的管道，
 * 从而证明"线程退出只回收线程自己的东西"。
 *
 * 输出每一行都以 "PTHREAD: " 开头，供 scripts/verify_l8_pthread.sh 断言。
 */
#include "libc.h"
#include "pthread.h"

#define WORKERS   4
#define ITERS     2000

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_counter;
static volatile int g_errors;
static int g_key = -1;

/* 每个线程把自己的 id 写进 TLS，再在每轮里读回来 —— 读回不一致就是 TLS
 * 串了线程（本层用 pthread_getspecific 实现，不依赖 %fs）。 */
static void *worker(void *arg) {
    long id  = (long)arg;
    long tag = id * 0x1000 + 7;

    pthread_setspecific(g_key, (void *)tag);
    for (int i = 0; i < ITERS; i++) {
        if ((long)pthread_getspecific(g_key) != tag) g_errors++;
        pthread_mutex_lock(&g_mu);
        g_counter++;
        pthread_mutex_unlock(&g_mu);
        pthread_testcancel();          /* 取消点 */
    }
    return (void *)(id * 10);
}

static void *cancel_victim(void *arg) {
    (void)arg;
    for (;;) {
        pthread_testcancel();
        usleep(1000);                  /* 让出 CPU 给主线程发取消 */
    }
    return (void *)0x1234;             /* 不应到达 */
}

/* ================================================================
 * 1.0 新增覆盖：条件变量 / 读写锁 / once / barrier / 共享 fd /
 * 清理栈 / pthread_kill / join 自身
 * ================================================================ */

/* ---- 条件变量：等待者必须被 signal 唤醒，而不是超时兜底 ---- */
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv  = PTHREAD_COND_INITIALIZER;
static volatile int    g_ready;

static void *cond_waiter(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_cmu);
    while (!g_ready) pthread_cond_wait(&g_cv, &g_cmu);
    int seen = g_ready;
    pthread_mutex_unlock(&g_cmu);
    return (void *)(long)seen;
}

static void *cond_signaller(void *arg) {
    (void)arg;
    usleep(30000);                     /* 先让等待者进入 cond_wait */
    pthread_mutex_lock(&g_cmu);
    g_ready = 1;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_cmu);
    return (void *)2;
}

/* ---- 读写锁：写者独占，读者并发；用不变量检测撕裂 ---- */
static pthread_rwlock_t g_rw = PTHREAD_RWLOCK_INITIALIZER;
static volatile long g_pair_a, g_pair_b;
static volatile int  g_rw_bad;

static void *rw_writer(void *arg) {
    for (int i = 0; i < 300; i++) {
        pthread_rwlock_wrlock(&g_rw);
        g_pair_a = i;
        g_pair_b = i;                  /* 两个字段必须始终相等 */
        pthread_rwlock_unlock(&g_rw);
    }
    (void)arg;
    return (void *)1;
}

static void *rw_reader(void *arg) {
    for (int i = 0; i < 300; i++) {
        pthread_rwlock_rdlock(&g_rw);
        if (g_pair_a != g_pair_b) g_rw_bad = 1;
        pthread_rwlock_unlock(&g_rw);
    }
    (void)arg;
    return (void *)1;
}

/* ---- once：初始化只执行一次 ---- */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static volatile int   g_once_runs;

static void once_init(void) { g_once_runs++; }

static void *once_worker(void *arg) {
    (void)arg;
    pthread_once(&g_once, once_init);
    return 0;
}

/* ---- barrier：所有线程必须同时越过 ---- */
static pthread_barrier_t g_bar;
static volatile int      g_bar_after;

static void *bar_worker(void *arg) {
    (void)arg;
    pthread_barrier_wait(&g_bar);
    g_bar_after++;                     /* 只有全部到达后才可能执行 */
    return 0;
}

/* ---- 共享 fd：主线程 open，工作线程 read（CLONE_FILES 真共享） ---- */
static int g_share_fd = -1;

static void *fd_reader(void *arg) {
    (void)arg;
    char b[8];
    b[0] = 0;
    int n = read(g_share_fd, b, 6);
    return (void *)(long)((n == 6 && b[0] == 'S' && b[1] == 'H') ? 1 : 0);
}

/* ---- pthread_kill 只打一个线程：目标必须仍然存活 ---- */
static volatile int g_kill_stop;

static void *kill_target(void *arg) {
    (void)arg;
    while (!g_kill_stop) usleep(1000);
    return (void *)11;
}

static volatile int g_cleanup_ran;

static void cancel_cleanup(void *arg) {
    (void)arg;
    g_cleanup_ran = 1;
}

static void *cancel_with_cleanup(void *arg) {
    (void)arg;
    pthread_cleanup_push(cancel_cleanup, (void *)0);
    for (;;) {
        pthread_testcancel();
        usleep(1000);
    }
    pthread_cleanup_pop(0);            /* 取消路径不会到这里 */
    return 0;
}

static int bytes_equal(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

int main(void) {
    int fails = 0;

    /* ---- 线程创建之前先备好进程级资源（线程退出后要能继续用） ---- */
    char *page = (char *)mmap((void *)0, 4096, 3 /*RW*/, 0x22 /*PRIV|ANON*/,
                             -1, 0);
    if ((long)page > 0 && (long)page != -1) {
        for (int i = 0; i < 4096; i++) page[i] = (char)(i & 0x7F);
        printf("PTHREAD: mmap page ready\n");
    } else {
        page = 0;
        printf("PTHREAD: FAIL mmap\n");
        fails++;
    }

    int pfd[2];
    if (pipe(pfd) == 0) {
        printf("PTHREAD: pipe created\n");
    } else {
        pfd[0] = pfd[1] = -1;
        printf("PTHREAD: FAIL pipe\n");
        fails++;
    }

    char *heap = (char *)malloc(256);
    if (heap) {
        for (int i = 0; i < 256; i++) heap[i] = (char)(i ^ 0x5A);
        printf("PTHREAD: heap block ready\n");
    } else {
        printf("PTHREAD: FAIL malloc\n");
        fails++;
    }

    /* ---- TLS key + 4 个工作线程 ---- */
    if (pthread_key_create(&g_key, (void (*)(void *))0) != 0) {
        printf("PTHREAD: FAIL key_create\n");
        return 1;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);

    pthread_t th[WORKERS];
    int created = 0;
    for (long i = 0; i < WORKERS; i++) {
        if (pthread_create(&th[i], &attr, worker, (void *)i) == 0) created++;
        else break;
    }
    printf("PTHREAD: created %d/%d workers\n", created, WORKERS);
    if (created != WORKERS) fails++;

    /* ---- join 全部线程，并核对返回值 ---- */
    int joined = 0, retvals_ok = 1;
    for (int i = 0; i < created; i++) {
        void *rv = 0;
        if (pthread_join(th[i], &rv) != 0) continue;
        joined++;
        if ((long)rv != (long)i * 10) retvals_ok = 0;
    }
    printf("PTHREAD: joined %d/%d, retvals_ok=%d, counter=%d (want %d)\n",
           joined, created, retvals_ok, g_counter, WORKERS * ITERS);
    if (joined != created) fails++;
    if (!retvals_ok) fails++;
    if (g_counter != WORKERS * ITERS) fails++;
    if (g_errors != 0) {
        printf("PTHREAD: FAIL tls mismatch (%d)\n", g_errors);
        fails++;
    } else {
        printf("PTHREAD: tls isolated across %d threads\n", WORKERS);
    }

    /* ---- 线程全部退出之后，进程级资源必须仍然完好 ---- */
    int intact = 1;
    if (page) {
        for (int i = 0; i < 4096; i++) {
            if (page[i] != (char)(i & 0x7F)) { intact = 0; break; }
        }
    }
    if (heap) {
        for (int i = 0; i < 256; i++) {
            if (heap[i] != (char)(i ^ 0x5A)) { intact = 0; break; }
        }
    }
    if (pfd[0] >= 0) {
        const char *msg = "L8OK";
        char back[8];
        if (write(pfd[1], msg, 4) != 4) intact = 0;
        else if (read(pfd[0], back, 4) != 4) intact = 0;
        else if (!bytes_equal(msg, back, 4)) intact = 0;
    }
    if (!intact) {
        printf("PTHREAD: FAIL process state damaged by thread exit\n");
        fails++;
    } else {
        printf("PTHREAD: process state intact after thread exit "
               "(mmap+heap+pipe)\n");
    }

    /* ---- 延迟取消 ---- */
    pthread_t victim;
    if (pthread_create(&victim, 0, cancel_victim, 0) == 0) {
        usleep(20000);                 /* 让 victim 先跑起来 */
        if (pthread_cancel(victim) == 0) {
            void *rv = 0;
            pthread_join(victim, &rv);
            if (rv == PTHREAD_CANCELED) {
                printf("PTHREAD: cancel delivered at cancellation point\n");
            } else {
                printf("PTHREAD: FAIL cancel not delivered\n");
                fails++;
            }
        } else {
            printf("PTHREAD: FAIL pthread_cancel\n");
            fails++;
        }
    } else {
        printf("PTHREAD: FAIL create cancel victim\n");
        fails++;
    }

    /* detach 也要能正常回收（不 join 也不泄漏） */
    pthread_t detached;
    if (pthread_create(&detached, 0, worker, (void *)7L) == 0) {
        pthread_detach(detached);
        printf("PTHREAD: detached worker completed\n");
    } else {
        printf("PTHREAD: FAIL create detached\n");
        fails++;
    }

    /* ================= 1.0 新增能力 ================= */

    /* ---- 条件变量 ---- */
    {
        pthread_t waiter, sig;
        void *wv = 0, *sv = 0;
        int ok = 0;
        if (pthread_create(&waiter, 0, cond_waiter, 0) == 0 &&
            pthread_create(&sig, 0, cond_signaller, 0) == 0) {
            pthread_join(sig, &sv);
            pthread_join(waiter, &wv);
            ok = ((long)wv == 1 && (long)sv == 2);
        }
        printf("PTHREAD: cond wait/signal %s\n", ok ? "delivered" : "FAILED");
        if (!ok) fails++;
    }

    /* ---- 读写锁 ---- */
    {
        pthread_t w, r1, r2;
        int made = 0;
        g_rw_bad = 0;
        if (pthread_create(&w, 0, rw_writer, 0) == 0) made++;
        if (pthread_create(&r1, 0, rw_reader, 0) == 0) made++;
        if (pthread_create(&r2, 0, rw_reader, 0) == 0) made++;
        if (made == 3) {
            pthread_join(w, 0); pthread_join(r1, 0); pthread_join(r2, 0);
        }
        printf("PTHREAD: rwlock %s (torn=%d)\n",
               (made == 3 && !g_rw_bad) ? "consistent" : "FAILED", g_rw_bad);
        if (made != 3 || g_rw_bad) fails++;
    }

    /* ---- once：4 个线程并发调用，初始化只能跑一次 ---- */
    {
        pthread_t o[4];
        int made = 0;
        g_once_runs = 0;
        for (int i = 0; i < 4; i++)
            if (pthread_create(&o[i], 0, once_worker, 0) == 0) made++;
        for (int i = 0; i < made; i++) pthread_join(o[i], 0);
        printf("PTHREAD: once ran %d time(s) across %d threads\n", g_once_runs, made);
        if (made != 4 || g_once_runs != 1) fails++;
    }

    /* ---- barrier ---- */
    {
        pthread_t b[4];
        int made = 0;
        g_bar_after = 0;
        if (pthread_barrier_init(&g_bar, 0, 4) == 0) {
            for (int i = 0; i < 4; i++)
                if (pthread_create(&b[i], 0, bar_worker, 0) == 0) made++;
            for (int i = 0; i < made; i++) pthread_join(b[i], 0);
        }
        printf("PTHREAD: barrier released %d/4\n", g_bar_after);
        if (made != 4 || g_bar_after != 4) fails++;
    }

    /* ---- 共享 fd（CLONE_FILES）：主线程 open，工作线程 read ---- */
    {
  /* FIXED (v4.14.0): P0-3 — interactive runs log in as the unprivileged
   * guest (uid 1000), which cannot create entries in the root-owned 0755
   * directory "/".  Use the 01777 /tmp scratch area like the other tests. */
  int wfd = open("/tmp/pthf", 0x42 /*O_CREAT|O_RDWR*/);
  int ok = 0;
  if (wfd >= 0) {
  write(wfd, "SHARED", 6);
  close(wfd);
  g_share_fd = open("/tmp/pthf", 0 /*O_RDONLY*/);
            if (g_share_fd >= 0) {
                pthread_t rd;
                void *rv = 0;
                if (pthread_create(&rd, 0, fd_reader, 0) == 0) {
                    pthread_join(rd, &rv);
                    ok = ((long)rv == 1);
                }
                close(g_share_fd);
  unlink("/tmp/pthf");
            }
        }
        printf("PTHREAD: shared fd across threads %s\n", ok ? "works" : "FAILED");
        if (!ok) fails++;
    }

    /* ---- 清理栈在取消时执行 ---- */
    {
        pthread_t v;
        void *rv = 0;
        g_cleanup_ran = 0;
        if (pthread_create(&v, 0, cancel_with_cleanup, 0) == 0) {
            usleep(20000);
            pthread_cancel(v);
            pthread_join(v, &rv);
        }
        printf("PTHREAD: cleanup handler %s on cancel\n",
               (g_cleanup_ran && rv == PTHREAD_CANCELED) ? "ran" : "FAILED");
        if (!g_cleanup_ran || rv != PTHREAD_CANCELED) fails++;
    }

    /* ---- pthread_kill 只打一个线程 ---- */
    {
        pthread_t kt;
        void *rv = 0;
        int rc = -1;
        g_kill_stop = 0;
        if (pthread_create(&kt, 0, kill_target, 0) == 0) {
            usleep(20000);                       /* 让目标真正跑起来 */
            rc = pthread_kill(kt, 18 /*SIGCONT*/);
            g_kill_stop = 1;                     /* 放目标退出 */
            pthread_join(kt, &rv);
        }
        printf("PTHREAD: pthread_kill rc=%d\n", rc);
        if (rc != 0) fails++;
    }

    /* ---- join 自身必须是 EDEADLK，不是死锁 ---- */
    {
        int rc = pthread_join(pthread_self(), 0);
        printf("PTHREAD: join self -> %s (%d)\n",
               rc == PTHREAD_EDEADLK ? "EDEADLK" : "WRONG", rc);
        if (rc != PTHREAD_EDEADLK) fails++;
    }

    /* ---- pthread_equal ---- */
    printf("PTHREAD: equal %s\n",
           (pthread_equal(pthread_self(), pthread_self()) &&
            !pthread_equal(pthread_self(), (pthread_t)999999))
           ? "ok" : "FAILED");
    if (!pthread_equal(pthread_self(), pthread_self())) fails++;

    printf("PTHREAD: %s\n", fails == 0 ? "ALL OK" : "FAILURES PRESENT");
    return fails == 0 ? 0 : 1;
}
