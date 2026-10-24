#ifndef PIT_H
#define PIT_H

#include <stdint.h>

int pit_init(uint32_t freq_hz);

/* FIXED (v4.6.0): RPT-§15.4 — actual programmed tick rate; perf uses it
 * for ticks->nanoseconds conversion instead of assuming 100 Hz. */
uint32_t pit_get_freq(void);

#endif
