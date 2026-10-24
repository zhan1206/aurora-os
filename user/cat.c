/*
 * user/cat.c - user-mode cat program.
 *
 * FIXED (v4.6.0): RPT-S14.3 - included ../userspace/libc.c directly (every
 * symbol was duplicated in this translation unit) and used raw syscall
 * numbers; it now includes the public libc header and uses the typed
 * wrappers.  The old argv handling was also broken because libc's _start
 * never passed a real argv (fixed in libc.c with a naked entry).
 */
#include "../userspace/libc.h"

static int cat_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("cat: cannot open '%s' (errno %d)\n", path, errno);
        return 1;
    }
    char buf[512];
    ssize_t n;
    int rc = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(1, buf + off, (unsigned long)(n - off));
            if (w <= 0) { rc = 1; break; }
            off += w;
        }
        if (rc) break;
    }
    if (n < 0) rc = 1;
    close(fd);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        /* POSIX: no operand reads standard input. */
        char buf[512];
        ssize_t n;
        while ((n = read(0, buf, sizeof(buf))) > 0)
            write(1, buf, (unsigned long)n);
        return 0;
    }

    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (cat_file(argv[i]) != 0) rc = 1;
    }
    return rc;
}
