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

#endif /* SELFTEST_H */