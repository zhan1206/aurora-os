#!/usr/bin/env python3
"""
embed_binary.py - Embed binary files into kernel C source (v4.5.1 rewrite).

Deterministically regenerates kernel/embedded_files.c from one or more
binaries.  Each input becomes a `static const unsigned char <name>_data[]`
array, and embed_init() registers every file in ramfs at boot time.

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
        '#include "include/log.h"\n'
        '#include <stddef.h>\n'
        '#include <stdint.h>\n'
        'extern int ramfs_add_file_data(const char *name, const void *data, size_t size);\n'
    )

    arrays = []
    calls = []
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

        calls.append(
            '    ramfs_add_file_data("/%s", %s_data, sizeof(%s_data));\n'
            % (name, varname, varname))
        calls.append(
            '    log_printf(2, "Embedded file /%s into ramfs '
            '(size=%d)\\n", "%s", (int)sizeof(%s_data));\n'
            % (name, len(data), name, varname))

    body = (header
            + ''.join(arrays)
            + '\nvoid embed_init(void) {\n'
            + ''.join(calls)
            + '}\n')

    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write(body)

    print('Wrote %s (%d embedded file(s))' % (out, len(inputs)))

if __name__ == '__main__':
    main()
