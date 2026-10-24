/*
 * compositor.c - REMOVED dead parallel window system
 *
 * FIXED (v4.6.0): RPT-§12.2 — this file used to implement a second,
 * completely independent window system (fb_fill_rect + struct window +
 * wm_* wrappers) that no code in the tree ever called.  It duplicated the
 * live GUI stack in drm.c but followed the opposite discipline (it clipped
 * correctly while the live primitives did not), so the repository carried
 * two contradictory implementations of the same concept.  The live system
 * is drm.c / drm.h (drm_window_*, drm_compositor_*, DRM framebuffers); the
 * dead duplicate is intentionally gone.  See .review/FIX-drivers.md.
 *
 * This translation unit is deliberately reduced to a single declaration so
 * it stays a valid ISO C translation unit until the build system drops it
 * from the kernel source list.
 */
typedef int auroraos_removed_compositor_marker;
