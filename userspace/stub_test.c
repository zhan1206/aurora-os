/*
 * stub_test.c — regression test for the syscalls that used to be fakes.
 *
 * v4.7.7 replaced a list of "return 0 / return -ENOTCONN" stubs with real
 * implementations: sendfile, getpeername, arch_prctl, capget/capset,
 * getrusage, syslog, getgroups/setgroups, umask, getsid, setfsuid/setfsgid,
 * set_tid_address (exit side), ioctl(console), alarm, prctl and the
 * nice/setpriority family.  This program exercises each of them from ring 3
 * through the real SYSCALL path and checks observable behaviour, not just
 * the return code.
 *
 * Prints one line per check and a final "STUB-TEST: all passed".
 */
#include "libc.h"

/* ---- raw syscall helper (3 args is enough for every call below) ---- */
static long sc4(long n, long a, long b, long c, long d) {
    register long r10 __asm__("r10") = d;
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
                      : "rcx", "r11", "memory");
    if (ret < 0 && ret >= -4095) { errno = (int)-ret; return -1; }
    return ret;
}

static long sc3(long n, long a, long b, long c) {
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r11", "memory");
    if (ret < 0 && ret >= -4095) {
        errno = (int)-ret;
        return -1;
    }
    return ret;
}


#define SYS_write         1
#define SYS_open          2
#define SYS_close         3
#define SYS_lseek         8
#define SYS_mkdir        83
#define SYS_ioctl        16
#define SYS_alarm        37
#define SYS_sendfile     40
#define SYS_getpeername  52
#define SYS_getsockname  51
#define SYS_socketpair   53
#define SYS_getrusage    98
#define SYS_umask        95
#define SYS_syslog      103
#define SYS_getgroups   115
#define SYS_setgroups   116
#define SYS_getsid      124
#define SYS_capget      125
#define SYS_setpriority 141
#define SYS_getpriority 140
#define SYS_setfsuid    122
#define SYS_setfsgid    123
#define SYS_prctl       157
#define SYS_arch_prctl  158
#define SYS_set_tid_address 218
#define SYS_unlink       87
#define SYS_stat          4

#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003

/* libc.h exposes errno but not the E* constants. */
#define EPERM     1
#define ESRCH     3
#define EINVAL   22
#define ENOTSOCK 88
#define ENOTTY   25
#define ENOTSUP  95

#define O_RDONLY 0
#define O_WRONLY 1
#define O_CREAT  0100
#define O_TRUNC  01000

#define AF_UNIX 1
#define SOCK_STREAM 1

struct sockaddr_un_k {
    unsigned short sun_family;
    char sun_path[108];
};

struct rusage_k {
    long utime_s, utime_us, stime_s, stime_us;
    long rest[14];
};

struct cap_hdr_k { unsigned int version; int pid; };
struct cap_data_k { unsigned int eff[2], perm[2], inh[2]; };

struct termios_k {
    unsigned int c_iflag, c_oflag, c_cflag, c_lflag;
    unsigned char c_line;
    unsigned char c_cc[32];
};

static int g_pass, g_fail;

#define CHECK(name, cond) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", name); } \
    else { g_fail++; printf("  [FAIL] %s (errno=%d)\n", name, errno); } \
} while (0)

static void check_arch_prctl(void) {
    /* This kernel reserves %fs for its own stack canary and both GS MSRs for
     * per-CPU state, so user TLS bases cannot be programmed.  The syscall must
     * say so (ENOTSUP) instead of "succeeding" silently — that was the
     * v4.7.5 finding. */
    static unsigned long long tls_area[4];
    tls_area[0] = 0xFEEDFACE12345678ULL;

    long r = sc3(SYS_arch_prctl, ARCH_SET_FS, (long)tls_area, 0);
    CHECK("arch_prctl(SET_FS) reports ENOTSUP (was silent success)",
          r == -1 && errno == ENOTSUP);

    unsigned long long got = 0xAAAAAAAAAAAAAAAAULL;
    long g = sc3(SYS_arch_prctl, ARCH_GET_FS, (long)&got, 0);
    CHECK("arch_prctl(GET_FS) returns the kernel base (0)", g == 0 && got == 0);

    r = sc3(SYS_arch_prctl, 0xDEAD, 0, 0);
    CHECK("arch_prctl(bad code) is EINVAL", r == -1 && errno == EINVAL);
}

static void check_caps(void) {
    struct cap_hdr_k h = { 0x20080522u, 0 };
    struct cap_data_k d;
    long r = sc3(SYS_capget, (long)&h, (long)&d, 0);
    CHECK("capget reports VERSION_3 and succeeds", r == 0);
    if (r == 0) {
        /* Every task but init is created with no capabilities. */
        CHECK("capget returns a coherent capability set",
              (d.eff[0] & ~d.perm[0]) == 0 && (d.eff[1] & ~d.perm[1]) == 0);
    }

    /* Narrowing is allowed; widening must fail. */
    struct cap_data_k wide;
    wide.eff[0] = 0xFFFFFFFFu; wide.eff[1] = 0xFFFFFFFFu;
    wide.perm[0] = 0xFFFFFFFFu; wide.perm[1] = 0xFFFFFFFFu;
    wide.inh[0] = wide.inh[1] = 0;
    struct cap_hdr_k h2 = { 0x20080522u, 0 };
    r = sc3(SYS_capset, (long)&h2, (long)&wide, 0);
    CHECK("capset refuses to widen capabilities", r == -1);
}

static void check_rusage(void) {
    struct rusage_k ru;
    memset(&ru, 0xAA, sizeof(ru));
    long r = sc3(SYS_getrusage, 0, (long)&ru, 0);
    CHECK("getrusage succeeds", r == 0);
    /* The buffer must have been filled (0xAA sentinel gone from tv fields). */
    CHECK("getrusage fills the buffer", !(ru.utime_s == (long)0xAAAAAAAAAAAAAAAAULL &&
                                          ru.stime_s == (long)0xAAAAAAAAAAAAAAAAULL));
    CHECK("getrusage reports switches", ru.rest[13] >= 0); /* ru_nivcsw slot */
}

static void check_syslog(void) {
    static char buf[512];
    long r = sc3(SYS_syslog, 3, (long)buf, (long)sizeof(buf) - 1);
    CHECK("syslog(READ_ALL) returns data", r > 0);
    if (r > 0) {
        buf[r < 511 ? r : 511] = 0;
        int printable = 0, newlines = 0;
        for (long i = 0; i < r; i++) {
            if (buf[i] >= 32 && buf[i] < 127) printable++;
            if (buf[i] == '\n') newlines++;
        }
        printf("  syslog: %ld bytes, %d printable, %d newlines\n", r, printable, newlines);
        CHECK("syslog returns printable log lines", printable > 40 && newlines > 0);
    }
    long bad = sc3(SYS_syslog, 5, 0, 0);   /* CLEAR needs privilege */
    CHECK("syslog(CLEAR) is refused", bad == -1);
}

static void check_groups(void) {
    int list[4] = { 11, 22, 33, 44 };
    long r = sc3(SYS_setgroups, 3, (long)list, 0);
    CHECK("setgroups(3) succeeds as uid 0", r == 0);
    long n = sc3(SYS_getgroups, 0, 0, 0);
    CHECK("getgroups reports the count", n == 3);
    int out[4] = { 0, 0, 0, 0 };
    if (sc3(SYS_getgroups, 4, (long)out, 0) == 3) {
        CHECK("getgroups returns the stored list",
              out[0] == 11 && out[1] == 22 && out[2] == 33);
    } else {
        CHECK("getgroups returns the stored list", 0);
    }
    long small = sc3(SYS_getgroups, 1, (long)out, 0);
    CHECK("getgroups(size < count) is EINVAL", small == -1 && errno == EINVAL);
    (void)sc3(SYS_setgroups, 0, 0, 0);
}

static void check_umask(void) {
    long old = sc3(SYS_umask, 077, 0, 0);
    CHECK("umask returns the previous mask", old == 022);

    (void)sc3(SYS_unlink, (long)"/umask_probe", 0, 0);
    int fd = (int)sc3(SYS_open, (long)"/umask_probe",
                      O_WRONLY | O_CREAT | O_TRUNC, 0666);
    CHECK("open(O_CREAT) succeeds under umask", fd >= 0);
    if (fd >= 0) (void)sc3(SYS_close, fd, 0, 0);

    struct { unsigned long long a, b, c, d, e, f, g, h, i, j; } st;
    memset(&st, 0, sizeof(st));
    long sr = sc3(SYS_stat, (long)"/umask_probe", (long)&st, 0);
    CHECK("stat of the new file succeeds", sr == 0);
    /* st_mode is the 3rd 64-bit slot in this kernel's struct stat. */
    unsigned int mode = (unsigned int)(st.c & 07777u);
    printf("  stat mode = %d\n", (int)mode);
    CHECK("umask 077 produced mode 0600", mode == 0600);

    (void)sc3(SYS_mkdir, (long)"/umask_dir", 0777, 0);
    memset(&st, 0, sizeof(st));
    if (sc3(SYS_stat, (long)"/umask_dir", (long)&st, 0) == 0) {
        unsigned int dmode = (unsigned int)(st.c & 07777u);
        printf("  mkdir mode = %d\n", (int)dmode);
        CHECK("mkdir honours umask (0700)", dmode == 0700);
    } else {
        CHECK("mkdir honours umask (0700)", 0);
    }
    (void)sc3(SYS_umask, 022, 0, 0);
}

static void check_ids(void) {
    long sid = sc3(SYS_getsid, 0, 0, 0);
    CHECK("getsid(0) returns own session", sid == getpid() || sid > 0);
    long init_sid = sc3(SYS_getsid, 1, 0, 0);
    CHECK("getsid(1) returns init's session", init_sid == 1);
    long bad = sc3(SYS_getsid, 9999, 0, 0);
    CHECK("getsid(bad pid) is ESRCH", bad == -1 && errno == ESRCH);

    long prev_uid = sc3(SYS_setfsuid, 0, 0, 0);
    CHECK("setfsuid returns previous fsuid", prev_uid >= 0);
    long prev_gid = sc3(SYS_setfsgid, 0, 0, 0);
    CHECK("setfsgid returns previous fsgid", prev_gid >= 0);
    /* Selecting an id that is not real/effective/saved must be ignored. */
    long prev2 = sc3(SYS_setfsuid, 4242, 0, 0);
    CHECK("setfsuid ignores a foreign uid", prev2 == prev_uid);
}

static void check_sendfile(void) {
    const char *msg = "sendfile-payload-0123456789";
    int in = (int)sc3(SYS_open, (long)"/sf_in.txt",
                      O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (in < 0) { CHECK("sendfile setup", 0); return; }
    (void)sc3(SYS_write, in, (long)msg, 27);
    (void)sc3(SYS_close, in, 0, 0);

    in  = (int)sc3(SYS_open, (long)"/sf_in.txt", O_RDONLY, 0);
    int out = (int)sc3(SYS_open, (long)"/sf_out.txt",
                       O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK("sendfile fds open", in >= 0 && out >= 0);

    /* Control: a plain read/write through the same two fds must work, so a
     * failure below is specific to sendfile. */
    {
        char probe[8];
        long rn = sc3(SYS_read, in, (long)probe, 8);
        long wn = rn > 0 ? sc3(SYS_write, out, (long)probe, rn) : -1;
        printf("  control read=%ld write=%ld\n", rn, wn);
        (void)sc3(SYS_lseek, in, 0, 0);
        (void)sc3(SYS_lseek, out, 0, 0);
    }

    long copied = sc4(SYS_sendfile, out, in, 0 /* offset ptr */, 27);
    printf("  sendfile -> %ld (errno=%d)\n", copied, errno);
    CHECK("sendfile copies the payload (was EFAULT)", copied == 27);
    (void)sc3(SYS_close, out, 0, 0);
    (void)sc3(SYS_close, in, 0, 0);

    /* Verify the bytes actually landed in the destination. */
    out = (int)sc3(SYS_open, (long)"/sf_out.txt", O_RDONLY, 0);
    char buf[64];
    long n = out >= 0 ? sc3(SYS_read, out, (long)buf, 63) : -1;
    if (n == 27) {
        buf[27] = 0;
        int same = 1;
        for (int i = 0; i < 27; i++) if (buf[i] != msg[i]) { same = 0; break; }
        CHECK("sendfile destination holds the data", same);
    } else {
        CHECK("sendfile destination holds the data", 0);
    }
    if (out >= 0) (void)sc3(SYS_close, out, 0, 0);
    (void)sc3(SYS_unlink, (long)"/sf_in.txt", 0, 0);
    (void)sc3(SYS_unlink, (long)"/sf_out.txt", 0, 0);
}

static void check_peername(void) {
    int sv[2] = { -1, -1 };
    long r = sc4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, (long)sv);
    if (r < 0) { CHECK("socketpair for getpeername", 0); return; }

    struct sockaddr_un_k sa;
    int len = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    long pr = sc3(SYS_getpeername, sv[0], (long)&sa, (long)&len);
    CHECK("getpeername on a connected AF_UNIX pair succeeds (was ENOTCONN)",
          pr == 0 && sa.sun_family == AF_UNIX);

    (void)sc3(SYS_unlink, (long)"/gn_plain.txt", 0, 0);
    int pfd = (int)sc3(SYS_open, (long)"/gn_plain.txt",
                       O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (pfd >= 0) (void)sc3(SYS_close, pfd, 0, 0);
    int plain = (int)sc3(SYS_open, (long)"/gn_plain.txt", O_RDONLY, 0);
    long bad = plain >= 0 ? sc3(SYS_getpeername, plain, (long)&sa, (long)&len) : -2;
    CHECK("getpeername on a non-socket is ENOTSOCK", bad == -1 && errno == ENOTSOCK);
    if (plain >= 0) (void)sc3(SYS_close, plain, 0, 0);
}

static void check_ioctl(void) {
    struct termios_k t;
    memset(&t, 0, sizeof(t));
    int cfd = (int)sc3(SYS_open, (long)"/dev/console", 2 /* O_RDWR */, 0);
    printf("  /dev/console fd = %d\n", cfd);
    {
        struct termios_k t1;
        memset(&t1, 0, sizeof(t1));
        long r1 = sc3(SYS_ioctl, 1, 0x5401, (long)&t1);
        printf("  TCGETS on fd 1 -> %ld (errno=%d, cflag=%d)\n",
               r1, errno, (int)t1.c_cflag);
        if (cfd >= 0) {
            struct termios_k t2;
            memset(&t2, 0, sizeof(t2));
            long r2 = sc3(SYS_ioctl, cfd, 0x5401, (long)&t2);
            printf("  TCGETS on /dev/console -> %ld (errno=%d)\n", r2, errno);
        }
    }
    long r = sc3(SYS_ioctl, 1, 0x5401 /* TCGETS */, (long)&t);
    printf("  termios: iflag=%d oflag=%d cflag=%d lflag=%d\n",
           (int)t.c_iflag, (int)t.c_oflag, (int)t.c_cflag, (int)t.c_lflag);
    CHECK("ioctl(TCGETS) returns a termios", r == 0 && t.c_cflag != 0);
    CHECK("TCGETS reports ECHO enabled", (t.c_lflag & 0x8) != 0);

    long bad = sc3(SYS_ioctl, 1, 0x12345678, 0);
    CHECK("ioctl(unknown) is ENOTTY (was 0)", bad == -1 && errno == ENOTTY);
}

static void check_nice(void) {
    long cur = sc3(SYS_getpriority, 0, 0, 0);
    CHECK("getpriority returns a positive nice value", cur >= 1 && cur <= 40);

    long set = sc3(SYS_setpriority, 0, 0, 5);
    CHECK("setpriority(nice=5) succeeds", set == 0);
    long after = sc3(SYS_getpriority, 0, 0, 0);
    CHECK("setpriority sets the value (not adds)", after == 20 - 5);

    (void)sc3(SYS_setpriority, 0, 0, 0);
}

static void check_prctl_name(void) {
    char name[16];
    memset(name, 0, sizeof(name));
    const char *nm = "stubtester";
    long r = sc3(SYS_prctl, 15 /* PR_SET_NAME */, (long)nm, 0);
    CHECK("prctl(PR_SET_NAME) succeeds", r == 0);
    r = sc3(SYS_prctl, 16 /* PR_GET_NAME */, (long)name, 0);
    int same = 1;
    for (int i = 0; i < 10; i++) if (name[i] != nm[i]) { same = 0; break; }
    CHECK("prctl(PR_GET_NAME) round-trips", r == 0 && same);
}

static void check_alarm(void) {
    long prev = sc3(SYS_alarm, 2, 0, 0);
    CHECK("alarm(2) returns the previous remaining time", prev == 0);
    long prev2 = sc3(SYS_alarm, 0, 0, 0);
    CHECK("alarm(0) cancels and reports what was pending", prev2 >= 1 && prev2 <= 2);
}

static void check_tid_address(void) {
    int tid_word = 0x1234;
    long r = sc3(SYS_set_tid_address, (long)&tid_word, 0, 0);
    CHECK("set_tid_address returns the pid", r == getpid());
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("STUB-TEST: start (v4.7.7 fake-implementation regression)\n");

    check_arch_prctl();
    check_caps();
    check_rusage();
    check_syslog();
    check_groups();
    check_umask();
    check_ids();
    check_sendfile();
    check_peername();
    check_ioctl();
    check_nice();
    check_prctl_name();
    check_alarm();
    check_tid_address();

    printf("STUB-TEST: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) printf("STUB-TEST: all passed\n");
    return g_fail == 0 ? 0 : 1;
}
