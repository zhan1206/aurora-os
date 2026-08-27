/*
 * dynhello.c — dynamically linked test program (P0-6 runtime proof).
 *
 * Built as a PIE with -Wl,--dynamic-linker=/ld.so and DT_NEEDED
 * libdyn.so.  The kernel reads the PT_INTERP segment, loads /ld.so as
 * the interpreter, applies its relocations and jumps to ld.so's
 * _start; ld.so then maps libdyn.so, relocates both images, lazily
 * binds dyn_greet on first call, and finally jumps to this _start.
 *
 * Nothing here is statically resolved: without /ld.so or /libdyn.so
 * this program cannot run at all.
 */
extern void dyn_greet(void);
extern void dyn_version(const char **out);

static long sys_write(int fd, const char *s, unsigned long n) {
    long r;
    __asm__ volatile ("syscall"
                      : "=a"(r)
                      : "a"(1), "D"((long)fd), "S"((long)s), "d"(n)
                      : "rcx", "r11", "memory");
    return r;
}

static void sys_exit(int code) {
    __asm__ volatile ("syscall"
                      : : "a"(60), "D"((long)code)
                      : "rcx", "r11", "memory");
    for (;;) { }   /* unreachable */
}

static unsigned long dyn_strlen(const char *s) {
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}

void _start(void) {
    const char *ver = "(null)";

    dyn_greet();            /* PLT call #1 — lazily bound by ld.so */
    dyn_greet();            /* PLT call #2 — already bound path */
    dyn_version(&ver);      /* out-parameter through a resolved symbol */

    const char *msg = "dynhello: linked against ";
    sys_write(1, msg, dyn_strlen(msg));
    sys_write(1, ver, dyn_strlen(ver));
    sys_write(1, "\n", 1);

    sys_exit(0);
}
