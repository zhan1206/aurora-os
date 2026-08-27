/*
 * libdyn.c — AuroraOS shared library for the dynamic-linking test
 * (built as libdyn.so, loaded at runtime by ld.so when dynhello runs).
 *
 * Deliberately self-contained: no libc, direct syscalls only.  The
 * functions below must be resolved through the PLT/GOT by ld.so —
 * nothing is linked statically into the test program.
 */
static long sys_write(int fd, const char *s, unsigned long n) {
    long r;
    __asm__ volatile ("syscall"
                      : "=a"(r)
                      : "a"(1), "D"((long)fd), "S"((long)s), "d"(n)
                      : "rcx", "r11", "memory");
    return r;
}

static unsigned long dyn_strlen(const char *s) {
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}

static const char g_version[] = "libdyn.so v1.0";

/* Exported: called by dynhello through the PLT (lazy binding). */
void dyn_greet(void) {
    const char *msg = "dynhello: dynamic link OK (libdyn.so)\n";
    sys_write(1, msg, dyn_strlen(msg));
}

/* Exported: hands a data pointer back to the caller (GLOB_DAT/PLT mix). */
void dyn_version(const char **out) {
    if (out) *out = g_version;
}
