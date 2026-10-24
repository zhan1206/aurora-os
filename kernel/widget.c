/*
 * widget.c - REMOVED dead widget toolkit
 *
 * FIXED (v4.6.0): RPT-§12.2 — this file implemented widgets (label/button/
 * input) on top of the dead parallel window system in compositor.c.  No
 * code in the tree created or rendered a widget, and its text rendering was
 * an unimplemented approximation.  The live GUI stack is drm.c / drm.h;
 * this dead duplicate is intentionally gone.  See .review/FIX-drivers.md.
 *
 * This translation unit is deliberately reduced to a single declaration so
 * it stays a valid ISO C translation unit until the build system drops it
 * from the kernel source list.
 */
typedef int auroraos_removed_widget_marker;
