/*
 * userspace/fault_test.c - user-fault regression tests.
 *
 * FIXED (v4.7.0): the 2026-10-24 verification report showed that a single
 * line of user code (`int x = *(volatile int*)0;`) halted the whole kernel,
 * and that mmap(MAP_FIXED) over the kernel identity map could tear down
 * kernel page tables.  Neither behaviour had a regression test, so both
 * returned silently.  Each case runs in a forked child; the parent only
 * passes if the child dies with SIGSEGV (status 139 = 128 + 11) and the
 * kernel keeps scheduling this process afterwards.
 */
#include "libc.h"

#define MAP_FIXED_ADDR   0x102000UL   /* inside the kernel identity map */
/* MAP_PRIVATE (0x02) | MAP_FIXED (0x10) | MAP_ANONYMOUS (0x20) */
#define MAP_FIXED_FLAGS  0x32

static int g_pass = 0;
static int g_fail = 0;

static void check(const char *name, int ok, int detail) {
    if (ok) {
        g_pass++;
        printf("  [PASS] %s\n", name);
    } else {
        g_fail++;
        printf("  [FAIL] %s (detail=%d)\n", name, detail);
    }
}

/* Fork a child, let it run @fn, and report the exit status. */
static int run_child(void (*fn)(void)) {
    int pid = fork();
    if (pid == 0) {
        fn();
        exit(0);                 /* reaching here means no fault happened */
    }
    if (pid < 0) return -1;
    int status = -1;
    int w = waitpid(pid, &status, 0);
    if (w != pid) return -2;
    return status;
}

static void child_null_read(void) {
    volatile int *p = (volatile int *)0;
    volatile int v = *p;
    printf("NULLREAD-UNEXPECTED value=%d\n", (int)v);
}

static void child_bad_fetch(void) {
    /* Executing an unmapped low address must be a user SIGSEGV. */
    void (*fn)(void) = (void (*)(void))0x1000UL;
    fn();
}

int main(void) {
    printf("SYSCALL-TEST: fault_test start\n");

    int st = run_child(child_null_read);
    check("user NULL read -> SIGSEGV (kernel survives)",
          st == 139, st);

    st = run_child(child_bad_fetch);
    check("user bad instruction fetch -> SIGSEGV",
          st == 139, st);

    errno = 0;
    void *r = mmap((void *)MAP_FIXED_ADDR, 4096, 3, MAP_FIXED_FLAGS, -1, 0);
    check("MAP_FIXED into kernel identity map rejected",
          r == (void *)-1 && errno == 22, errno);

    /* The kernel and this address space must still be fully functional. */
    check("kernel alive after the attacks", getpid() > 0, 0);

    printf("SYSCALL-TEST: fault_test %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("SYSCALL-TEST: all passed\n");
        exit(0);
    }
    exit(1);
}
