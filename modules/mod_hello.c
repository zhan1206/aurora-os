/*
 * mod_hello.c - real, loadable AuroraOS kernel module (.km sample)
 *
 * FIXED (v4.6.0): RPT-S14.5 - the metadata macros were redefined as empty
 * no-ops, so the loader could not find a single .modinfo section; the file
 * was also compiled as a bare object with no module API header.  It now
 * includes <module.h> and the MODULE_* macros emit the exact section names
 * the kernel loader parses:
 *     .modinfo.version  (struct module_version: u16 major/minor/patch)
 *     .modinfo.author   (NUL-terminated string)
 *     .modinfo.desc     (NUL-terminated string)
 *     .modinfo.license  (NUL-terminated string)
 *
 * The version major must match the running kernel's major version
 * (module_version_check()): 4.6.0 is the AuroraOS v4.6 series.
 *
 * Build:  make -f ../modules/Makefile.template MODULE=mod_hello FORMAT=km
 * Load:   mod load /mod_hello.km
 */
#include "module.h"

/* Metadata parsed by kernel/module.c (RPT-S14.5). */
MODULE_VERSION(4, 6, 0);
MODULE_AUTHOR("AuroraOS Contributors");
MODULE_DESCRIPTION("Hello World kernel module demonstrating the .km format");
MODULE_LICENSE("MIT");

/* Kernel version this module was compiled against (informational). */
#ifndef KERNEL_VERSION_MAJOR
#define KERNEL_VERSION_MAJOR 4
#endif
#ifndef KERNEL_VERSION_MINOR
#define KERNEL_VERSION_MINOR 6
#endif
#ifndef KERNEL_VERSION_PATCH
#define KERNEL_VERSION_PATCH 0
#endif

/* External kernel symbols - resolved by the module loader. */
extern void console_write(const char *s);
extern void console_putc(char c);
extern void log_printf(int level, const char *fmt, ...);

/* Module state */
static unsigned int greet_count = 0;

/* Print an unsigned value in decimal through console_putc(). */
static void print_uint(unsigned int v) {
    char buf[12];
    int n = 0;
    if (v == 0) {
        console_putc('0');
        return;
    }
    while (v > 0 && n < (int)sizeof(buf)) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) console_putc(buf[--n]);
}

/*
 * init: Module constructor, called by the kernel when the module is loaded.
 */
void init(void) {
    console_write("[mod_hello] init: Hello from the .km kernel module!\n");
    console_write("[mod_hello] Kernel version: v");
    print_uint((unsigned int)KERNEL_VERSION_MAJOR);
    console_putc('.');
    print_uint((unsigned int)KERNEL_VERSION_MINOR);
    console_putc('.');
    print_uint((unsigned int)KERNEL_VERSION_PATCH);
    console_write("\n");
    log_printf(2, "mod_hello: loaded (v4.6.0, MIT License)\n");
    greet_count = 0;
}

/*
 * exit: Module destructor, called by the kernel when the module is unloaded.
 */
void exit(void) {
    console_write("[mod_hello] exit: Module unloaded after ");
    print_uint(greet_count);
    console_write(" greets. Goodbye!\n");
    log_printf(2, "mod_hello: unloaded\n");
}

/*
 * greet: Public function that can be called by other modules.
 */
void greet(const char *from) {
    greet_count++;
    console_write("[mod_hello] Greeting #");
    print_uint(greet_count);
    console_write(" from ");
    if (from && *from) {
        console_write(from);
    } else {
        console_write("unknown");
    }
    console_write("!\n");
}
