/*
 * gdt.h - obsolete location, kept as a forwarder
 *
 * FIXED (v4.6.0): RPT-§8.3 (Low) — two gdt.h headers existed, this empty
 * one and kernel/include/gdt.h (the real declarations).  Nothing included
 * this file, but a quoted #include "gdt.h" from a file in kernel/ would
 * have resolved to it and silently found nothing.  It now forwards to the
 * real header so the old name keeps working.
 */
#include "include/gdt.h"
