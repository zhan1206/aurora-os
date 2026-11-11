/* FIXED (v4.4.3): P2-2.2 — Selftest result tracking header */
#ifndef SELFTEST_H
#define SELFTEST_H

struct selftest_result {
    char name[64];
    int passed;
};

void selftest_record_result(const char *name, int passed);
void selftest_get_summary(int *total, int *passed, int *failed);
const struct selftest_result *selftest_get_result(int index);
int selftest_get_result_count(void);

/*
 * FIXED (v4.7.9): shared PASS/FAIL recorder for test code that lives outside
 * selftest.c (e.g. the pixel-format and EFI-runtime self-tests added with
 * the v4.7.9 subsystem work).  Records the result, prints the same
 * "[PASS]"/"[FAIL]" line as the TEST_PASS/TEST_FAIL macros and returns the
 * condition so callers can count failures.
 */
int selftest_check(const char *name, int passed);

/*
 * Scale a stress loop for the boot environment.
 *
 * The full suite runs 100000-iteration churn loops (AF_UNIX socketpairs,
 * pipe create/destroy) to catch leaks that only show up at volume.  Under
 * TCG emulation those loops dominate the boot time (~10 minutes), which makes
 * graphical/CI verification impractical.  `stress=N` on the kernel command
 * line caps them at N iterations; the checks are still real, just smaller.
 * Without the option the historical full counts are used.
 */
int selftest_stress_count(int default_count);

#endif /* SELFTEST_H */