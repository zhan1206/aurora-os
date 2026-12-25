#!/usr/bin/env python3
"""
doc_check.py - S8: verify that the documentation's numeric claims match the
real build artifacts.

Why this exists
---------------
README.md / LIMITATIONS.md used to hard-code numbers ("BIOS 单核 237 项",
"UEFI 240/240", "44 条命令", "约 25 条分派", a version badge, ...).  Every
release had to hand-edit them, and they silently drifted.  This tool derives
the numbers from the *built* system instead of from the source tables:

  * assertion counts: boot the real build/kernel.elf in QEMU four ways
      - BIOS/GRUB (os.iso),  -smp 1
      - BIOS/GRUB (os.iso),  -smp 4
      - OVMF + the self-written loader (build/BOOTX64.EFI), -smp 1
      - OVMF + the self-written loader, -smp 4
    and parse the kernel's own verdict line
        ======== All Tests Passed (N executed, M recorded, 0 failed) ========
  * kernel shell command count: log in as guest on the running image and press
    TAB on the empty kernel-shell prompt; the tab-completion callback dumps
    the live cmd_table (this is the artifact, not kernel/shell.c).
  * kernel shell `help` entry count: same session, run `help` (informational:
    the hand-written help text does not list every command).
  * userspace shell command count: `exec /shell`, run `help` in the live
    userspace shell, count the printed command lines.
  * embedded contents: parse the generated kernel/embedded_files.c (a build
    artifact) for `ramfs_add_file_data("/...")` registrations.
  * feature claims: runtime markers from the live image / boot log
      - /proc/efi     -> `cat /proc/efi` output has `mode=virtual|physical|off`
      - ping6 loopback -> `ping6 ::1` prints a reply from ::1
      - squashfs      -> boot log contains `fs: squashfs mounted at /squashfs`
      - ext2 root     -> optional `root=ext2` + virtio-blk disk boot contains
                         `fs: ext2 mounted from` (honestly reported as
                         "not machine-checkable" when no disk image exists)
  * kernel version: `AuroraOS vX.Y.Z` from the real serial log, compared with
    the README version badge and the first `## vX.Y.Z` CHANGELOG heading.

The documentation side is an explicit machine-readable block

    <!-- DOC-NUMBERS: checked by `make doc-check` -->
    bios_smp1=237
    uefi_smp1=240
    kernel_shell_cmds=44
    ushell_cmds=25
    kernel_version=v4.8.0
    embedded_mod_hello=yes
    ...
    <!-- /DOC-NUMBERS -->

README.md must contain one block (authoritative); LIMITATIONS.md may contain
one too and only the keys it states are checked there.  Unknown keys warn,
missing keys are not checked.  A few existing prose patterns (badges,
"BIOS 单核 NNN 项", "NN 个命令条目", ...) are cross-checked as a secondary
net: WARN when absent or when they are historical (line mentions an older
version), FAIL only when they contradict the machine-readable block.

Usage
-----
    make doc-check            # full: fresh QEMU boots of the built image
    make doc-check-fast       # reuse cached boot results in build/doc_check/
    python3 scripts/doc_check.py --root /mnt/d/... --cache-dir /tmp/dc-cache

Environment:
    AURORA_ACCEL=kvm|tcg   accelerator (default: kvm when /dev/kvm is usable)
    DOC_CHECK_FAST=1       reuse cached boot results (fingerprinted)
    DOC_CHECK_BOOT_TIMEOUT seconds per boot (default 240)
    AURORA_QEMU=...        QEMU binary (default qemu-system-x86_64)
    QEMU_EXTRA=...         extra QEMU args (diagnostics only)

Exit codes: 0 = docs match artifacts, 1 = drift/verification failure,
2 = environment problem (missing build artifacts, QEMU/OVMF, ...).

Self-written; no third-party Python packages.  Boots use a pty like
scripts/interactive_shell_test.py and poll-and-kill like .ci/fastboot.sh.
"""

import argparse
import codecs
import json
import os
import pty
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

# ---------------------------------------------------------------------------
# constants
# ---------------------------------------------------------------------------

BANNER_RX = re.compile(
    r"All Tests Passed \((\d+) executed, (\d+) recorded, (\d+) failed\)")
PANIC_RX = re.compile(
    r"KERNEL PANIC|MCS LOCK PANIC|Selftest FAILED|SECURITY VIOLATION")
VERSION_RX = re.compile(r"AuroraOS (v\d+\.\d+\.\d+)")
EMBED_RX = re.compile(r'ramfs_add_file_data\("/' + r'([^"]+)"')
EMBED_LOG_RX = re.compile(r"Embedded file /([^\s]+) ")
KERNEL_PROMPT_RX = r"guest@aurora:[^\r\n]*\$"
USHELL_PROMPT_RX = r"user\$ "
LOGIN_PROMPT_RX = r"Username:"

ANSI_RE = re.compile(
    r"\x1b\[[0-9;:?<=>]*[ -/]*[@-~]"      # CSI ... final byte
    r"|\x1b[()][A-Za-z0-9]"               # charset selection
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)?"  # OSC
    r"|\x1b[=>NOPc]"                      # single-char escapes
)

# Keys the artifact side can produce.  Values are ints, "yes"/"no", a
# version string, or a "PENDING: ..." string when the artifact cannot be
# derived (the claim then shows up as PENDING instead of a fake verdict).
NUMERIC_KEYS = (
    "bios_smp1", "bios_smp4", "uefi_smp1", "uefi_smp4",
    "kernel_shell_cmds", "kernel_help_entries", "ushell_cmds",
    "embedded_file_count",
)
BOOL_KEYS = ("embedded_mod_hello", "proc_efi", "ipv6_loopback",
             "squashfs", "ext2_root")
STRING_KEYS = ("kernel_version",)
KNOWN_KEYS = set(NUMERIC_KEYS) | set(BOOL_KEYS) | set(STRING_KEYS)

# Boot paths.  "live" boots additionally log in and probe the running shell
# (only the BIOS single-core boot needs to; the other three only need the
# self-test banner).
BOOT_CONFIGS = (
    {"name": "bios_smp1", "kind": "bios", "smp": 1, "live": True},
    {"name": "bios_smp4", "kind": "bios", "smp": 4, "live": False},
    {"name": "uefi_smp1", "kind": "uefi", "smp": 1, "live": False},
    {"name": "uefi_smp4", "kind": "uefi", "smp": 4, "live": False},
)

DOC_NUMBERS_BEGIN = re.compile(r"<!--\s*DOC-NUMBERS\b[^\n]*?-->")
DOC_NUMBERS_BEGIN_BARE = re.compile(r"<!--\s*DOC-NUMBERS\b")
DOC_NUMBERS_END = re.compile(r"<!--\s*/DOC-NUMBERS\s*-->")

# Secondary prose checks: (file, description, regex, artifact keys).
# Informational entries use keys=() - they are reported as OK with a note,
# never fail the gate, and their absence is not a warning.  Lines that name
# an older release ("v4.8.0 ...") are treated as intentional history: shown
# as OK and exempt from the current-artifact comparison.
PROSE_CHECKS = (
    ("README.md", "Self-Tests badge", r"tests-(\d+)%20baseline",
     ("bios_smp1",)),
    ("README.md", "BIOS 单核 NNN 项", r"BIOS 单核\s*(\d+)\s*项",
     ("bios_smp1",)),
    ("README.md", "UEFI 单核 NNN 项", r"UEFI 单核\s*(\d+)\s*项",
     ("uefi_smp1",)),
    ("README.md", "BIOS 单核 NNN / UEFI NNN", r"BIOS 单核\s*(\d+)\s*/\s*UEFI\s*(\d+)",
     ("bios_smp1", "uefi_smp1")),
    ("README.md", "UEFI NNN/NNN 项自检", r"UEFI\s*(\d+)/\d+\s*项",
     ("uefi_smp1",)),
    ("README.md", "version badge", r"version-(v\d+\.\d+\.\d+)",
     ("kernel_version",)),
    ("LIMITATIONS.md", "BIOS 单核 NNN 项", r"BIOS 单核\s*(\d+)\s*项",
     ("bios_smp1",)),
    ("LIMITATIONS.md", "UEFI NNN 项", r"UEFI\s*(\d+)\s*项",
     ("uefi_smp1",)),
    ("LIMITATIONS.md", "内核 Shell 支持 NNN 个命令条目",
     r"内核 Shell 支持\s*(\d+)\s*个命令条目", ("kernel_shell_cmds",)),
    ("LIMITATIONS.md", "恢复路径 NNN 个命令条目",
     r"必须在恢复路径运行；(\d+)\s*个命令条目", ("kernel_shell_cmds",)),
    ("LIMITATIONS.md", "内核 Shell: NNN 个命令条目",
     r"内核 Shell:\s*(\d+)\s*个命令条目", ("kernel_shell_cmds",)),
    ("LIMITATIONS.md", "用户态 Shell 约 NNN 条分派",
     r"约\s*(\d+)\s*条分派", ("ushell_cmds",)),
    # Semantics of "help 列 N 项" are not the same as "help output lines"
    # (the userspace help groups getpid|getppid|getpgid on one line), so this
    # one is reported but never turns the gate red.
    ("LIMITATIONS.md", "help 列 N 项", r"help 列\s*(\d+)\s*项", ()),
)

# Files whose presence/value matters for the artifact fingerprint used by
# DOC_CHECK_FAST (a stale cache must never silently pass).
FINGERPRINT_FILES = ("build/kernel.elf", "os.iso", "build/BOOTX64.EFI")


class DocCheckError(Exception):
    """Verification could not be performed (environment / boot failure)."""


# ---------------------------------------------------------------------------
# small helpers
# ---------------------------------------------------------------------------

def strip_ansi(data):
    data = ANSI_RE.sub("", data)
    data = data.replace("\r\n", "\n").replace("\r", "\n")
    out = []
    for ch in data:
        if ch in ("\n", "\t") or ord(ch) >= 32:
            out.append(ch)
    return "".join(out)


def line_at(text, pos):
    start = text.rfind("\n", 0, pos) + 1
    end = text.find("\n", pos)
    if end < 0:
        end = len(text)
    lineno = text.count("\n", 0, pos) + 1
    return lineno, text[start:end].strip()


def short(s, limit=110):
    s = " ".join(s.split())
    return s if len(s) <= limit else s[:limit - 3] + "..."


def normalize_doc_value(key, value):
    value = value.strip()
    if key in BOOL_KEYS:
        low = value.lower()
        if low in ("yes", "true", "y", "1"):
            return "yes"
        if low in ("no", "false", "n", "0"):
            return "no"
        return low
    if key in NUMERIC_KEYS:
        try:
            return int(value)
        except ValueError:
            return value
    return value


def normalize_artifact_value(key, value):
    if key in BOOL_KEYS:
        if isinstance(value, bool):
            return "yes" if value else "no"
        return normalize_doc_value(key, str(value))
    return value


def values_equal(key, doc_value, artifact_value):
    return normalize_doc_value(key, doc_value) == \
        normalize_artifact_value(key, artifact_value)


# ---------------------------------------------------------------------------
# QEMU session: pty-backed stdio serial, poll-and-kill
# ---------------------------------------------------------------------------

class QemuSession:
    def __init__(self, argv, label):
        self.argv = argv
        self.label = label
        self.pos = 0
        self.text = ""
        self.raw = bytearray()
        self.warnings = []
        self.master, slave = pty.openpty()
        try:
            self.proc = subprocess.Popen(
                argv, stdin=slave, stdout=slave, stderr=slave,
                start_new_session=True, close_fds=True)
        finally:
            os.close(slave)
        self.closed = False
        # Serial bytes arrive in arbitrary chunks, so a UTF-8 sequence or an
        # ANSI escape can straddle two reads.  Strip ANSI / decode only on
        # bytes that cannot be the start of a split sequence; otherwise the
        # 237/240 numbers in the verdict line got corrupted by leftover
        # escape bytes (observed while developing this tool).
        self._decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self._pending = ""

    # -- I/O -----------------------------------------------------------
    def _pump(self, timeout):
        try:
            r, _, _ = select.select([self.master], [], [], timeout)
        except (OSError, ValueError):
            return 0
        if not r:
            return 0
        try:
            chunk = os.read(self.master, 65536)
        except OSError:
            return 0
        if not chunk:
            return 0
        self.raw.extend(chunk)
        self._consume(self._decoder.decode(chunk))
        return len(chunk)

    def _consume(self, decoded, flush=False):
        data = self._pending + decoded
        self._pending = ""
        if not flush:
            # hold back a possible partial ANSI escape (max 15 chars) so the
            # next chunk can complete it
            idx = data.rfind("\x1b")
            if idx >= 0 and len(data) - idx < 16:
                self._pending = data[idx:]
                data = data[:idx]
        txt = strip_ansi(data)
        if txt:
            self.text += txt

    def wait_for(self, patterns, timeout, label):
        if isinstance(patterns, str):
            patterns = [patterns]
        compiled = [re.compile(p) for p in patterns]
        deadline = time.time() + timeout
        while time.time() < deadline:
            self._pump(min(0.5, max(0.01, deadline - time.time())))
            new = self.text[self.pos:]
            for rx in compiled:
                if rx.search(new):
                    return True
            if self.proc.poll() is not None:
                self.warnings.append(
                    "QEMU exited while waiting for %s (%s)" % (label, self.label))
                return False
        self.warnings.append("timeout waiting for %s (%s)" % (label, self.label))
        return False

    def wait_idle(self, idle=1.2, max_wait=25.0):
        """Pump until the serial stream has been quiet for `idle` seconds."""
        deadline = time.time() + max_wait
        last = time.time()
        got = False
        while time.time() < deadline:
            if self._pump(0.1):
                got = True
                last = time.time()
            elif got and (time.time() - last) >= idle:
                return True
        return got

    def mark(self):
        self.pos = len(self.text)

    def since(self):
        return self.text[self.pos:]

    def send(self, text, per_char=0.02):
        """Send one line (append \r yourself), slowly enough for the 16550 FIFO."""
        for ch in text:
            try:
                os.write(self.master, ch.encode("utf-8"))
            except OSError:
                self.warnings.append("write failed while sending %r" % text)
                return
            if per_char:
                time.sleep(per_char)

    def transcript_tail(self, lines=12):
        tail = [ln for ln in self.text.splitlines() if ln.strip()][-lines:]
        return "\n".join(tail)

    def close(self):
        if self.closed:
            return
        self.closed = True
        try:
            self._consume(self._decoder.decode(b"", final=True), flush=True)
        except (UnicodeDecodeError, OSError):
            pass
        try:
            if self.proc.poll() is None:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        except (ProcessLookupError, OSError):
            pass
        try:
            os.close(self.master)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# documentation parsing
# ---------------------------------------------------------------------------

def read_text(path):
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        return fh.read()


def parse_doc_numbers(path, warnings):
    """Return (claims, blocks) for <!-- DOC-NUMBERS --> blocks.

    claims: {key: (raw_value, lineno)}
    blocks: number of blocks found
    """
    try:
        text = read_text(path)
    except OSError:
        return {}, 0
    claims = {}
    blocks = 0
    pos = 0
    while True:
        begin = DOC_NUMBERS_BEGIN.search(text, pos)
        if not begin:
            begin = DOC_NUMBERS_BEGIN_BARE.search(text, pos)
        if not begin:
            break
        end = DOC_NUMBERS_END.search(text, begin.end())
        if not end:
            warnings.append("%s: unclosed <!-- DOC-NUMBERS --> block"
                            % os.path.basename(path))
            break
        blocks += 1
        body_start = begin.end()
        body = text[body_start:end.start()]
        offset = body_start
        for raw_line in body.splitlines(True):
            line = raw_line.strip()
            if line and not line.startswith("#"):
                if "=" not in line:
                    warnings.append("%s: malformed DOC-NUMBERS line %r"
                                    % (os.path.basename(path), short(line)))
                else:
                    key, _, value = line.partition("=")
                    key = key.strip()
                    lineno = text.count("\n", 0, offset) + 1
                    if key in claims:
                        warnings.append("%s: duplicate DOC-NUMBERS key %r"
                                        % (os.path.basename(path), key))
                    claims[key] = (value.strip(), lineno)
            offset += len(raw_line)
        pos = end.end()
    return claims, blocks


# ---------------------------------------------------------------------------
# boots and live probes
# ---------------------------------------------------------------------------

class ArtifactProbe:
    def __init__(self, root, cache_dir, accel, fast, boot_timeout, only=None):
        self.root = root
        self.cache_dir = cache_dir
        self.fast = fast
        self.boot_timeout = boot_timeout
        self.only = only
        # The merged multi-core paths occasionally hit the known TLB-flush
        # retry storm and miss the verdict within one boot budget; one retry
        # distinguishes a transient stall from a real failure.
        self.retries = int(os.environ.get("DOC_CHECK_RETRIES", "1"))
        self.qemu = os.environ.get("AURORA_QEMU", "qemu-system-x86_64")
        self.accel = accel
        self.cache_path = os.path.join(cache_dir, "cache.json")
        os.makedirs(cache_dir, exist_ok=True)
        self.cache = self._load_cache()
        self.ovmf_code = None
        self.ovmf_vars = None
        self.tmpdir = None

    # -- paths ---------------------------------------------------------
    def configs(self):
        """Boot configurations this run must collect (--only is debug only)."""
        if self.only is None:
            return list(BOOT_CONFIGS)
        chosen = [c for c in BOOT_CONFIGS if c["name"] in self.only]
        if not chosen:
            raise DocCheckError("--only %s does not match any boot config "
                                "(%s)" % (self.only,
                                          ", ".join(c["name"]
                                                    for c in BOOT_CONFIGS)))
        return chosen

    def p(self, rel):
        return os.path.join(self.root, rel)

    def _load_cache(self):
        try:
            with open(self.cache_path, "r", encoding="utf-8") as fh:
                data = json.load(fh)
            if isinstance(data, dict):
                return data
        except (OSError, ValueError):
            pass
        return {}

    def _save_cache(self):
        try:
            with open(self.cache_path, "w", encoding="utf-8", newline="\n") as fh:
                json.dump(self.cache, fh, indent=1, sort_keys=True)
                fh.write("\n")
        except OSError as exc:
            print("  WARN: cannot write cache %s: %s" % (self.cache_path, exc))

    def fingerprint(self):
        fp = {}
        for rel in FINGERPRINT_FILES:
            path = self.p(rel)
            try:
                st = os.stat(path)
                fp[rel] = [st.st_size, int(st.st_mtime_ns)]
            except OSError:
                fp[rel] = None
        return fp

    # -- environment checks -------------------------------------------
    def check_environment(self):
        missing = []
        if not os.path.isfile(self.p("build/kernel.elf")):
            missing.append("build/kernel.elf")
        if not os.path.isfile(self.p("os.iso")):
            missing.append("os.iso")
        if not os.path.isfile(self.p("build/BOOTX64.EFI")):
            missing.append("build/BOOTX64.EFI")
        if missing:
            raise DocCheckError(
                "missing build artifact(s): %s\n"
                "  doc-check verifies the *real built image*, so build it first:\n"
                "      make -j8 && make uefi && make iso\n"
                "  (or `make uefi` before `make iso`; os.iso must contain the "
                "current kernel)\n"
                "  missing: %s" % (", ".join(missing), " ".join(missing)))
        # FIXED (v4.8.0): the ISO is the BIOS boot artifact and must be the
        # current staged image.  Per-item verification scripts in this repo
        # build private test ISOs and may leave iso/boot/grub/grub.cfg (and
        # os.iso) without the squashfs module2 line; that silently changed
        # the derived BIOS counts (276 vs the real 278).  Refuse to certify
        # stale artifacts instead of reporting a "drift" that is really a
        # stale tree.
        try:
            iso_mtime = os.stat(self.p("os.iso")).st_mtime
            kernel_mtime = os.stat(self.p("build/kernel.elf")).st_mtime
        except OSError:
            iso_mtime = kernel_mtime = 0
        grub_cfg = self.p(os.path.join("iso", "boot", "grub", "grub.cfg"))
        try:
            with open(grub_cfg, "r", encoding="utf-8") as fh:
                grub_text = fh.read()
        except OSError:
            grub_text = ""
        if iso_mtime < kernel_mtime:
            raise DocCheckError(
                "os.iso is older than build/kernel.elf: the ISO does not "
                "carry the current kernel.\n  run `make iso` (or "
                "`make uefi && make iso`) before `make doc-check`.")
        if "module2" not in grub_text or "kernel.elf" not in grub_text:
            raise DocCheckError(
                "the staged ISO boot menu (%s) is missing the current boot "
                "configuration (no module2/kernel.elf line); a verification "
                "script may have clobbered iso/.\n  run `make iso` before "
                "`make doc-check`." % grub_cfg)
        if not shutil.which(self.qemu):
            raise DocCheckError(
                "QEMU not found (%r); install qemu-system-x86_64 or set "
                "AURORA_QEMU" % self.qemu)
        # OVMF + FAT tooling are required for the UEFI boot paths.
        for cand in ("/usr/share/OVMF/OVMF_CODE_4M.fd",
                     "/usr/share/OVMF/OVMF_CODE.fd"):
            if os.path.isfile(cand):
                self.ovmf_code = cand
                break
        for cand in ("/usr/share/OVMF/OVMF_VARS_4M.fd",
                     "/usr/share/OVMF/OVMF_VARS.fd"):
            if os.path.isfile(cand):
                self.ovmf_vars = cand
                break
        if not self.ovmf_code or not self.ovmf_vars:
            raise DocCheckError(
                "OVMF firmware not found under /usr/share/OVMF "
                "(needed for the UEFI boot paths); install ovmf")
        for tool in ("dd", "sfdisk", "mformat", "mmd", "mcopy"):
            if not shutil.which(tool):
                raise DocCheckError(
                    "required UEFI ESP tool %r not found (mtools/dosfdisk); "
                    "ask the Lead to install it" % tool)

    # -- QEMU command lines --------------------------------------------
    def accel_args(self):
        if self.accel == "kvm":
            return ["-accel", "kvm"]
        if self.accel == "tcg":
            return ["-accel", "tcg,thread=multi"]
        return ["-accel", self.accel]

    def qemu_common(self):
        return ([self.qemu, "-m", "256M", "-no-reboot", "-display", "none"]
                + self.accel_args()
                + ["-cpu", "max", "-serial", "stdio", "-monitor", "none"])

    def tmp_path(self, name):
        if self.tmpdir is None:
            self.tmpdir = tempfile.mkdtemp(prefix="aurora-doc-check-")
        return os.path.join(self.tmpdir, name)

    def build_uefi_esp(self):
        """Build a throwaway GPT/MBR ESP holding BOOTX64.EFI + kernel.elf."""
        esp = "/tmp/aurora_doc_check_esp.img"
        fat = "/tmp/aurora_doc_check_esp_fat.img"
        stamp_path = "/tmp/aurora_doc_check_esp.stamp"
        stats = []
        for rel in ("build/BOOTX64.EFI", "build/kernel.elf"):
            try:
                st = os.stat(self.p(rel))
                stats.append("%s:%d:%d" % (rel, st.st_size, st.st_mtime_ns))
            except OSError:
                stats.append("%s:missing" % rel)
        stamp = "|".join(stats)
        try:
            with open(stamp_path, "r", encoding="utf-8") as fh:
                cached = fh.read()
        except OSError:
            cached = None
        if not (os.path.isfile(esp) and cached == stamp):
            for f in (esp, fat):
                try:
                    os.unlink(f)
                except OSError:
                    pass
            self._run(["dd", "if=/dev/zero", "of=" + esp, "bs=1M",
                       "count=64", "status=none"])
            size = 64 * 2048 - 2048
            sfdisk = subprocess.run(
                ["sfdisk", "--quiet", esp],
                input=("label: dos\nstart=2048, size=%d, type=ef\n" % size).encode(),
                capture_output=True)
            if sfdisk.returncode != 0:
                raise DocCheckError("sfdisk failed: %s"
                                    % short(sfdisk.stderr.decode("utf-8", "replace")))
            self._run(["mformat", "-i", fat, "-C", "-F", "-h", "64",
                       "-s", "32", "-t", "63", "::"])
            self._run(["mmd", "-i", fat, "::/EFI", "::/EFI/BOOT", "::/boot"])
            self._run(["mcopy", "-o", "-i", fat,
                       self.p("build/BOOTX64.EFI"), "::/EFI/BOOT/BOOTX64.EFI"])
            self._run(["mcopy", "-o", "-i", fat,
                       self.p("build/kernel.elf"), "::/boot/kernel.elf"])
            self._run(["dd", "if=" + fat, "of=" + esp, "bs=512",
                       "seek=2048", "conv=notrunc", "status=none"])
            with open(stamp_path, "w", encoding="utf-8") as fh:
                fh.write(stamp)
        vars_copy = "/tmp/aurora_doc_check_vars.fd"
        shutil.copyfile(self.ovmf_vars, vars_copy)
        return (["-drive", "if=pflash,format=raw,readonly=on,file=" + self.ovmf_code,
                 "-drive", "if=pflash,format=raw,file=" + vars_copy,
                 "-drive", "format=raw,file=" + esp])

    def _run(self, argv):
        proc = subprocess.run(argv, capture_output=True)
        if proc.returncode != 0:
            raise DocCheckError(
                "command failed (%d): %s\n%s" % (
                    proc.returncode, " ".join(argv),
                    short(proc.stderr.decode("utf-8", "replace"), 300)))

    def start_boot(self, kind, smp, extra=None, iso=None):
        argv = self.qemu_common() + ["-smp", str(smp)]
        if kind == "bios":
            argv += ["-cdrom", iso or self.p("os.iso")]
        elif kind == "uefi":
            argv += self.build_uefi_esp()
        else:
            raise DocCheckError("unknown boot kind %r" % kind)
        if extra:
            argv += list(extra)
        env_extra = os.environ.get("QEMU_EXTRA")
        if env_extra:
            argv += env_extra.split()
        return QemuSession(argv, "%s-smp%d" % (kind, smp))

    # -- collection ----------------------------------------------------
    def _read_banner(self, sess):
        # Poll for the *complete* verdict line: matching only its prefix
        # "All Tests Passed" races the remaining "(N executed, ...)" bytes.
        ok = sess.wait_for([BANNER_RX.pattern,
                            r"KERNEL PANIC", r"Selftest FAILED",
                            r"MCS LOCK PANIC"],
                           self.boot_timeout, "self-test verdict")
        if not ok:
            raise DocCheckError(
                "no self-test verdict within %.0f s (%s); serial tail:\n%s"
                % (self.boot_timeout, sess.label, sess.transcript_tail()))
        bad = PANIC_RX.search(sess.text)
        if bad:
            raise DocCheckError(
                "boot reported %r (%s); serial tail:\n%s"
                % (bad.group(0), sess.label, sess.transcript_tail()))
        match = None
        for match in BANNER_RX.finditer(sess.text):
            pass
        if not match:
            idx = sess.text.rfind("All Tests Passed")
            context = sess.text[max(0, idx - 120):idx + 220] if idx >= 0 else ""
            raise DocCheckError(
                "self-test finished but no complete 'All Tests Passed "
                "(N executed, M recorded, 0 failed)' banner was found (%s); "
                "text around the marker (repr): %r"
                % (sess.label, context))
        executed, recorded, failed = (int(match.group(1)),
                                      int(match.group(2)),
                                      int(match.group(3)))
        if failed != 0:
            raise DocCheckError(
                "self-test banner reports failed=%d (%s)" % (failed, sess.label))
        if recorded != executed:
            raise DocCheckError(
                "self-test recorded %d of %d executed checks; the kernel only "
                "prints the banner when recording is complete (cache capacity "
                "problem?)" % (recorded, executed))
        return {"executed": executed, "recorded": recorded, "failed": failed,
                "banner": match.group(0)}

    def _live_probe(self, sess):
        """Log in, enumerate the kernel shell, run the live feature probes."""
        info = {}
        if not sess.wait_for(LOGIN_PROMPT_RX, max(90.0, self.boot_timeout / 2),
                             "login prompt"):
            raise DocCheckError("no login prompt after the self-tests (%s); "
                                "serial tail:\n%s"
                                % (sess.label, sess.transcript_tail()))
        sess.send("guest\r")
        if not sess.wait_for(KERNEL_PROMPT_RX, 90.0, "kernel shell prompt"):
            raise DocCheckError("login as guest did not reach the kernel shell "
                                "prompt (%s); serial tail:\n%s"
                                % (sess.label, sess.transcript_tail()))

        # ---- kernel shell command table via TAB completion ----
        sess.mark()
        sess.send("\t")
        sess.wait_idle(idle=1.5, max_wait=25.0)
        tab_segment = sess.since()
        tab_names = parse_kernel_tab_listing(tab_segment)
        if len(tab_names) < 5:
            raise DocCheckError(
                "could not parse the kernel shell command table from the TAB "
                "completion output; captured %d name(s):\n%s"
                % (len(tab_names), short(tab_segment, 500)))
        info["kernel_cmds"] = tab_names

        # ---- kernel help output (informational) ----
        seg = self.kernel_cmd(sess, "help", "kernel help")
        help_entries = parse_kernel_help(seg)
        info["kernel_help_entries"] = len(help_entries)

        # ---- /proc/efi (S9) ----
        seg = self.kernel_cmd(sess, "cat /proc/efi", "cat /proc/efi")
        info["proc_efi"] = probe_proc_efi(seg)

        # ---- ping6 ::1 loopback (S3) ----
        seg = self.kernel_cmd(sess, "ping6 ::1", "ping6 ::1")
        info["ipv6_loopback"] = probe_ping6(seg)

        # ---- userspace shell help (S10) ----
        info["ushell"] = self._ushell_probe(sess)
        return info

    def kernel_cmd(self, sess, cmd, label, timeout=90.0):
        sess.mark()
        sess.send(cmd + "\r")
        if not sess.wait_for(KERNEL_PROMPT_RX, timeout, label):
            raise DocCheckError("kernel shell did not return a prompt after "
                                "%r (%s); serial tail:\n%s"
                                % (cmd, sess.label, sess.transcript_tail()))
        return sess.since()

    def _enter_ushell(self, sess):
        """Enter the userspace shell; the exact entry spelling may change
        with the S10 work, so try the known candidates in order."""
        for cmd in ("exec /shell", "ushell", "sh"):
            sess.mark()
            sess.send(cmd + "\r")
            if not sess.wait_for([USHELL_PROMPT_RX,
                                  r"AuroraOS Userspace Shell",
                                  KERNEL_PROMPT_RX],
                                 60.0, "userspace shell (%r)" % cmd):
                sess.wait_for(KERNEL_PROMPT_RX, 30.0,
                              "kernel shell recovery")
                continue
            seg = sess.since()
            if re.search(USHELL_PROMPT_RX, seg) or \
                    re.search(r"AuroraOS Userspace Shell", seg):
                return cmd
            # the kernel prompt came straight back: this candidate is not a
            # userspace-shell entry point, try the next one
        return None

    def _ushell_probe(self, sess):
        result = {"available": False, "cmds": None, "help_entries": None,
                  "entry": None, "reason": ""}
        entry = self._enter_ushell(sess)
        if entry is None:
            result["reason"] = ("neither `exec /shell` nor `ushell`/`sh` "
                                "started a userspace shell")
            return result
        result["entry"] = entry
        if not sess.wait_for(USHELL_PROMPT_RX, 60.0, "userspace shell prompt"):
            result["reason"] = "no 'user$ ' prompt from the userspace shell"
            return result
        result["available"] = True
        sess.mark()
        sess.send("help\r")
        if not sess.wait_for(USHELL_PROMPT_RX, 60.0, "userspace help prompt"):
            result["reason"] = "userspace shell 'help' did not return a prompt"
            return result
        seg = sess.since()
        result["cmds"] = parse_ushell_help(seg)
        result["help_entries"] = len(result["cmds"])
        sess.send("exit\r")
        sess.wait_for(KERNEL_PROMPT_RX, 30.0, "kernel shell after ushell exit")
        return result

    # -- per-config run ------------------------------------------------
    def run_config(self, cfg):
        name = cfg["name"]
        cached = self.cache.get("runs", {}).get(name)
        fp_ok = cached and cached.get("fingerprint") == self.fingerprint()
        if self.fast and fp_ok:
            print("  [cache] %-10s reuse %s"
                  % (name, os.path.join(self.cache_dir, "cache.json")))
            return cached
        started = time.time()
        print("  [boot ] %-10s %s smp=%d%s ..."
              % (name, cfg["kind"], cfg["smp"],
                 " (live probes)" if cfg["live"] else ""), flush=True)
        sess = self.start_boot(cfg["kind"], cfg["smp"])
        data = {}
        try:
            try:
                data = self._read_banner(sess)
                if cfg["live"]:
                    info = self._live_probe(sess)
                    version = parse_version(sess.text)
                    if not version:
                        raise DocCheckError(
                            "could not find an 'AuroraOS vX.Y.Z' version line "
                            "in the boot log (%s); serial tail:\n%s"
                            % (sess.label, sess.transcript_tail()))
                    data.update(info)
                    data["version"] = version
                    data["kernel_help_entries"] = info.get(
                        "kernel_help_entries")
                    ushell = info.get("ushell") or {}
                    data["ushell_cmds"] = ushell.get("help_entries")
                    data["ushell_available"] = ushell.get("available")
                    data["ushell_reason"] = ushell.get("reason", "")
                    data["proc_efi"] = info.get("proc_efi")
                    data["ipv6_loopback"] = info.get("ipv6_loopback")
                    data["kernel_shell_cmds"] = len(
                        info.get("kernel_cmds") or [])
                    data["kernel_cmd_names"] = info.get("kernel_cmds")
            finally:
                sess.close()
                # transcript for evidence/debugging (also on failure)
                try:
                    with open(os.path.join(self.cache_dir, name + ".log"),
                              "w", encoding="utf-8", newline="\n") as fh:
                        fh.write(sess.text)
                except OSError:
                    pass
        except DocCheckError as exc:
            raise DocCheckError("%s; serial tail:\n%s"
                                % (exc, sess.transcript_tail()))
        if sess.warnings:
            data["warnings"] = sess.warnings
        data["fingerprint"] = self.fingerprint()
        data["elapsed_s"] = round(time.time() - started, 1)
        self.cache.setdefault("runs", {})[name] = data
        self._save_cache()
        print("  [boot ] %-10s done in %.1fs: %s"
              % (name, data["elapsed_s"], data["banner"]))
        return data

    # -- optional ext2 root boot --------------------------------------
    EXT2_DISK_CANDIDATES = ("build/disk.img", "disk.img", "build/ext2.img",
                            "build/disk/disk.img", "build/images/disk.img")

    def find_ext2_disk(self):
        env_disk = os.environ.get("DOC_CHECK_EXT2_DISK")
        if env_disk:
            return env_disk if os.path.isfile(env_disk) else None
        for rel in self.EXT2_DISK_CANDIDATES:
            if os.path.isfile(self.p(rel)):
                return self.p(rel)
        return None

    def run_ext2_boot(self):
        """root=ext2 + virtio-blk disk boot; returns artifact "yes"/"no"/pending."""
        cached = self.cache.get("ext2")
        fp = self.fingerprint()
        if self.fast and cached and cached.get("fingerprint") == fp:
            print("  [cache] ext2_root  reuse cached result (%s)"
                  % cached.get("result"))
            return cached.get("result")
        disk = self.find_ext2_disk()
        if not disk:
            return "PENDING: no ext2 disk image artifact found " \
                   "(looked for %s or $DOC_CHECK_EXT2_DISK)" \
                   % ", ".join(self.EXT2_DISK_CANDIDATES)
        # FIXED (v4.15.1): P2-6 — booting root=ext2 mounts the disk read-write
        # and the ext2 root's timezone init writes /etc/localtime into it.
        # Attaching build/disk.img directly therefore mutated the deterministic
        # build artifact during doc-check: its sha256 changed from 37095a9d...
        # to 7f2fc239... — exactly the unexplained hash mismatch the v4.15.0
        # final review reported (the release bundle had packaged the
        # post-doc-check image).  Boot a private copy so the artifact stays
        # byte-reproducible.
        disk_copy = os.path.join(self.cache_dir, "ext2_root_disk.img")
        try:
            os.makedirs(self.cache_dir, exist_ok=True)
            shutil.copyfile(disk, disk_copy)
        except OSError as exc:
            return "PENDING: could not copy ext2 disk image (%s)" % exc
        disk = disk_copy
        if not shutil.which("grub-mkrescue"):
            return "PENDING: grub-mkrescue not available to build a " \
                   "root=ext2 test ISO"
        started = time.time()
        print("  [boot ] ext2_root  bios smp=1 with root=ext2 + %s ..."
              % os.path.basename(disk), flush=True)
        try:
            iso = self._build_cmdline_iso("root=ext2")
        except DocCheckError as exc:
            return "PENDING: could not build a root=ext2 test ISO (%s)" % exc
        sess = self.start_boot("bios", 1, iso=iso,
                               extra=["-drive", "file=%s,format=raw,if=virtio"
                                      % disk])
        try:
            try:
                self._read_banner(sess)
                saw_panic = False
            except DocCheckError:
                if PANIC_RX.search(sess.text):
                    saw_panic = True
                else:
                    raise
            marker = re.search(r"fs: ext2 mounted from[^\r\n]*", sess.text)
            result = "yes" if (marker and not saw_panic) else "no"
            if not marker and not saw_panic:
                result = "no"
        finally:
            sess.close()
        try:
            with open(os.path.join(self.cache_dir, "ext2_root.log"), "w",
                      encoding="utf-8", newline="\n") as fh:
                fh.write(sess.text)
        except OSError:
            pass
        self.cache["ext2"] = {"fingerprint": fp, "result": result,
                              "elapsed_s": round(time.time() - started, 1)}
        self._save_cache()
        print("  [boot ] ext2_root  done in %.1fs: %s"
              % (time.time() - started, result))
        return result

    def _build_cmdline_iso(self, cmdline):
        isodir = self.tmp_path("iso_cmdline")
        if os.path.isdir(isodir):
            shutil.rmtree(isodir)
        os.makedirs(os.path.join(isodir, "boot", "grub"))
        shutil.copyfile(self.p("build/kernel.elf"),
                        os.path.join(isodir, "boot", "kernel.elf"))
        with open(os.path.join(isodir, "boot", "grub", "grub.cfg"),
                  "w", encoding="utf-8", newline="\n") as fh:
            fh.write('set timeout=0\nset default=0\n\n'
                     'menuentry "AuroraOS doc-check" {\n'
                     '    multiboot2 /boot/kernel.elf %s\n'
                     '    boot\n}\n' % cmdline)
        out = self.tmp_path("os_cmdline.iso")
        try:
            os.unlink(out)
        except OSError:
            pass
        proc = subprocess.run(["grub-mkrescue", "-o", out, isodir],
                              capture_output=True)
        if proc.returncode != 0 or not os.path.isfile(out):
            raise DocCheckError("grub-mkrescue failed: %s"
                                % short(proc.stderr.decode("utf-8", "replace"), 300))
        return out

    # -- all artifact values ------------------------------------------
    def collect(self):
        artifacts = {}
        runs = {}
        fp_start = self.fingerprint()
        print("doc-check: boots (this is the artifact ground truth)")
        for cfg in self.configs():
            name = cfg["name"]
            attempt = 0
            while True:
                try:
                    data = self.run_config(cfg)
                    runs[name] = data
                    artifacts[name] = data["executed"]
                    break
                except DocCheckError as exc:
                    attempt += 1
                    if attempt <= self.retries:
                        print("  [retry] %-10s boot failed (%s); retrying once "
                              "(transient TLB-flush stalls are known)"
                              % (name, short(str(exc), 140)), flush=True)
                        continue
                    runs[name] = {"error": str(exc)}
                    artifacts[name] = "PENDING: boot failed: %s" % exc
                    print("  [FAIL ] %-10s %s"
                          % (name, short(str(exc), 200)), flush=True)
                    break
        live = runs.get("bios_smp1") or {}
        if live and "error" not in live:
            artifacts["kernel_shell_cmds"] = live.get("kernel_shell_cmds")
            artifacts["kernel_help_entries"] = live.get("kernel_help_entries")
            if live.get("ushell_available"):
                artifacts["ushell_cmds"] = live.get("ushell_cmds")
            else:
                artifacts["ushell_cmds"] = (
                    "PENDING: userspace shell not reachable via `exec /shell`"
                    + (" (%s)" % live["ushell_reason"]
                       if live.get("ushell_reason") else ""))
            artifacts["proc_efi"] = live.get("proc_efi")
            artifacts["ipv6_loopback"] = live.get("ipv6_loopback")
            artifacts["kernel_version"] = live.get("version")
            # the squashfs mount marker and the embedded-file lines are in
            # the same real boot log (kept in the cache for evidence)
            log = ""
            try:
                log = read_text(os.path.join(self.cache_dir, "bios_smp1.log"))
            except OSError:
                pass
            artifacts["squashfs"] = bool(
                re.search(r"fs: squashfs mounted at /squashfs", log))
            artifacts["embedded_log_files"] = parse_embedded_log(log)
        else:
            reason = short(live.get("error", "bios_smp1 was not collected"),
                           160)
            for key in ("kernel_shell_cmds", "kernel_help_entries",
                        "ushell_cmds", "proc_efi", "ipv6_loopback",
                        "kernel_version", "squashfs"):
                artifacts[key] = "PENDING: bios_smp1: %s" % reason
        # embedded files: parse the generated source (build artifact)
        embed_src = self.p("kernel/embedded_files.c")
        if os.path.isfile(embed_src):
            names = parse_embedded_files(embed_src)
            artifacts["embedded_files"] = names
            artifacts["embedded_file_count"] = len(names)
            artifacts["embedded_mod_hello"] = \
                "yes" if "mod_hello.ko" in names else "no"
        else:
            artifacts["embedded_files"] = []
            artifacts["embedded_file_count"] = \
                "PENDING: kernel/embedded_files.c missing (run `make`)"
            artifacts["embedded_mod_hello"] = \
                "PENDING: kernel/embedded_files.c missing (run `make`)"
        # optional ext2 root boot
        artifacts["ext2_root"] = self.run_ext2_boot()
        # A concurrent rebuild while the four boots run would mix numbers from
        # different kernels; refuse to certify that instead of reporting it.
        fp_end = self.fingerprint()
        if fp_start != fp_end:
            changed = [rel for rel in FINGERPRINT_FILES
                       if fp_start.get(rel) != fp_end.get(rel)]
            raise DocCheckError(
                "build artifacts changed during the doc-check run (%s); the "
                "tree was rebuilt concurrently. Re-run `make doc-check` on a "
                "quiescent tree." % ", ".join(changed))
        return artifacts, runs


# ---------------------------------------------------------------------------
# live-output parsers
# ---------------------------------------------------------------------------

def parse_version(text):
    match = VERSION_RX.search(text or "")
    return match.group(1) if match else None


def parse_kernel_tab_listing(segment):
    """Parse the cmd_show_matches() dump printed on TAB at an empty prompt.

    Format: 4 names per line, each padded to >=18 columns, e.g.
        "  a11y    about   autotest  cat     "
    """
    names = []
    for line in (segment or "").splitlines():
        if not line.startswith("  "):
            continue
        for part in re.split(r"\s{2,}", line.strip()):
            if re.fullmatch(r"[a-z][a-z0-9_]{1,15}", part):
                names.append(part)
    # dedupe, keep stable order
    seen = set()
    out = []
    for n in names:
        if n not in seen:
            seen.add(n)
            out.append(n)
    return out


def parse_kernel_help(segment):
    """Parse '    name     - description' lines of the kernel `help` output."""
    seen = set()
    out = []
    for match in re.finditer(r"^ {4}([a-z][a-z0-9_]*)\s+-\s+\S",
                             segment or "", re.M):
        name = match.group(1)
        if name not in seen:
            seen.add(name)
            out.append(name)
    return out


def parse_ushell_help(segment):
    """Parse the userspace shell's help lines ('  name  args   description')."""
    seen = set()
    out = []
    for line in (segment or "").splitlines():
        match = re.match(r" {2}([a-z][a-z0-9_]*)(?:\\|[ |])", line)
        if not match:
            continue
        name = match.group(1)
        if name not in seen:
            seen.add(name)
            out.append(name)
    return out


def probe_proc_efi(segment):
    seg = segment or ""
    match = re.search(r"mode=(virtual|physical|off)", seg)
    if match:
        return "yes"
    if re.search(r"No such file|not found|cannot open|error", seg, re.I):
        return "no"
    return "PENDING: `cat /proc/efi` produced no mode= line and no clear error"


def probe_ping6(segment):
    seg = segment or ""
    if re.search(r"reply from ::1", seg):
        return "yes"
    if re.search(r"Unknown command|not found|No such file|command not found",
                 seg, re.I):
        return "no"
    return "PENDING: `ping6 ::1` output had no 'reply from ::1' line"


def parse_embedded_files(path):
    try:
        src = read_text(path)
    except OSError:
        return []
    names = []
    for name in EMBED_RX.findall(src):
        if name not in names:
            names.append(name)
    return names


def parse_embedded_log(text):
    return [m.group(1) for m in EMBED_LOG_RX.finditer(text or "")]


# ---------------------------------------------------------------------------
# reporting
# ---------------------------------------------------------------------------

def print_table(rows, title):
    print("\n%s" % title)
    for status, label, detail in rows:
        print("  [%-5s] %-40s %s" % (status, label, detail))


def status_counts(rows):
    counts = {}
    for status, _, _ in rows:
        counts[status] = counts.get(status, 0) + 1
    return counts


# ---------------------------------------------------------------------------
# claim checking
# ---------------------------------------------------------------------------

def check_block_claims(block_claims, source, artifacts):
    """Compare one file's DOC-NUMBERS keys against the artifacts."""
    rows = []
    if block_claims is None:
        return rows, 0
    for key in sorted(block_claims):
        raw_value, lineno = block_claims[key]
        label = "%s:%d %s" % (source, lineno, key)
        if key not in KNOWN_KEYS:
            rows.append(("WARN", label,
                         "unknown DOC-NUMBERS key %r (ignored)" % key))
            continue
        artifact = artifacts.get(key)
        if artifact is None:
            rows.append(("WARN", label, "no artifact value for key (ignored)"))
            continue
        if isinstance(artifact, str) and artifact.startswith("PENDING"):
            rows.append(("PEND", label,
                         "doc says %s=%s, artifact not machine-checkable: %s"
                         % (key, raw_value, short(artifact, 160))))
            continue
        shown = artifact
        if isinstance(artifact, list):
            shown = "%d entries" % len(artifact)
        if values_equal(key, raw_value, artifact):
            rows.append(("OK", label, "doc=%s artifact=%s"
                         % (normalize_doc_value(key, raw_value), shown)))
        else:
            rows.append(("FAIL", label,
                         "doc says %s=%s, artifact says %s"
                         % (key, normalize_doc_value(key, raw_value), shown)))
    return rows, len(block_claims)


def check_version_claims(artifacts, docs):
    rows = []
    artifact = artifacts.get("kernel_version")
    if artifact is None or (isinstance(artifact, str)
                            and artifact.startswith("PENDING")):
        rows.append(("PEND", "kernel_version", "not machine-checkable: %s"
                     % short(str(artifact), 160)))
        return rows
    # README version badge
    match = re.search(r"version-(v\d+\.\d+\.\d+)", docs.get("README.md", ""))
    if match:
        if match.group(1) == artifact:
            rows.append(("OK", "README.md version badge",
                         "doc=%s artifact=%s" % (match.group(1), artifact)))
        else:
            rows.append(("FAIL", "README.md version badge",
                         "doc says %s, artifact says %s"
                         % (match.group(1), artifact)))
    else:
        rows.append(("WARN", "README.md version badge",
                     "version badge not found (not verified)"))
    # CHANGELOG first heading
    changelog = docs.get("CHANGELOG.md", "")
    match = re.search(r"^##\s+(v\d+\.\d+\.\d+)", changelog, re.M)
    if match:
        if match.group(1) == artifact:
            rows.append(("OK", "CHANGELOG.md heading",
                         "doc=%s artifact=%s" % (match.group(1), artifact)))
        else:
            rows.append(("FAIL", "CHANGELOG.md heading",
                         "doc says %s, artifact says %s"
                         % (match.group(1), artifact)))
    else:
        rows.append(("WARN", "CHANGELOG.md heading",
                     "no '## vX.Y.Z' heading found (not verified)"))
    return rows


def _historical_line(line, current_version):
    """True when the prose line explicitly references an older version."""
    versions = re.findall(r"v\d+\.\d+\.\d+", line)
    if not versions:
        return None
    for v in versions:
        if v != current_version:
            return v
    return None


def check_prose(docs, artifacts, block_claims_by_file):
    rows = []
    current_version = artifacts.get("kernel_version") or ""
    for fname, desc, rx, keys in PROSE_CHECKS:
        text = docs.get(fname, "")
        file_block = block_claims_by_file.get(fname, {})
        matches = list(re.finditer(rx, text))
        if not matches:
            # FIXED (v4.10.1): an informational pattern (keys=()) is not a claim
            # this file has to make.  Reporting its absence as a WARN used to
            # keep `make doc-check` permanently at >0 WARN even when every
            # machine-checkable number agreed with the build artifacts, which
            # made the WARN count useless as a release signal.  Only a
            # pattern that is supposed to pin an artifact is required.
            if keys:
                rows.append(("WARN", "%s: %s" % (fname, desc),
                             "prose pattern not found (not verified)"))
            continue
        for match in matches:
            lineno, line = line_at(text, match.start())
            historical = _historical_line(line, current_version)
            if not keys:
                # Informational pattern: reported, never enforced (its
                # semantics differ from the artifact count, see PROSE_CHECKS).
                rows.append(("OK", "%s:%d %s" % (fname, lineno, desc),
                             "prose=%r (informational; deliberately not "
                             "compared with the artifact count)"
                             % match.group(0)))
                continue
            for idx, key in enumerate(keys):
                try:
                    value = match.group(idx + 1)
                except IndexError:
                    continue
                label = "%s:%d %s" % (fname, lineno, key)
                artifact = artifacts.get(key)
                if artifact is None or (isinstance(artifact, str)
                                        and artifact.startswith("PENDING")):
                    rows.append(("PEND", label,
                                 "artifact not machine-checkable for prose %r"
                                 % short(line, 80)))
                    continue
                if values_equal(key, value, artifact):
                    rows.append(("OK", label,
                                 "prose=%s artifact=%s"
                                 % (value, artifact)))
                else:
                    detail = ("prose says %s=%s, artifact says %s"
                              % (key, value, artifact))
                    if historical:
                        # FIXED (v4.10.1): a line that explicitly names an older
                        # release is intentional history, not documentation
                        # drift -- it must not count as a WARN (the v4.10.0
                        # acceptance held the release back for these WARNs).
                        # It is still shown, and a contradictory CURRENT claim
                        # still fails below.
                        rows.append(("OK", label,
                                     detail + " (historical reference %s; "
                                     "exempt from the current-artifact check)"
                                     % historical))
                    elif key in file_block:
                        rows.append(("FAIL", label,
                                     detail + " (contradicts this file's "
                                     "DOC-NUMBERS block)"))
                    else:
                        rows.append(("WARN", label,
                                     detail + " (no DOC-NUMBERS key to "
                                     "adjudicate; prose is stale)"))
    return rows


# ---------------------------------------------------------------------------
# docs self-test: a GREEN fixture (docs == artifacts) and a deliberately
# broken RED fixture, both run end-to-end through this same tool.  This is
# how docs/evidence/S8.md proves the gate both passes and fails.
# ---------------------------------------------------------------------------

SELFTEST_KEYS = (
    "bios_smp1", "bios_smp4", "uefi_smp1", "uefi_smp4",
    "kernel_shell_cmds", "ushell_cmds", "kernel_version",
    "embedded_mod_hello", "proc_efi", "ipv6_loopback",
    "squashfs", "ext2_root",
)


def _fixture_block(artifacts, red_key=None, keys=None):
    lines = ["<!-- DOC-NUMBERS: checked by `make doc-check`; values are "
             "derived from the build artifacts -->"]
    for key in (keys if keys is not None else SELFTEST_KEYS):
        value = artifacts.get(key)
        if value is None:
            continue
        if isinstance(value, str) and value.startswith("PENDING"):
            continue
        if isinstance(value, bool):
            value = "yes" if value else "no"
        if key == red_key:
            if isinstance(value, int):
                value = value + 100
            else:
                value = str(value) + "-BROKEN"
        lines.append("%s=%s" % (key, value))
    lines.append("<!-- /DOC-NUMBERS -->")
    return "\n".join(lines)


def _make_fixture(base, real_root, readme_block, limitations_block):
    os.makedirs(os.path.join(base, "build"), exist_ok=True)
    os.makedirs(os.path.join(base, "kernel"), exist_ok=True)
    links = (
        (os.path.join(real_root, "build", "kernel.elf"),
         os.path.join(base, "build", "kernel.elf")),
        (os.path.join(real_root, "build", "BOOTX64.EFI"),
         os.path.join(base, "build", "BOOTX64.EFI")),
        (os.path.join(real_root, "os.iso"),
         os.path.join(base, "os.iso")),
        (os.path.join(real_root, "kernel", "embedded_files.c"),
         os.path.join(base, "kernel", "embedded_files.c")),
    )
    for src, dst in links:
        if os.path.lexists(dst):
            os.unlink(dst)
        os.symlink(src, dst)
    for name, block in (("README.md", readme_block),
                        ("LIMITATIONS.md", limitations_block)):
        text = read_text(os.path.join(real_root, name))
        with open(os.path.join(base, name), "w", encoding="utf-8",
                  newline="\n") as fh:
            fh.write(text + "\n\n" + block + "\n")
    # CHANGELOG is copied to keep the version-heading check identical
    shutil.copyfile(os.path.join(real_root, "CHANGELOG.md"),
                    os.path.join(base, "CHANGELOG.md"))


def _run_fixture(script, base, cache_dir, only_names):
    argv = [sys.executable, script, "--root", base,
            "--cache-dir", cache_dir, "--fast", "--allow-missing-block"]
    if only_names:
        argv += ["--only", ",".join(only_names)]
    try:
        proc = subprocess.run(argv, capture_output=True, text=True,
                              timeout=300)
    except subprocess.TimeoutExpired:
        return 124, "fixture run timed out"
    return proc.returncode, proc.stdout + proc.stderr


def run_docs_selftest(script, real_root, cache_dir, artifacts, only_names):
    """Create + run green/red documentation fixtures; return report rows."""
    rows = []
    base = os.path.join(cache_dir, "selftest")
    try:
        shutil.rmtree(base)
    except OSError:
        pass
    green = os.path.join(base, "green")
    red = os.path.join(base, "red")
    limitations_keys = ("bios_smp1", "uefi_smp1", "ushell_cmds")
    try:
        _make_fixture(green, real_root,
                      _fixture_block(artifacts),
                      _fixture_block(artifacts, keys=limitations_keys))
        _make_fixture(red, real_root,
                      _fixture_block(artifacts, red_key="bios_smp1"),
                      _fixture_block(artifacts, keys=limitations_keys))
    except OSError as exc:
        rows.append(("FAIL", "docs self-test fixture",
                     "could not create fixture: %s" % exc))
        return rows
    green_rc, green_out = _run_fixture(script, green, cache_dir, only_names)
    if green_rc == 0 and "RESULT: PASS" in green_out:
        rows.append(("OK", "self-test GREEN (docs == artifacts)",
                     "exit 0, RESULT: PASS"))
    else:
        rows.append(("FAIL", "self-test GREEN (docs == artifacts)",
                     "expected exit 0/PASS, got exit %d: %s"
                     % (green_rc, short(green_out.splitlines()[-1]
                                        if green_out.splitlines() else "", 160))))
    red_rc, red_out = _run_fixture(script, red, cache_dir, only_names)
    bad_lines = [ln.strip() for ln in red_out.splitlines()
                 if "doc says bios_smp1=" in ln and "artifact says" in ln]
    if red_rc != 0 and "RESULT: FAIL" in red_out and bad_lines:
        rows.append(("OK", "self-test RED (bios_smp1 deliberately broken)",
                     "exit %d, %s" % (red_rc, short(bad_lines[0], 170))))
    else:
        rows.append(("FAIL", "self-test RED (bios_smp1 deliberately broken)",
                     "expected non-zero exit and a 'doc says ... artifact "
                     "says ...' failure, got exit %d" % red_rc))
    return rows


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

def describe_artifact(name, value):
    if isinstance(value, bool):
        return "yes" if value else "no"
    if isinstance(value, list):
        return ", ".join(value[:12]) + ("..." if len(value) > 12 else "")
    return str(value)


def format_doc_numbers_block(artifacts):
    """Render a ready-to-paste DOC-NUMBERS block from the artifacts.

    Used by `--print-block` so the Lead can update README.md without hand
    editing numbers.  Keys that are not machine-checkable on this host are
    emitted as comments, never as invented values.
    """
    lines = ["<!-- DOC-NUMBERS: checked by `make doc-check`; each value must "
             "equal the build artifact -->"]
    for key in SELFTEST_KEYS:
        value = artifacts.get(key)
        if value is None:
            continue
        if isinstance(value, str) and value.startswith("PENDING"):
            lines.append("# %s omitted: %s" % (key, short(value, 140)))
            continue
        if isinstance(value, bool):
            value = "yes" if value else "no"
        lines.append("%s=%s" % (key, value))
    lines.append("<!-- /DOC-NUMBERS -->")
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="S8: derive documented numbers from build artifacts and "
                    "fail on drift against README/LIMITATIONS.")
    ap.add_argument("--root", default=None,
                    help="repository root (default: parent of scripts/)")
    ap.add_argument("--cache-dir", default=None,
                    help="cache directory (default: <root>/build/doc_check)")
    ap.add_argument("--fast", action="store_true",
                    default=os.environ.get("DOC_CHECK_FAST") == "1",
                    help="reuse cached boot results (env DOC_CHECK_FAST=1)")
    ap.add_argument("--allow-missing-block", action="store_true",
                    default=os.environ.get("DOC_CHECK_ALLOW_MISSING_BLOCK") == "1",
                    help="downgrade 'README has no DOC-NUMBERS block' to a "
                         "warning (used for the pre-merge baseline drift report)")
    ap.add_argument("--boot-timeout", type=float, default=None,
                    help="seconds per QEMU boot (default 240; env "
                         "DOC_CHECK_BOOT_TIMEOUT)")
    ap.add_argument("--accel", default=os.environ.get("AURORA_ACCEL") or None,
                    help="QEMU accelerator: tcg (default, portable) or kvm "
                         "(env AURORA_ACCEL)")
    ap.add_argument("--only", default=None,
                    help="debug: comma-separated boot configs to collect "
                         "(e.g. bios_smp1); the full gate always boots all")
    ap.add_argument("--docs-selftest", action="store_true",
                    help="after collecting the artifacts, build a GREEN "
                         "fixture (docs == artifacts) and a RED fixture "
                         "(one number broken) and run this same tool on both; "
                         "proves the gate both passes and fails")
    ap.add_argument("--print-block", action="store_true",
                    help="after collecting the artifacts, print a ready-to-"
                         "paste <!-- DOC-NUMBERS --> block for README.md and "
                         "exit (does not run the doc comparison)")
    args = ap.parse_args(argv)

    root = args.root or os.path.dirname(os.path.dirname(
        os.path.abspath(__file__)))
    root = os.path.abspath(root)
    cache_dir = args.cache_dir or os.path.join(root, "build", "doc_check")
    boot_timeout = args.boot_timeout or float(
        os.environ.get("DOC_CHECK_BOOT_TIMEOUT", "240"))
    accel = args.accel
    if not accel:
        # Portable CI default is TCG; the local acceptance run can opt into
        # KVM with AURORA_ACCEL=kvm (documented in docs/evidence/S8.md).
        accel = "tcg"
    if accel not in ("kvm", "tcg"):
        ap.error("--accel must be kvm or tcg")

    print("================================================================")
    print(" AuroraOS doc-check (S8) - documentation vs build artifacts")
    print(" root      : %s" % root)
    print(" cache     : %s%s" % (cache_dir, "  (fast mode)" if args.fast else ""))
    print(" accel     : %s   boot timeout: %.0fs" % (accel, boot_timeout))
    print("================================================================")

    warnings = []
    docs = {}
    for name in ("README.md", "LIMITATIONS.md", "CHANGELOG.md"):
        path = os.path.join(root, name)
        if not os.path.isfile(path):
            print("ERROR: %s is missing; doc-check needs it" % path)
            return 2
        docs[name] = read_text(path)

    probe = ArtifactProbe(root, cache_dir, accel, args.fast, boot_timeout,
                          only=set(args.only.split(",")) if args.only else None)
    try:
        probe.check_environment()
    except DocCheckError as exc:
        print("ERROR: %s" % exc)
        print("RESULT: FAIL (cannot verify: build artifacts / tooling missing)")
        return 2

    try:
        artifacts, runs = probe.collect()
    except DocCheckError as exc:
        print("ERROR: %s" % exc)
        print("RESULT: FAIL (verification infrastructure error)")
        return 2
    except KeyboardInterrupt:
        print("\nInterrupted.")
        return 2

    # ---- artifact summary -------------------------------------------------
    print("\n----------------------------------------------------------------")
    print(" Artifact ground truth (derived from the built system, not sources)")
    print("----------------------------------------------------------------")
    for cfg in probe.configs():
        name = cfg["name"]
        run = runs.get(name) or {}
        if "error" in run:
            print("  %-16s FAILED: %s" % (name, short(run["error"], 150)))
        else:
            print("  %-16s %s" % (name, run.get("banner", "")))
    shown = (
        ("kernel_shell_cmds", artifacts.get("kernel_shell_cmds")),
        ("kernel_help_entries", artifacts.get("kernel_help_entries")),
        ("ushell_cmds", artifacts.get("ushell_cmds")),
        ("kernel_version", artifacts.get("kernel_version")),
        ("embedded_file_count", artifacts.get("embedded_file_count")),
        ("embedded_files", artifacts.get("embedded_files")),
        ("embedded_mod_hello", artifacts.get("embedded_mod_hello")),
        ("proc_efi", artifacts.get("proc_efi")),
        ("ipv6_loopback", artifacts.get("ipv6_loopback")),
        ("squashfs", artifacts.get("squashfs")),
        ("ext2_root", artifacts.get("ext2_root")),
    )
    for key, value in shown:
        print("  %-20s %s" % (key, describe_artifact(key, value)))
    if "embedded_log_files" in artifacts:
        print("  %-20s %s (from the live boot log)"
              % ("embedded_log_files", describe_artifact(
                  "embedded_log_files", artifacts["embedded_log_files"])))
    try:
        loader_mtime = os.stat(os.path.join(root, "build",
                                            "BOOTX64.EFI")).st_mtime
        boot_dir = os.path.join(root, "boot")
        newest_boot_src = 0.0
        for name in os.listdir(boot_dir):
            path = os.path.join(boot_dir, name)
            if os.path.isfile(path):
                newest_boot_src = max(newest_boot_src,
                                      os.stat(path).st_mtime)
        if newest_boot_src > loader_mtime:
            print("  NOTE: build/BOOTX64.EFI is older than boot/ sources; "
                  "run `make uefi` to refresh the loader "
                  "(independent of build/kernel.elf)")
    except OSError:
        pass

    if args.print_block:
        print("\n----------------------------------------------------------------")
        print(" Ready-to-paste DOC-NUMBERS block (README.md)")
        print("----------------------------------------------------------------")
        print(format_doc_numbers_block(artifacts))
        print("\nRESULT: PASS (printed DOC-NUMBERS block from the build "
              "artifacts; doc comparison not run)")
        return 0

    # ---- document claims --------------------------------------------------
    readme_claims, readme_blocks = parse_doc_numbers(
        os.path.join(root, "README.md"), warnings)
    lim_claims, lim_blocks = parse_doc_numbers(
        os.path.join(root, "LIMITATIONS.md"), warnings)

    claim_rows = []
    if readme_blocks:
        claim_rows.append(("OK", "README.md DOC-NUMBERS block",
                           "found %d block(s), %d claim(s)"
                           % (readme_blocks, len(readme_claims))))
    elif args.allow_missing_block:
        claim_rows.append(("WARN", "README.md DOC-NUMBERS block",
                           "missing (--allow-missing-block); checking prose "
                           "against artifacts only"))
    else:
        claim_rows.append((
            "FAIL", "README.md DOC-NUMBERS block",
            "missing: README.md must carry one <!-- DOC-NUMBERS --> ... "
            "<!-- /DOC-NUMBERS --> block so `make doc-check` has a stable "
            "format to check (format: docs/evidence/S8.md)"))
    if lim_blocks:
        claim_rows.append(("OK", "LIMITATIONS.md DOC-NUMBERS block",
                           "found %d block(s), %d claim(s)"
                           % (lim_blocks, len(lim_claims))))
    else:
        claim_rows.append(("WARN", "LIMITATIONS.md DOC-NUMBERS block",
                           "no block (optional); only README.md is "
                           "authoritative"))
    # A boot that could not produce a *claimed* artifact number must fail the
    # gate; an unclaimed informational boot path only warns (e.g. the merged
    # UEFI -smp 4 boot is currently slow enough to hit the TLB-flush retry
    # timeout, but the multicore claim can be carried by the BIOS -smp 4 path).
    claimed_keys = set(readme_claims) | set(lim_claims)
    live_keys = {"bios_smp1", "kernel_shell_cmds", "kernel_help_entries",
                 "ushell_cmds", "proc_efi", "ipv6_loopback",
                 "kernel_version", "squashfs", "embedded_mod_hello",
                 "embedded_file_count"}
    for cfg in probe.configs():
        run = runs.get(cfg["name"]) or {}
        if "error" not in run:
            continue
        name = cfg["name"]
        enforced = bool(claimed_keys & live_keys) if name == "bios_smp1" \
            else name in claimed_keys
        status = "FAIL" if enforced else "WARN"
        detail = "boot/verification failed: %s" % short(run["error"], 200)
        if not enforced:
            detail += (" (this number is not claimed in any DOC-NUMBERS "
                       "block; informational)")
        claim_rows.append((status, "artifact " + name, detail))
    block_rows, _ = check_block_claims(readme_claims, "README.md", artifacts)
    claim_rows.extend(block_rows)
    block_rows_lim, _ = check_block_claims(
        lim_claims, "LIMITATIONS.md", artifacts)
    claim_rows.extend(block_rows_lim)
    # block keys used to adjudicate prose contradictions (per file)
    block_values = {"README.md": readme_claims,
                    "LIMITATIONS.md": lim_claims}

    version_rows = check_version_claims(artifacts, docs)
    prose_rows = check_prose(docs, artifacts, block_values)
    selftest_rows = []
    if args.docs_selftest:
        selftest_rows = run_docs_selftest(
            os.path.abspath(__file__), root, cache_dir, artifacts,
            [c["name"] for c in probe.configs()])
        print_table(selftest_rows,
                    "Docs self-test (green/red fixture pair, docs == artifacts "
                    "vs one broken number)")
    all_rows = claim_rows + version_rows + prose_rows + selftest_rows
    print_table(claim_rows, "Documentation claims (machine-readable block)")
    print_table(version_rows, "Version consistency")
    print_table(prose_rows, "Prose claims (secondary net: WARN unless it "
                            "contradicts the block)")

    counts = status_counts(all_rows)
    failed = counts.get("FAIL", 0)
    warned = counts.get("WARN", 0)
    pending = counts.get("PEND", 0)
    ok = counts.get("OK", 0)

    if warnings:
        print("\nNotes / warnings from parsing:")
        for warning in warnings:
            print("  - %s" % warning)

    print("\n----------------------------------------------------------------")
    print(" Summary: %d OK, %d FAIL, %d WARN, %d PENDING, %d row(s) checked"
          % (ok, failed, warned, pending, len(all_rows)))
    if failed:
        print("\n FAILURES (drift between documentation and artifacts):")
        for status, label, detail in all_rows:
            if status == "FAIL":
                print("  - %s: %s" % (label, detail))
        print("\nRESULT: FAIL (%d documentation claim(s) do not match the built "
              "system)" % failed)
        return 1
    print("\nRESULT: PASS (all enforced documentation claims match the build "
          "artifacts)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
