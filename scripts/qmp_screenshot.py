#!/usr/bin/env python3
"""Take a QEMU screendump through a QMP socket.

FIXED (v4.6.0): RPT-§16.1 — the composite QEMU action used to send QMP
JSON to an HMP monitor socket (``-monitor unix:...``), which is a protocol
mismatch: every command failed with a syntax error and no screenshot was
ever produced.  This helper speaks actual QMP: it reads the greeting,
enables capabilities, issues ``screendump`` and waits for the reply.

Usage:
    python3 scripts/qmp_screenshot.py <qmp-socket> <output.ppm>

Exit codes: 0 on success, 1 on protocol/timeout error.
"""

import json
import socket
import sys
import time


def qmp_command(stream, obj):
    stream.write((json.dumps(obj) + "\n").encode())
    stream.flush()
    while True:
        line = stream.readline()
        if not line:
            raise RuntimeError("QMP closed the connection")
        message = json.loads(line)
        if "return" in message or "error" in message:
            return message


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    sock_path, out_path = sys.argv[1], sys.argv[2]

    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(10)
    try:
        sock.connect(sock_path)
        stream = sock.makefile("rwb")
        greeting = stream.readline()
        if not greeting:
            raise RuntimeError("no QMP greeting")
        qmp_command(stream, {"execute": "qmp_capabilities"})
        reply = qmp_command(
            stream, {"execute": "screendump", "arguments": {"filename": out_path}})
        if "error" in reply:
            raise RuntimeError(reply["error"])
        # The reply is sent before the file is fully flushed by QEMU.
        time.sleep(0.5)
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"qmp_screenshot: {exc}", file=sys.stderr)
        return 1
    finally:
        sock.close()

    print(f"screendump written to {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
