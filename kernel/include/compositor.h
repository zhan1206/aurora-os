/*
 * compositor.h - REMOVED dead parallel window-system interface
 *
 * FIXED (v4.6.0): RPT-§12.2 — the declarations in this header described a
 * second window system (struct window / compositor_* / wm_*) that had no
 * callers.  The live GUI API is drm.h (drm_window_*, drm_compositor_*).
 * The duplicate was deleted so the tree has exactly one window system and
 * one clipping discipline.  See .review/FIX-drivers.md.
 */
#ifndef COMPOSITOR_H
#define COMPOSITOR_H

/* Intentionally empty: the dead window-system API was removed. */

#endif /* COMPOSITOR_H */
