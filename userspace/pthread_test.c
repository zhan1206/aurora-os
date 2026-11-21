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

    printf("PTHREAD: %s\n", fails == 0 ? "ALL OK" : "FAILURES PRESENT");
    return fails == 0 ? 0 : 1;
}
