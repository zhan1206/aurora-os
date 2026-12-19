/*
 * rtc.c - CMOS Real-Time Clock driver
 *
 * Reads time from the CMOS RTC via I/O ports 0x70 (index) and 0x71 (data).
 * Handles BCD-to-binary conversion and waits for RTC update completion.
 *
 * RTC register map:
 *   0x00 - Seconds
 *   0x02 - Minutes
 *   0x04 - Hours
 *   0x07 - Day of month
 *   0x08 - Month
 *   0x09 - Year (last two digits)
 *   0x0A - Status Register A
 *   0x0B - Status Register B
 */
#include "rtc.h"
#include "efi_runtime.h"   /* FIXED (v4.7.9): UEFI runtime time source */
#include "include/portio.h"
#include "include/log.h"
#include "include/kstdio.h"
#include "include/pit.h"   /* FIXED (v4.11.0): P2-50 — real tick rate */
#include <stdint.h>

/* RTC I/O ports */
#define RTC_INDEX  0x70
#define RTC_DATA   0x71

/* Status Register B flags */
#define RTC_B_24H  0x02    /* 24-hour mode */
#define RTC_B_BIN  0x04    /* Binary mode (vs BCD) */

/* Uptime tracking — incremented by PIT interrupt */
static volatile uint64_t g_uptime_seconds = 0;
/* Sub-second phase (0..tick_hz-1) for gettimeofday's tv_usec; the tick rate
 * is pit_get_freq(), not a hardcoded 100 Hz (FIXED (v4.11.0): P2-50). */
static volatile uint32_t g_tick_phase = 0;

/*
 * FIXED (v4.7.2): the wall clock was computed as "current RTC + uptime".
 * rtc_read_time() reads the CMOS *now*, so the uptime was added to a value
 * that already contained it: the clock ran at double speed and drifted from
 * the real time by exactly the boot uptime (audit D-3 measured 98 s after
 * 98 s of uptime).  The RTC is now sampled once at init and the wall clock
 * is boot_epoch + uptime.
 */
static uint64_t g_boot_epoch = 0;
static int      g_boot_epoch_valid = 0;

/* RTC update flag */
static int g_rtc_ready = 0;

/* Check if RTC is currently updating */
static int rtc_is_updating(void) {
    outb(RTC_INDEX, 0x0A);
    return (inb(RTC_DATA) & 0x80) ? 1 : 0;
}

/* Read a CMOS register */
static uint8_t rtc_read_reg(uint8_t reg) {
    outb(RTC_INDEX, reg);
    return inb(RTC_DATA);
}

/* Convert BCD to binary */
static uint8_t bcd_to_bin(uint8_t bcd) {
    return (bcd & 0x0F) + ((bcd >> 4) * 10);
}

/*
 * FIXED (v4.7.9): seconds since the Unix epoch from calendar fields.
 * Shared by the CMOS path and the new UEFI-runtime path so both sources
 * produce the same time base (the duplicated date math in rtc_init() and
 * rtc_get_timeval() was also folded into this helper).
 * Callers pass a validated date (month 1..12).
 */
static uint64_t rtc_epoch_from_ymd(uint16_t year, uint8_t month, uint8_t day,
                                   uint8_t hour, uint8_t minute,
                                   uint8_t second) {
    uint64_t days = 0;
    for (uint16_t y = 1970; y < year; y++) {
        days += 365;
        if ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) days++;
    }
    static const uint16_t month_days[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    days += month_days[month - 1];
    if (month > 2 &&
        ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0)))
        days++;
    days += (day > 0) ? (uint64_t)(day - 1) : 0;
    return days * 86400 + (uint64_t)hour * 3600 +
           (uint64_t)minute * 60 + (uint64_t)second;
}

void rtc_init(void) {
    /* Read Status Register B to determine format */
    uint8_t status_b = rtc_read_reg(0x0B);
    int is_binary = (status_b & RTC_B_BIN) ? 1 : 0;
    int is_24h = (status_b & RTC_B_24H) ? 1 : 0;

    log_printf(LOG_LEVEL_INFO, "rtc: CMOS RTC detected (%s, %s)\n",
               is_24h ? "24h" : "12h",
               is_binary ? "binary" : "BCD");

    g_rtc_ready = 1;

    /*
     * FIXED (v4.7.9): prefer the firmware's own clock when the EFI loader
     * handed over UEFI Runtime Services.  GetTime() reads the platform clock
     * the firmware itself maintains, unaffected by CMOS BCD/12-hour register
     * quirks, and it is the only wall-clock source that is guaranteed to be
     * initialised on firmware without a PC-compatible RTC.  The CMOS path
     * below remains the fallback for the Multiboot boot path (runtime
     * services absent) and for firmware that rejects GetTime().
     */
    int time_base_set = 0;
    {
        efi_time_t et;
        if (efi_runtime_get_time(&et) == 0 && efi_runtime_time_valid(&et)) {
            g_boot_epoch = rtc_epoch_from_ymd(et.year, et.month, et.day,
                                              et.hour, et.minute, et.second);
            g_boot_epoch_valid = 1;
            time_base_set = 1;
            log_printf(LOG_LEVEL_INFO,
                       "rtc: time source = UEFI runtime services "
                       "(%04u-%02u-%02u %02u:%02u:%02u, epoch %llu)\n",
                       (unsigned)et.year, (unsigned)et.month, (unsigned)et.day,
                       (unsigned)et.hour, (unsigned)et.minute,
                       (unsigned)et.second,
                       (unsigned long long)g_boot_epoch);
        }
    }

    /*
     * Cache the boot epoch now: every later wall-clock query is
     * boot_epoch + uptime, so the CMOS is never polled per call (which was
     * also a slow, interrupt-racy path inside gettimeofday).
     */
    if (!time_base_set) {
        struct rtc_time tm;
        if (rtc_read_time(&tm) == 0 && tm.month >= 1 && tm.month <= 12) {
            g_boot_epoch = rtc_epoch_from_ymd(tm.year, tm.month, tm.day,
                                              tm.hour, tm.minute, tm.second);
            g_boot_epoch_valid = 1;
            log_printf(LOG_LEVEL_INFO,
                       "rtc: time source = CMOS RTC "
                       "(boot epoch cached: %llu)\n",
                       (unsigned long long)g_boot_epoch);
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "rtc: time source = none (UEFI GetTime and CMOS read "
                       "both failed)\n");
        }
    }
}

int rtc_read_time(struct rtc_time *tm) {
    if (!tm || !g_rtc_ready) return -1;

    /* Read the registers again if an update started in between: CMOS
     * registers can be torn while UIP is set.  FIXED (v4.6.0): RPT-§11.3 */
    uint8_t second = 0, minute = 0, hour = 0, day = 0, month = 0, year = 0;
    uint8_t century = 0;
    uint8_t status_b = 0;
    uint8_t prev[7] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    int stable = 0;

    for (int attempt = 0; attempt < 4 && !stable; attempt++) {
        /* Wait until RTC is not in the middle of an update */
        int timeout = 10000;
        while (rtc_is_updating() && --timeout > 0) {
            asm volatile ("pause" ::: "memory");
        }
        if (timeout <= 0) return -1;

        /* Read Status Register B to determine format */
        status_b = rtc_read_reg(0x0B);

        uint8_t cur[7];
        cur[0] = rtc_read_reg(0x00);  /* seconds */
        cur[1] = rtc_read_reg(0x02);  /* minutes */
        cur[2] = rtc_read_reg(0x04);  /* hours   */
        cur[3] = rtc_read_reg(0x07);  /* day     */
        cur[4] = rtc_read_reg(0x08);  /* month   */
        cur[5] = rtc_read_reg(0x09);  /* year    */
        /* FIXED (v4.15.0): P3-16 — century register (ACPI/IBM PC spec
         * defines it at 0x32 when present). */
        cur[6] = rtc_read_reg(0x32);  /* century */

        stable = 1;
        for (int i = 0; i < 7; i++) {
            if (cur[i] != prev[i]) { stable = 0; break; }
        }
        for (int i = 0; i < 7; i++) prev[i] = cur[i];

        if (stable) {
            second = cur[0]; minute = cur[1]; hour = cur[2];
            day = cur[3]; month = cur[4]; year = cur[5];
            century = cur[6];
        }
    }
    if (!stable) return -1;

    int is_binary = (status_b & RTC_B_BIN) ? 1 : 0;
    int is_24h    = (status_b & RTC_B_24H) ? 1 : 0;

    /*
     * FIXED (v4.6.0): RPT-§11.3 — in 12-hour mode the hour register has
     * the PM flag in bit 7, which the old code fed straight into the
     * BCD conversion (e.g. 0x81 -> 81 instead of 21:xx).  Strip the flag
     * first, convert, then fold it back in.
     */
    int pm = 0;
    if (!is_24h) {
        pm = (hour & 0x80) ? 1 : 0;
        hour &= 0x7F;
    }

    /* Convert BCD to binary if needed */
    if (!is_binary) {
        second = bcd_to_bin(second);
        minute = bcd_to_bin(minute);
        hour   = bcd_to_bin(hour);
        day    = bcd_to_bin(day);
        month  = bcd_to_bin(month);
        year   = bcd_to_bin(year);
        century = bcd_to_bin(century);
    }

    if (!is_24h) {
        hour = (uint8_t)(hour % 12);
        if (pm) hour = (uint8_t)(hour + 12);
    }

    /*
     * FIXED (v4.6.0): RPT-§11.3 — validate every field before it is used
     * as an index (rtc_get_timeval indexed month_days[] with month-1, and
     * a corrupted month of 0 or 13 read outside the array).
     */
    if (second > 59 || minute > 59 || hour > 23 ||
        day < 1 || day > 31 || month < 1 || month > 12) {
        log_printf(LOG_LEVEL_WARN,
                   "rtc: implausible time %u-%u-%u %u:%u:%u\n",
                   (unsigned)year, (unsigned)month, (unsigned)day,
                   (unsigned)hour, (unsigned)minute, (unsigned)second);
        return -1;
    }

    /* Fill output structure */
    tm->second = second;
    tm->minute = minute;
    tm->hour   = hour;
    tm->day    = day;
    tm->month  = month;
    /*
     * FIXED (v4.15.0): P3-16 — use the century register when it holds a
     * plausible value (19..29); otherwise keep the historical 2000+ default.
     * The old hard-coded +2000 would make the wall clock wrong by 100 years
     * once the RTC rolls to 2100 on firmware that does expose the century
     * byte (ACPI also defines a FADT century index; 0x32 is the common one).
     */
    if (century >= 19 && century <= 29)
        tm->year = (uint16_t)(century * 100 + year);
    else
        tm->year = (uint16_t)(year + 2000);

    return 0;
}


uint64_t rtc_get_uptime_seconds(void) {
    return g_uptime_seconds;
}

/*
 * Tick -> microsecond conversion helper.
 *
 * FIXED (v4.11.0): P2-50 — the tick rate used to be hardcoded to 100 Hz
 * (both the second boundary here and the "phase * 10000" conversions
 * below).  pit_init() programs the real rate and pit_get_freq() is the
 * system's single source of truth for it (perf.c already asks it), so a
 * PIT re-tuned to e.g. 250 Hz no longer makes the wall clock run at 2.5x
 * speed.  g_tick_phase counts 0..hz-1 within the current second.
 */
static uint32_t rtc_tick_hz(void) {
    uint32_t hz = pit_get_freq();
    return (hz == 0) ? 100U : hz;
}

static uint64_t rtc_usec_from_phase(void) {
    uint32_t hz = rtc_tick_hz();
    uint64_t usec = (uint64_t)g_tick_phase * 1000000ULL / (uint64_t)hz;
    return (usec > 999999ULL) ? 999999ULL : usec;
}

/* Called from PIT tick handler to increment uptime counter */
void rtc_tick_update(void) {
    /* FIXED (v4.11.0): P2-50 — a full second is rtc_tick_hz() ticks, not a
     * hardcoded 100. */
    uint32_t hz = rtc_tick_hz();
    static uint32_t tick_counter = 0;
    /* Bug #38: use atomic increment to avoid race condition on SMP */
    uint32_t new_tick = __sync_add_and_fetch(&tick_counter, 1);
    if (new_tick >= hz) {
        /* Only the caller that crosses the threshold resets the counter;
         * a second caller that raced past the boundary must not add another
         * second.  The remaining ticks carry over as the new phase. */
        if (__sync_bool_compare_and_swap(&tick_counter, new_tick, 0)) {
            g_uptime_seconds++;
            new_tick = 0;
        } else {
            /* Somebody else already reset it: re-base against the counter. */
            new_tick = __sync_add_and_fetch(&tick_counter, 0);
            if (new_tick > hz) new_tick = hz - 1U;
        }
    }
    g_tick_phase = new_tick;   /* for tv_usec, scaled by rtc_tick_hz() */
}

/* ================================================================
 * rtc_format_time: Format current time as "HH:MM"
 *
 * Used by shell's lock/login screens to avoid duplicate formatting
 * code. Uses stack buffer and itoa for efficient conversion.
 * ================================================================ */
int rtc_format_time(char *buf, size_t bufsize) {
    if (!buf || bufsize < 6) return -1;
    struct rtc_time tm;
    if (rtc_read_time(&tm) != 0) return -1;

    int n = 0;
    if (tm.hour < 10) buf[n++] = '0';
    n += itoa(tm.hour, buf + n, bufsize - (size_t)n);
    buf[n++] = ':';
    if (tm.minute < 10) buf[n++] = '0';
    n += itoa(tm.minute, buf + n, bufsize - (size_t)n);
    buf[n] = '\0';
    return 0;
}

/* ================================================================
 * rtc_format_date: Format current date as "YYYY-MM-DD  DayOfWeek"
 *
 * Uses Zeller's formula for day-of-week calculation.
 * Day names: Sun, Mon, Tue, Wed, Thu, Fri, Sat.
 * ================================================================ */
int rtc_format_date(char *buf, size_t bufsize) {
    if (!buf || bufsize < 32) return -1;
    struct rtc_time tm;
    if (rtc_read_time(&tm) != 0) return -1;

    const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

    /* Zeller's formula for day of week */
    int m = tm.month, y = tm.year;
    if (m < 3) { m += 12; y -= 1; }
    int k = y % 100, j = y / 100;
    int dow = (tm.day + (13 * (m + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;
    if (dow < 0) dow += 7;
    /* Zeller's rule: 0 = Saturday, 1 = Sunday, ... 6 = Friday.
     * FIXED (v4.6.0): RPT-§11.3 — Sunday-based index is (dow + 6) % 7;
     * the old (dow + 1) % 7 shifted every day of the week by two. */
    int dow_idx = (dow + 6) % 7;

    int n = 0;
    n += itoa(tm.year, buf + n, bufsize - (size_t)n);
    buf[n++] = '-';
    if (tm.month < 10) buf[n++] = '0';
    n += itoa(tm.month, buf + n, bufsize - (size_t)n);
    buf[n++] = '-';
    if (tm.day < 10) buf[n++] = '0';
    n += itoa(tm.day, buf + n, bufsize - (size_t)n);
    buf[n++] = ' ';
    buf[n++] = ' ';
    for (int i = 0; i < 3 && days[dow_idx][i]; i++) buf[n++] = days[dow_idx][i];
    buf[n] = '\0';
    return 0;
}

/* ================================================================
 * rtc_get_timeval: Get time as seconds + microseconds for gettimeofday
 *
 * Approximates the current time from the RTC and uptime counter.
 * The RTC provides the base time at boot, and we add the uptime.
 * ================================================================ */
void rtc_get_timeval(uint64_t *tv_sec, uint64_t *tv_usec) {
    if (!tv_sec || !tv_usec) return;

    if (g_boot_epoch_valid) {
        *tv_sec  = g_boot_epoch + g_uptime_seconds;
        *tv_usec = rtc_usec_from_phase();   /* FIXED (v4.11.0): P2-50 */
        if (*tv_usec > 999999ULL) *tv_usec = 999999ULL;
        return;
    }

    /* No cached epoch (RTC absent): fall back to uptime only, and read the
     * RTC once as a last resort WITHOUT adding uptime to it. */
    *tv_usec = rtc_usec_from_phase();       /* FIXED (v4.11.0): P2-50 */
    struct rtc_time tm;
    if (g_rtc_ready && rtc_read_time(&tm) == 0 &&
        tm.month >= 1 && tm.month <= 12) {
        /* FIXED (v4.7.9): shared epoch helper instead of a third copy of
         * the date math. */
        *tv_sec = rtc_epoch_from_ymd(tm.year, tm.month, tm.day,
                                     tm.hour, tm.minute, tm.second);
        return;
    }
    *tv_sec = g_uptime_seconds;
}
