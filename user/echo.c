/*
 * user/echo.c - user-mode echo program.
 *
 * FIXED (v4.6.0): RPT-S14.3 - included ../userspace/libc.c directly and
 * relied on the broken _start argv ABI.  It now links the shared libc and
 * prints its arguments separated by single spaces (the argument vector is
 * real after the naked _start fix).
 */
#include "../userspace/libc.h"

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (i > 1) write(1, " ", 1);
        write(1, argv[i], strlen(argv[i]));
    }
    write(1, "\n", 1);
    return 0;
}
