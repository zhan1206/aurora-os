/*
 * user/ls.c - user-mode ls program.
 *
 * FIXED (v4.6.0): RPT-S14.3 - the old program called getdents() on fd 0
 * (the console) and read only 1024 bytes without looping, so it never
 * listed anything.  It now opens the directory (the cwd by default), loops
 * over getdents64 until EOF and parses the real linux_dirent64 records.
 * Also no longer includes ../userspace/libc.c.
 */
#include "../userspace/libc.h"

static int list_dir(const char *dir) {
    int fd = open(dir, O_RDONLY);
    if (fd < 0) {
        printf("ls: cannot open '%s' (errno %d)\n", dir, errno);
        return 1;
    }

    char buf[1024];
    int count = 0;
    for (;;) {
        ssize_t n = getdents((unsigned int)fd, buf, sizeof(buf));
        if (n < 0) {
            printf("ls: getdents failed (errno %d)\n", errno);
            close(fd);
            return 1;
        }
        if (n == 0) break;

        long pos = 0;
        while (pos < n) {
            struct dirent64 *d = (struct dirent64 *)(buf + pos);
            if (d->d_reclen < 20 || pos + d->d_reclen > n) break;
            const char *name = d->d_name;
            if (name[0] && !(name[0] == '.' && name[1] == '\0') &&
                !(name[0] == '.' && name[1] == '.' && name[2] == '\0')) {
                write(1, name, strlen(name));
                if (d->d_type == DT_DIR) write(1, "/", 1);
                write(1, "  ", 2);
                count++;
            }
            pos += d->d_reclen;
        }
    }
    close(fd);
    if (count > 0) write(1, "\n", 1);
    return 0;
}

int main(int argc, char **argv) {
    char path[256];
    const char *dir;

    if (argc > 1) {
        dir = argv[1];
        if (dir[0] == '/') {
            unsigned long i = 0;
            for (; dir[i] && i < sizeof(path) - 1; i++) path[i] = dir[i];
            path[i] = '\0';
        } else {
            if (getcwd(path, sizeof(path)) < 0) {
                path[0] = '/';
                path[1] = '\0';
            }
            unsigned long len = strlen(path);
            /* FIXED (v4.7.2): bounds-check BEFORE appending the separator.
             * With a 255-char cwd, path[len++] stored the '/' in the last
             * byte and left len == sizeof(path); the terminator write below
             * then landed one byte past the array (audit S-D8). */
            if (len > 0 && path[len - 1] != '/' && len + 1 < sizeof(path))
                path[len++] = '/';
            unsigned long i = 0;
            for (; dir[i] && len + i < sizeof(path) - 1; i++)
                path[len + i] = dir[i];
            path[len + i] = '\0';
        }
    } else {
        if (getcwd(path, sizeof(path)) < 0) {
            path[0] = '/';
            path[1] = '\0';
        }
    }

    return list_dir(path);
}
