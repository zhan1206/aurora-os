/*
 * hello.c - minimal AuroraOS user program.
 *
 * FIXED (v4.6.0): RPT-S14.3 - the old comment claimed this links the
 * kernel's printf(); it has always linked userspace/libc.c's user-mode
 * printf().  Say what is true and include the public libc header instead of
 * hand-written externs.
 */
#include "libc.h"

int main(void) {
    printf("Hello from userspace!\n");
    return 0;
}
