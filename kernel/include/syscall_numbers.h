/* FIXED (v4.4.2): BUILD-10 — syscall numbers header for selftest and user-mode */
#ifndef SYSCALL_NUMBERS_H
#define SYSCALL_NUMBERS_H

/* Syscall numbers */
#define SYS_read         0
#define SYS_write        1
#define SYS_open         2
#define SYS_close        3
#define SYS_stat         4
#define SYS_fstat        5
#define SYS_lstat        6
#define SYS_poll         7
#define SYS_lseek        8
#define SYS_mmap         9
#define SYS_mprotect     10
#define SYS_munmap       11
#define SYS_brk          12
#define SYS_rt_sigaction 13
#define SYS_rt_sigprocmask 14
#define SYS_rt_sigreturn 15
#define SYS_ioctl        16
#define SYS_pread64      17
#define SYS_pwrite64     18
#define SYS_readv        19
#define SYS_writev       20
#define SYS_access       21
#define SYS_pipe         22
#define SYS_select       23
#define SYS_sched_yield  24
#define SYS_mremap       25
#define SYS_msync        26
#define SYS_mincore      27
#define SYS_madvise      28
#define SYS_shmget       29
#define SYS_shmat        30
#define SYS_shmctl       31
#define SYS_dup          32
#define SYS_dup2         33
/*
 * FIXED (1.0): ABI-SPLIT — these two numbers are NOT Linux-compatible and
 * the header used to claim the Linux names anyway.
 *
 * Linux 34 = pause, 46 = sendmsg, 47 = recvmsg.  This kernel implements
 * nice at 34 and send/recv at 46/47 (kernel/syscall.h).  Declaring
 * SYS_pause/SYS_sendmsg/SYS_recvmsg here made a userspace call compile
 * cleanly and then land in a *different* syscall — pause() silently changed
 * scheduling priority.  The names are gone on purpose: calling one is now a
 * compile error instead of a silent semantic mismatch, and the numbers that
 * really exist are exported under their real names.
 */
#define SYS_nice         34
#define SYS_nanosleep    35
#define SYS_getitimer    36
#define SYS_alarm        37
#define SYS_setitimer    38
#define SYS_getpid       39
#define SYS_sendfile     40
#define SYS_socket       41
#define SYS_connect      42
#define SYS_accept       43
#define SYS_sendto       44
#define SYS_recvfrom     45
/*
 * FIXED (1.0): ABI-SPLIT — 46/47 are send(2)/recv(2) here, not the Linux
 * sendmsg/recvmsg.  See the note above SYS_nice.  There is no sendmsg or
 * recvmsg implementation in this kernel, so no number is exported for them.
 */
#define SYS_send         46
#define SYS_recv         47
#define SYS_shutdown     48
#define SYS_bind         49
#define SYS_listen       50
#define SYS_getsockname  51
#define SYS_getpeername  52
#define SYS_socketpair   53
#define SYS_setsockopt   54
#define SYS_getsockopt   55
#define SYS_clone        56
#define SYS_fork         57
#define SYS_vfork        58
#define SYS_execve       59
#define SYS_exit         60
#define SYS_wait4        61
#define SYS_kill         62
#define SYS_uname        63
#define SYS_semget       64
#define SYS_semop        65
#define SYS_semctl       66
#define SYS_shmdt        67
#define SYS_msgget       68
#define SYS_msgsnd       69
#define SYS_msgrcv       70
#define SYS_msgctl       71
#define SYS_fcntl        72
#define SYS_flock        73
#define SYS_fsync        74
#define SYS_fdatasync    75
#define SYS_truncate     76
#define SYS_ftruncate    77
#define SYS_getdents     78
#define SYS_getcwd       79
#define SYS_chdir        80
#define SYS_fchdir       81
#define SYS_rename       82
#define SYS_mkdir        83
#define SYS_rmdir        84
#define SYS_creat        85
#define SYS_link         86
#define SYS_unlink       87
#define SYS_symlink      88
#define SYS_readlink     89
#define SYS_chmod        90
#define SYS_fchmod       91
#define SYS_chown        92
#define SYS_fchown       93
#define SYS_lchown       94
#define SYS_umask        95
#define SYS_gettimeofday 96
#define SYS_getrlimit    97
#define SYS_getrusage    98
#define SYS_sysinfo      99
#define SYS_times        100
#define SYS_ptrace       101
#define SYS_getuid       102
#define SYS_syslog       103
#define SYS_getgid       104
#define SYS_setuid       105
#define SYS_setgid       106
#define SYS_geteuid      107
#define SYS_getegid      108
#define SYS_setpgid      109
#define SYS_getppid      110
#define SYS_getpgrp      111
#define SYS_setsid       112
#define SYS_setreuid     113
#define SYS_setregid     114
#define SYS_getgroups    115
#define SYS_setgroups    116
#define SYS_setresuid    117
#define SYS_getresuid    118
#define SYS_setresgid    119
#define SYS_getresgid    120
#define SYS_getpgid      121
#define SYS_setfsuid     122
#define SYS_setfsgid     123
#define SYS_getsid       124
#define SYS_capget       125
#define SYS_capset       126
#define SYS_sigaltstack  131
#define SYS_utime        132
#define SYS_mknod        133
#define SYS_personality  135
#define SYS_statfs       137
#define SYS_fstatfs      138
#define SYS_getpriority 140
#define SYS_setpriority 141
#define SYS_sched_setparam 142
#define SYS_sched_getparam 143
#define SYS_sched_setscheduler 144
#define SYS_sched_getscheduler 145
#define SYS_sched_get_priority_max 146
#define SYS_sched_get_priority_min 147
#define SYS_mlock        149
#define SYS_munlock      150
#define SYS_mlockall     151
#define SYS_munlockall   152
#define SYS_modify_ldt   154
#define SYS_prctl        157
#define SYS_arch_prctl   158
#define SYS_setrlimit    160
#define SYS_getdents64   217
#define SYS_set_tid_address 218
#define SYS_futex        202
#define SYS_sched_setaffinity 203
#define SYS_sched_getaffinity 204
#define SYS_clock_gettime 228
#define SYS_clock_getres 229
#define SYS_tgkill       234
/* FIXED (v4.5.0): ABI-COLLISION — Linux's openat is 257, but AuroraOS
 * assigns 257 to SYS_getenv (custom, see kernel/syscall.h).  Do NOT
 * define SYS_openat here: user code must use SYS_getenv for 257. */
#define SYS_getenv       257
/*
 * FIXED (1.0): ABI-SPLIT — every number the dispatcher actually implements
 * is now exported here under its real name.  These ten were reachable from
 * kernel code but had no userspace name at all, which is how the two headers
 * drifted apart without anyone noticing.
 */
#define SYS_sbrk         256
#define SYS_pipe2        293
#define SYS_prlimit64    302
#define SYS_name_to_handle_at 303
#define SYS_getcpu       309
#define SYS_getrandom    318
#define SYS_acpi_shutdown 319
#define SYS_acpi_reboot  320
#define SYS_membarrier   324
#define SYS_mkdirat      258
#define SYS_mknodat      259
#define SYS_fchownat     260
#define SYS_futimesat    261
#define SYS_newfstatat   262
#define SYS_unlinkat     263
#define SYS_renameat     264
#define SYS_linkat       265
#define SYS_symlinkat    266
#define SYS_readlinkat   267
#define SYS_fchmodat     268
#define SYS_faccessat    269
#define SYS_pselect6     270
#define SYS_ppoll        271
#define SYS_set_robust_list 273
#define SYS_get_robust_list 274
#define SYS_splice       275
#define SYS_tee          276
#define SYS_sync_file_range 277
#define SYS_vmsplice     278
#define SYS_move_pages   279
#define SYS_epoll_create 213
#define SYS_epoll_ctl    233
#define SYS_epoll_wait   232

/* FIXED (v4.7.2): SYS_getenv was defined twice in this header (257 above and
 * again here), which is a redefinition hazard for any future non-identical
 * value.  Only the custom setenv number is new here; getenv keeps its single
 * definition at the 257 slot (audit S-D14). */
#define SYS_setenv       325

/* L3: windowing syscalls for user-space applications (see kernel/include/gui.h).
 * 340..347 are outside every range used above. */
#define SYS_gui_create   340
#define SYS_gui_destroy  341
#define SYS_gui_map      342
#define SYS_gui_present  343
#define SYS_gui_poll     344
#define SYS_gui_text     345
#define SYS_gui_fill     346
#define SYS_gui_move     347

#endif /* SYSCALL_NUMBERS_H */