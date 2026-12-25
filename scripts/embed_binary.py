#!/usr/bin/env python3
"""
embed_binary.py - Embed binary files into kernel C source (v4.5.1 rewrite).

Deterministically regenerates kernel/embedded_files.c from one or more
binaries.  Each input becomes a `static const unsigned char <name>_data[]`
array; embed_init() registers every file in the root ramfs at boot time and
embed_lookup() (kernel/include/embed.h) exposes the same image bytes to
kernel code that needs to inspect an embedded artifact directly (the S4
module-signing self-test checks the signed .ko on any boot path).

Usage:
    python3 scripts/embed_binary.py userspace/hello userspace/shell \
        kernel/embedded_files.c

The previous version appended to an existing file in binary mode (which
broke str writes) and could duplicate arrays / registration calls when
run repeatedly.  This version always rebuilds the whole file, so running
it any number of times is idempotent.

This is a fully self-written build tool for AuroraOS.
"""
import sys
import os

def main():
    if len(sys.argv) < 4:
        print("Usage: embed_binary.py <input-binary> [<input-binary> ...] "
              "<output-c-path>")
        sys.exit(2)

    inputs = sys.argv[1:-1]
    out = sys.argv[-1]

    header = (
        '#include "embed.h"\n'
        '#include "include/log.h"\n'
        '#include <stddef.h>\n'
        '#include <stdint.h>\n'
        '#include <string.h>\n'
        'extern int ramfs_add_file_data(const char *name, const void *data, size_t size);\n'
    )

    arrays = []
    calls = []
    lookups = []
    for inp in inputs:
        with open(inp, 'rb') as f:
            data = f.read()
        name = os.path.basename(inp)
        varname = name.replace('.', '_')

        lines = ['\nstatic const unsigned char %s_data[] = {' % varname]
        for i, b in enumerate(data):
            if i % 12 == 0:
                lines.append('\n    ')
            lines.append('0x%02x, ' % b)
        lines.append('\n};\n')
        arrays.append(''.join(lines))

        # FIXED (v4.15.1): P3-12 — only log success when the file really
        # landed in the root ramfs.  On a disk root (ext2/fat32/squashfs)
        # ramfs_add_file_data() fails for every entry; the old unconditional
        # "into ramfs" line claimed a success that never happened.
        calls.append(
            '    if (ramfs_add_file_data("/%s", %s_data, sizeof(%s_data)) == 0) {\n'
            '        log_printf(2, "Embedded file /%s into ramfs '
            '(size=%%d)\\n", "%s", (int)sizeof(%s_data));\n'
            '    } else {\n'
            '        log_printf(1, "Embedded file /%s NOT installed: root is not '
            'ramfs (size=%%d)\\n", "%s", (int)sizeof(%s_data));\n'
            '    }\n'
            % (name, varname, varname, name, name, varname, name, name, varname))

        lookups.append(
            '    if (strcmp(path, "/%s") == 0) {\n'
            '        if (data) *data = %s_data;\n'
            '        if (size) *size = sizeof(%s_data);\n'
            '        return 0;\n'
            '    }\n'
            % (name, varname, varname))

    body = (header
            + ''.join(arrays)
            + '\nvoid embed_init(void) {\n'
            + ''.join(calls)
            + '}\n'
            + '\n'
            + '/*\n'
            + ' * embed_lookup: access an embedded file image directly (see\n'
            + ' * kernel/include/embed.h).  Generated from the same input list\n'
            + ' * as embed_init(), so the two can never disagree.\n'
            + ' */\n'
            + 'int embed_lookup(const char *path, const void **data, size_t *size) {\n'
            + '    if (!path) return -1;\n'
            + ''.join(lookups)
            + '    return -1;\n'
            + '}\n')

    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write(body)

    print('Wrote %s (%d embedded file(s))' % (out, len(inputs)))

if __name__ == '__main__':
    main()
