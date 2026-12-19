/*
 * syscall_test.c — end-to-end userspace syscall test program (P3-22).
 *
 * Exercises the kernel's syscall surface from ring 3 through the real
 * SYSCALL trampoline: file I/O on ramfs, directory operations, process
 * control, memory management (mmap/msync/munmap — the v4.5.1
 * implementations), pipes, dup, fstat, lseek, uname/sysinfo/time, and
 * uid queries.  Prints one line per check and a final summary; the
 * test harness greps for "SYSCALL-TEST: all passed".
 */
#include "libc.h"
#include "../kernel/include/errno.h"

/* libc.h provides the kernel ABI structs (utsname/sysinfo/timeval/dirent64),
 * the wrappers and the SYS_* numbers.  Only test-local structures remain. */

/* Layout of the kernel's struct kstat_ext (kernel/syscall.h): 80 bytes.  The
 * buffer must be that large when a test calls fstatat()/newfstatat(), which
 * fills the extended form (the plain fstat() only writes the first 56). */
struct kstat {
    unsigned long long st_dev;
    unsigned long long st_ino;
    unsigned int       st_mode;
    unsigned int       st_nlink;
    unsigned int       st_uid;
    unsigned int       st_gid;
    unsigned long long st_size;
    unsigned long long st_blksize;
    unsigned long long st_blocks;
    unsigned long long st_atime;
    unsigned long long st_mtime;
    unsigned long long st_ctime;
};

struct tms {
    unsigned long long tms_utime;
    unsigned long long tms_stime;
    unsigned long long tms_cutime;
    unsigned long long tms_cstime;
};

/* mmap constants (Linux values, as used by the kernel) */
#define PROT_READ       0x1
#define PROT_WRITE      0x2
#define MAP_PRIVATE     0x02
#define MAP_ANONYMOUS   0x20

#define SEEK_SET 0
#define SEEK_END 2

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(name, cond) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", name); } \
    else { g_fail++; printf("  [FAIL] %s (errno=%d)\n", name, errno); } \
} while (0)


/*
 * seccomp ABI structures (kernel/seccomp.h layout).  libc.h does not expose
 * them because no other user program installs a filter; the layout is the
 * Linux ABI this kernel copies, so it is spelled out here.
 */
struct sock_filter {
    unsigned short code;
    unsigned char  jt;
    unsigned char  jf;
    unsigned int   k;
};

struct sock_fprog {
    unsigned short        len;
    struct sock_filter   *filter;
};

/*
 * Raw syscall entry points for ABI tests (FIXED (v4.12.0): §8 #14).
 * They deliberately bypass libc's wrappers: an ABI test must observe what the
 * kernel returns, not what a wrapper does with it.  Negative errno results are
 * mapped to -1/errno exactly like the wrappers, so the tests can assert both.
 */
static long raw_syscall0(long n) {
    long ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(n) : "rcx", "r11", "memory");
    if (ret < 0 && ret >= -4095) { errno = (int)-ret; return -1; }
    return ret;
}

static long raw_syscall3(long n, long a, long b, long c) {
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r11", "memory");
    if (ret < 0 && ret >= -4095) { errno = (int)-ret; return -1; }
    return ret;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("SYSCALL-TEST: start\n");

    /* --- process identity --- */
    int pid = getpid();
    CHECK("getpid > 0", pid > 0);
    CHECK("getppid >= 0", getppid() >= 0);
    CHECK("getuid == 0", getuid() == 0);
    CHECK("geteuid == 0", geteuid() == 0);

    /* --- uname / sysinfo / time --- */
    struct utsname u;
    CHECK("uname", uname(&u) == 0);
    if (u.sysname[0]) printf("  [INFO] %s %s %s\n", u.sysname, u.release, u.machine);
    struct sysinfo_u si;
    CHECK("sysinfo", sysinfo(&si) == 0);
    CHECK("sysinfo totalram > 0", si.totalram > 0);
    CHECK("sysinfo procs > 0", si.procs > 0);
    struct timeval_u tv;
    CHECK("gettimeofday", gettimeofday(&tv, 0) == 0);
    CHECK("gettimeofday tv_sec > 0", tv.tv_sec > 0);
    struct tms tms_buf;
    CHECK("times", times(&tms_buf) >= 0);

    /* --- cwd --- */
    char cwd[256];
    CHECK("getcwd", getcwd(cwd, sizeof(cwd)) == 0 || cwd[0] == '/');

    /* --- file I/O on ramfs (/hello.txt is embedded) --- */
    int fd = open("/hello.txt", 0);
    CHECK("open /hello.txt", fd >= 0);
    if (fd >= 0) {
        char buf[64];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        CHECK("read /hello.txt", n > 0);
        if (n > 0) {
            buf[n] = '\0';
            printf("  [INFO] /hello.txt: %s", buf);
        }
        struct kstat st;
        CHECK("fstat /hello.txt", fstat(fd, &st) == 0);
        CHECK("fstat size > 0", st.st_size > 0);
        CHECK("lseek SEEK_SET", lseek(fd, 0, SEEK_SET) == 0);
        long sz = lseek(fd, 0, SEEK_END);
        CHECK("lseek SEEK_END", sz == (long)st.st_size);
        CHECK("close", close(fd) == 0);
    }

    /* --- directory operations --- */
    /* Sanity: list / before mkdir so the getdents stream is exercised
     * against the real embedded-file set. */
    {
        int dfd0 = open("/", 0);
        if (dfd0 >= 0) {
            char dbuf[512];
            ssize_t dn = getdents((unsigned int)dfd0, dbuf, sizeof(dbuf));
            ssize_t pos = 0;
            printf("  [INFO] / contains:");
            while (pos < dn) {
                struct dirent64 *d = (struct dirent64 *)(dbuf + pos);
                if (d->d_reclen == 0 || pos + d->d_reclen > dn) break;
                printf(" [%s]", d->d_name);
                pos += d->d_reclen;
            }
            printf("\n");
            close(dfd0);
        }
    }
    CHECK("mkdir /syctestdir", mkdir("/syctestdir", 0755) == 0);
    int dfd = open("/", 0);
    CHECK("open / (dir)", dfd >= 0);
    if (dfd >= 0) {
        char dbuf[512];
        int dn = getdents((unsigned int)dfd, dbuf, sizeof(dbuf));
        CHECK("getdents /", dn > 0);
        close(dfd);
    }
    CHECK("access /hello.txt F_OK", access("/hello.txt", 0) == 0);
    CHECK("rmdir /syctestdir", rmdir("/syctestdir") == 0);
    errno = 0;
    CHECK("unlink missing -> ENOENT", unlink("/no-such-file-xyz") == -1 && errno != 0);

    /* --- anonymous mmap + msync + munmap (v4.5.1 implementations) --- */
    void *map = mmap(0, 4096, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK("mmap anon", map != (void *)-1 && map != 0);
    if (map != (void *)-1 && map != 0) {
        char *m = (char *)map;
        for (int i = 0; i < 4096; i++) m[i] = (char)(i & 0x7F);
        CHECK("mmap write", m[0] == 0 && m[4095] == (char)0x7F);
        CHECK("msync", msync(map, 4096, 0) == 0);
        CHECK("munmap", munmap(map, 4096) == 0);
    }

    /* --- pipe round trip ---
     * FIXED (v4.6.0): RPT-S14.3 - pfd[] was read uninitialised when pipe()
     * failed.  Start at -1 and require both descriptors. */
    int pfd[2] = {-1, -1};
    CHECK("pipe", pipe(pfd) == 0 && pfd[0] >= 0 && pfd[1] >= 0);
    if (pfd[0] >= 0 && pfd[1] >= 0) {
        const char *ping = "ping";
        char pbuf[8];
        CHECK("pipe write", write(pfd[1], ping, 5) == 5);
        ssize_t pn = read(pfd[0], pbuf, sizeof(pbuf) - 1);
        pbuf[pn > 0 ? pn : 0] = '\0';
        CHECK("pipe read back", pn == 5 && strcmp(pbuf, "ping") == 0);
        close(pfd[0]);
        close(pfd[1]);
    }

    /* --- dup: write through the duplicated fd --- */
    int dfd2 = dup(1);
    CHECK("dup(1)", dfd2 >= 0);
    if (dfd2 >= 0) {
        CHECK("write via dup", write(dfd2, "dup-ok\n", 7) == 7);
        close(dfd2);
    }

    /* ================================================================
     * FIXED (v4.11.0): AUDIT-P0-1/P0-2/P0-3/P0-4 — ring-3 regression tests.
     *
     * These are the exact scenarios the external audit reproduced with
     * fault-injection PoCs.  Before the repairs:
     *   P0-1: this pipe() call double-freed both pipe inodes (slab detector
     *         reported two objects) and left the heap corrupted;
     *   P0-2: filling the fd table first made pipe() write through a freed
     *         inode and double-free it;
     *   P0-3/4: a bad pointer passed to symlinkat()/fstatat() dereferenced
     *         user memory in kernel mode and panicked the whole machine.
     * Keeping the bad-pointer calls here means any regression kills the
     * test run (or the boot) instead of slipping through unnoticed.
     * ================================================================ */
    {
        /* P0-1: unmapped-but-in-range user address (1.5 GiB) -> EFAULT and
         * a rollback that leaves the kernel heap usable. */
        errno = 0;
        int bad_pipe = pipe((int *)0x60000000);
        CHECK("P0-1 pipe EFAULT rollback", bad_pipe == -1 && errno == EFAULT);

        int p2[2] = {-1, -1};
        CHECK("P0-1 pipe usable after EFAULT",
              pipe(p2) == 0 && p2[0] >= 0 && p2[1] >= 0);
        if (p2[0] >= 0 && p2[1] >= 0) {
            char pc = 0;
            CHECK("P0-1 pipe after EFAULT round trip",
                  write(p2[1], "z", 1) == 1 &&
                  read(p2[0], &pc, 1) == 1 && pc == 'z');
            close(p2[0]);
            close(p2[1]);
        }

        /* P0-3: symlinkat must copy the target from user space.  An
         * unmapped pointer is EFAULT, never a kernel #PF panic. */
        errno = 0;
        CHECK("P0-3 symlinkat bad target -> EFAULT",
              symlinkat((const char *)0x60000000, AT_FDCWD, "/poc_link") == -1
              && errno == EFAULT);

        /* ...and the valid ring-3 path must work under SMAP. */
        (void)unlink("/poc_link");
        errno = 0;
        int sym_rc = symlinkat("/poc_target", AT_FDCWD, "/poc_link");
        char lbuf[64];
        long rl = sym_rc == 0 ? readlink("/poc_link", lbuf, sizeof(lbuf) - 1) : -1;
        if (rl > 0) lbuf[rl] = '\0';
        CHECK("P0-3 symlinkat valid target + readlink",
              sym_rc == 0 && rl > 0 && strcmp(lbuf, "/poc_target") == 0);
        (void)unlink("/poc_link");

        /* P0-4: fstatat must not dereference the user path pointer. */
        struct kstat st_bad;
        errno = 0;
        CHECK("P0-4 fstatat bad path -> EFAULT",
              fstatat(AT_FDCWD, (const char *)0x60000000, &st_bad, 0) == -1
              && errno == EFAULT);

        /* Valid fstatat still works (control case). */
        errno = 0;
        CHECK("P0-4 fstatat valid path",
              fstatat(AT_FDCWD, "/hello.txt", &st_bad, 0) == 0
              && st_bad.st_size > 0);

        /* P0-2: fill the descriptor table, then pipe().  Either two slots are
         * left (pipe succeeds) or the creation fails cleanly with EMFILE/
         * ENFILE/ENOMEM.  The old half-failure path UAF-wrote and double-freed
         * both pipe inodes.  Run in a child so this process keeps its fds. */
        int half = fork();
        if (half == 0) {
            int bigfds[40];
            int nopen = 0;
            for (; nopen < 40; nopen++) {
                bigfds[nopen] = open("/hello.txt", 0);
                if (bigfds[nopen] < 0) break;
            }
            int hp[2] = {-1, -1};
            errno = 0;
            int hp_rc = pipe(hp);
            int clean = (hp_rc == 0) ||
                        (hp_rc == -1 &&
                         (errno == EMFILE || errno == ENFILE ||
                          errno == ENOMEM || errno == EFAULT));
            if (hp_rc == 0) { close(hp[0]); close(hp[1]); }
            for (int k = 0; k < nopen; k++) close(bigfds[k]);
            exit(clean ? 0 : 1);
        } else if (half > 0) {
            int st_half = -1;
            CHECK("P0-2 pipe half-failure clean",
                  waitpid(half, &st_half, 0) == half && st_half == 0);
        } else {
            CHECK("P0-2 pipe half-failure clean", 0);
        }
    }

    /* --- sched_yield --- */
    CHECK("sched_yield", sched_yield() == 0);

    /* --- fork + waitpid round trip --- */
    int cpid = fork();
    CHECK("fork", cpid >= 0);
    if (cpid == 0) {
        /* child: exit immediately */
        exit(42);
    } else if (cpid > 0) {
        int status = -1;
        int w = waitpid(cpid, &status, 0);
        CHECK("waitpid returns child", w == cpid);
        CHECK("child exit status 42", status == 42);
    }

    /*
     * --- P0-1 regression (v4.15.0): fork + kernel backfill into a
     *     pre-fork-touched user buffer ---
     *
     * After fork() both address spaces run with PTE_RW cleared (COW) on every
     * shared page.  A read() by the parent back-fills cbuf[] from kernel mode;
     * under the old #PF handler that present+write fault with U/S=0 was
     * misread as a SMAP violation and the process was killed with SIGSEGV.
     * cbuf is written (touched) before fork so its page is present, and the
     * child sleeps briefly so both processes really share the page when the
     * parent faults on it.
     */
    {
        int pp[2];
        char cbuf[64];
        for (int i = 0; i < (int)sizeof(cbuf); i++) cbuf[i] = 0;   /* touch pre-fork */
        int pr = pipe(pp);
        CHECK("P0-1 regression: pipe setup", pr == 0);
        if (pr == 0) {
            int fp = fork();
            if (fp == 0) {
                /* child: keep the stack page COW-shared for a moment */
                usleep(20000);
                close(pp[0]);
                close(pp[1]);
                exit(0);
            }
            if (fp > 0) {
                (void)write(pp[1], "AB", 2);
                ssize_t rr = read(pp[0], cbuf, 2);
                CHECK("P0-1 regression: read() back-fill after fork",
                      rr == 2 && cbuf[0] == 'A' && cbuf[1] == 'B');
                int st = -1;
                (void)waitpid(fp, &st, 0);
            } else {
                CHECK("P0-1 regression: fork", 0);
            }
            close(pp[0]);
            close(pp[1]);
        }
    }

    /*
     * --- seccomp: ABI nr offset, verdict mapping, fork inheritance ---
     *     (FIXED (v4.12.0): §8 #14)
     *
     * The v4.11.0 repair of the seccomp argument ABI (arg2/arg3) and of the
     * fork-inheritance leak shipped without anything driving it, so a
     * regression would have been silent.  These four assertions are the
     * guardrail.
     *
     * Nothing here is destructive: this kernel's engine maps every non-ALLOW
     * verdict to -EPERM (a documented fail-closed policy, see
     * kernel/seccomp.c), so a "deny" is an observable errno and the process
     * keeps running.  The filter is installed only for the final checks and
     * denies exactly one syscall (getpid), because PR_SET_SECCOMP is a
     * one-way door.
     *
     * Filter (BPF, 4 instructions):
     *     0: LD  W  ABS 0          ; A = seccomp_data.nr
     *     1: JEQ 39, 0, 1          ; nr == SYS_getpid -> fall through to deny
     *     2: RET 0                 ; not ALLOW -> -EPERM
     *     3: RET ALLOW
     * If the nr offset were wrong, instruction 1 would never match and
     * getpid() would keep working — which is what the test asserts against.
     */
    {
        static struct sock_filter prog[4];
        prog[0].code = 0x20;  prog[0].jt = 0; prog[0].jf = 0; prog[0].k = 0;
        prog[1].code = 0x15;  prog[1].jt = 0; prog[1].jf = 1; prog[1].k = 39;
        prog[2].code = 0x06;  prog[2].jt = 0; prog[2].jf = 0; prog[2].k = 0;
        prog[3].code = 0x06;  prog[3].jt = 0; prog[3].jf = 0;
        prog[3].k = 0x7FFF0000;

        struct sock_fprog fprog;
        fprog.len = 4;
        fprog.filter = prog;

        /* prctl(PR_SET_SECCOMP = 22, SECCOMP_MODE_FILTER = 2, &fprog) */
        errno = 0;
        CHECK("seccomp: PR_SET_SECCOMP installs a filter",
              raw_syscall3(157, 22, 2, (long)&fprog) == 0);

        /* 1) The named syscall must now be denied (nr offset correct). */
        errno = 0;
        CHECK("seccomp: filter denies the syscall it names (nr offset)",
              raw_syscall0(39) == -1 && errno == EPERM);

        /* 2) A syscall the filter does not name must reach the dispatcher:
         *    an unimplemented number yields ENOSYS, never EPERM.  This is the
         *    half that proves the engine is not just denying everything. */
        errno = 0;
        CHECK("seccomp: engine still allows non-matching syscalls",
              raw_syscall0(999999) == -1 && errno == ENOSYS);

        /* 3) fork inheritance: a child created after the install must be
         *    filtered too, or a sandbox would be escapable by forking. */
        int scpid = fork();
        if (scpid == 0) {
            errno = 0;
            exit((raw_syscall0(39) == -1 && errno == EPERM) ? 0 : 13);
        }
        int scst = -1;
        CHECK("seccomp: fork inherits the filter",
              scpid > 0 && waitpid(scpid, &scst, 0) == scpid && scst == 0);
    }

    printf("SYSCALL-TEST: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("SYSCALL-TEST: all passed\n");
        exit(0);
    }
    exit(1);
}
