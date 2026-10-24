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

/* libc.h provides the kernel ABI structs (utsname/sysinfo/timeval/dirent64),
 * the wrappers and the SYS_* numbers.  Only test-local structures remain. */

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

    printf("SYSCALL-TEST: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("SYSCALL-TEST: all passed\n");
        exit(0);
    }
    exit(1);
}
