/*
 * version.h - AuroraOS version management
 *
 * Provides version information for the kernel and build system.
 * Version format: MAJOR.MINOR.PATCH
 *
 * The build system auto-generates BUILD_DATE and GIT_HASH from
 * the build environment. If not available, defaults are used.
 */
#ifndef VERSION_H
#define VERSION_H

#define AURORAOS_MAJOR      4
#define AURORAOS_MINOR      5
#define AURORAOS_PATCH      1

/* FIXED (v4.5.1): P4-VERSION — the working tree carries v4.5.1 fix
 * annotations (P0-GDT-USER, P0-SYSRET-SWAP, P0-IRQ-STACK, P0-6 ld.so
 * chain, P1-MUNMAP/MSYNC, P3-22/23/24 ...) but still reported v4.5.0
 * in the boot banner and uname. */
#define AURORAOS_VERSION    "AuroraOS v4.5.1"

/* These are set by the Makefile via -D flags */
#ifndef BUILD_DATE
#define BUILD_DATE          __DATE__
#endif

#ifndef GIT_HASH
#define GIT_HASH            "unknown"
#endif

#ifndef BUILD_TYPE
#define BUILD_TYPE          "release"
#endif

/* FIXED (v4.4.1): BUILD-09 — Reproducible build via SOURCE_DATE_EPOCH */
/* FIXED (v4.5.1): P4-VERSION — guard every BUILD_DATE/BUILD_TIME define
 * with #ifndef: the Makefile already injects -DBUILD_DATE=... and the
 * unguarded redefinition produced a warning on every build. */
#ifdef BUILD_EPOCH
  /* Deterministic build: use the provided epoch */
  #ifndef BUILD_DATE
    #define BUILD_DATE        __DATE__
  #endif
  #ifndef BUILD_TIME
    #define BUILD_TIME        __TIME__
  #endif
  #define BUILD_EPOCH_VAL     BUILD_EPOCH
#else
  /* Normal build: use compiler date/time */
  #ifndef BUILD_DATE
    #define BUILD_DATE        __DATE__
  #endif
  #ifndef BUILD_TIME
    #define BUILD_TIME        __TIME__
  #endif
  #define BUILD_EPOCH_VAL     0
#endif

/* Full version string for display */
#define AURORAOS_FULL_VERSION   AURORAOS_VERSION " (" BUILD_TYPE ", " BUILD_DATE ")"

/* GitHub repository URL for update checks */
#define AURORAOS_REPO_URL       "https://github.com/zhan1206/aurora-os"
#define AURORAOS_REPO_API       "https://api.github.com/repos/zhan1206/aurora-os/releases/latest"

#endif /* VERSION_H */