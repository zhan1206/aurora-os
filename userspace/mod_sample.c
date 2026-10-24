/*
 * userspace/mod_sample.c - RETIRED (v4.6.0, RPT-S14.5)
 *
 * This file was a stray, never-built copy of a kernel module living in the
 * user-space tree.  The README/docs referred to modules/mod_sample.c, which
 * never existed; this copy only created contradictory metadata macros next
 * to modules/mod_hello.c (the audit's S14.5 finding).
 *
 * The single canonical, actually-built kernel module sample is
 * modules/mod_hello.c: it defines the real .modinfo.version/author/desc/
 * license sections parsed by kernel/module.c and is built by
 * `make -C modules -f Makefile.template MODULE=mod_hello FORMAT=km`.
 *
 * Nothing includes or builds this file.  It is kept only as a pointer for
 * readers; build-docs owns the documentation update that removes the
 * obsolete `mod_sample` claim.
 */
