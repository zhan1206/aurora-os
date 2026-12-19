#ifndef SHELL_H
#define SHELL_H

/*
 * FIXED (v4.14.0): P0-3 — the login name is a real credential boundary.
 * These are the only two accounts the kernel shell login accepts; they are
 * the single source of truth for the identity the session runs under.
 * guest is deliberately non-privileged (uid/gid 1000, no capabilities);
 * root is uid/gid 0.  sh_spawn()'s children inherit the session identity
 * through create_user_task_from_entry().
 */
#define SHELL_UID_ROOT   0u
#define SHELL_GID_ROOT   0u
#define SHELL_UID_GUEST  1000u
#define SHELL_GID_GUEST  1000u

void shell_main(void);

/* Session identity queries (kernel-internal; read-only). */
unsigned int shell_session_uid(void);
unsigned int shell_session_gid(void);

/*
 * Kernel-internal selftest hook: run one command line through the real
 * kernel-shell pipeline engine under the named login session ("guest" or
 * "root").  Applies the same credential switch and root_only table as an
 * interactive session and restores the previous session name before
 * returning.  Not reachable from user space (it is not a syscall).
 * Returns run_pipeline()'s result (0 = success, -1 = failure).
 */
int shell_exec_as(const char *user, const char *line);

/*
 * Kernel-internal selftest hook: spawn @path as the named session without
 * waiting and return the child's pid via *pid_out.  The child has the
 * session's credentials (create_user_task_from_entry() copied them before
 * publication); the caller is responsible for waitpid().  Returns 0 on
 * success, -1 on failure.
 */
int shell_spawn_as(const char *user, const char *path, int *pid_out);

#endif
