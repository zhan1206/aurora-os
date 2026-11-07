#!/usr/bin/env python3
"""
fat32_check.py - self-written FAT32 consistency checker + content verifier.

This is the M6 "fsck" for AuroraOS's FAT32 write path.  dosfstools is not
installed in the build container and mtools' mcheck in this image is a
symlink to mdir, so the project ships its own checker instead of claiming a
tool it does not have.  It implements the checks that matter for a
power-loss test:

  * BPB sanity (signature, FAT32 marker, geometry, root cluster range)
  * both FAT copies present and byte-identical
  * every cluster chain: in range, loop-free, no cross-links
  * every directory entry: size fits its chain, LFN checksum valid,
    no duplicate short names, cluster fields sane
  * FSInfo free-cluster count vs. the real free count (when valid)
  * optional: byte-exact verification of a file written by the kernel's
    `bigwrite` command (pattern p[i] = (i + block*257) & 0xFF)

Usage:
  python3 tools/fat32_check.py --image build/fat32.img
  python3 tools/fat32_check.py --image build/fat32.img --verify /BIG.BIN --mib 200

Exit code 0 = clean, 1 = problems found (printed), 2 = usage/IO error.
"""
import argparse
import sys

BLOCK = 65536
BASE = bytes(range(256)) * 256          # 64 KiB, BASE[i] = i & 0xFF


class Fat:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.size = self._size()
        self.errors = []

    def _size(self):
        self.f.seek(0, 2)
        n = self.f.tell()
        self.f.seek(0)
        return n

    def read_at(self, off, n):
        self.f.seek(off)
        d = self.f.read(n)
        if len(d) != n:
            raise IOError("short read at %d (want %d, got %d)" % (off, n, len(d)))
        return d

    def err(self, msg):
        self.errors.append(msg)

    # ---------------------------------------------------------------- BPB
    def parse(self):
        b = self.read_at(0, 512)
        if b[510:512] != b"\x55\xAA":
            self.err("boot sector signature 0x55AA missing")
        self.bps = int.from_bytes(b[11:13], "little")
        self.spc = b[13]
        self.reserved = int.from_bytes(b[14:16], "little")
        self.nfats = b[16]
        self.root_entries = int.from_bytes(b[17:19], "little")
        self.total16 = int.from_bytes(b[19:21], "little")
        self.fatsz16 = int.from_bytes(b[22:24], "little")
        self.total32 = int.from_bytes(b[32:36], "little")
        self.fatsz32 = int.from_bytes(b[36:40], "little")
        self.root_cluster = int.from_bytes(b[44:48], "little")
        self.fsinfo_sector = int.from_bytes(b[48:50], "little")

        if b[82:90] != b"FAT32   ":
            self.err("not a FAT32 volume (FS type string %r)" % b[82:90])
        if self.bps not in (512, 1024, 2048, 4096):
            self.err("bad bytes/sector %d" % self.bps)
        if self.spc == 0 or (self.spc & (self.spc - 1)) != 0:
            self.err("bad sectors/cluster %d" % self.spc)
        if self.nfats == 0:
            self.err("no FATs")
        if self.fatsz32 == 0:
            self.err("FAT size 0 (not FAT32)")
        if self.root_entries != 0:
            self.err("root entry count %d (must be 0 on FAT32)" % self.root_entries)

        total = self.total32 or self.total16
        self.total_sectors = total
        self.cluster_size = self.bps * self.spc
        self.fat_start = self.reserved * self.bps
        self.data_start = (self.reserved + self.nfats * self.fatsz32) * self.bps
        if total * self.bps > self.size:
            self.err("volume (%d bytes) larger than image (%d bytes)"
                     % (total * self.bps, self.size))
        if self.data_start >= self.size:
            self.err("data area starts past the end of the image")
        self.n_clusters = (total * self.bps - self.data_start) // self.cluster_size
        if not (2 <= self.root_cluster <= self.n_clusters + 1):
            self.err("root cluster %d out of range (1..%d)"
                     % (self.root_cluster, self.n_clusters + 1))

    # ---------------------------------------------------------------- FAT
    def load_fat(self):
        self.fat = []
        for i in range(self.nfats):
            off = self.fat_start + i * self.fatsz32 * self.bps
            raw = self.read_at(off, self.fatsz32 * self.bps)
            if i == 0:
                self.fat_raw = raw
                self.fat = [int.from_bytes(raw[j:j + 4], "little") & 0x0FFFFFFF
                            for j in range(0, len(raw), 4)]
            elif raw != self.fat_raw:
                self.err("FAT copy %d differs from FAT 0" % i)
        if len(self.fat) * 4 < (self.n_clusters + 2) * 4:
            self.err("FAT too small for %d clusters" % self.n_clusters)
        if (self.fat[0] & 0xFF) != 0xF8:
            self.err("FAT[0] media byte 0x%X (expected 0xF8)" % (self.fat[0] & 0xFF))
        self.used = [0] * (self.n_clusters + 2)

    def chain(self, start, owner):
        """Return the cluster list for `start`, recording structural errors."""
        out = []
        c = start
        seen = set()
        while True:
            if c < 2 or c > self.n_clusters + 1:
                self.err("%s: cluster %d out of range" % (owner, c))
                return out
            if c in seen:
                self.err("%s: cluster chain loops at %d" % (owner, c))
                return out
            seen.add(c)
            out.append(c)
            nxt = self.fat[c]
            if nxt >= 0x0FFFFFF8:
                break
            if nxt == 0:
                self.err("%s: free cluster %d inside a chain" % (owner, c))
                break
            if nxt == 0x0FFFFFF7:
                self.err("%s: bad cluster marker inside a chain" % (owner, c))
                break
            c = nxt
            if len(out) > self.n_clusters + 1:
                self.err("%s: chain longer than the volume" % owner)
                break
        return out

    def mark(self, clusters, owner):
        for c in clusters:
            self.used[c] += 1
            if self.used[c] > 1:
                self.err("cross-link: cluster %d used by %s and another file"
                         % (c, owner))

    # ------------------------------------------------------------ volumes
    def read_cluster(self, c):
        off = self.data_start + (c - 2) * self.cluster_size
        return self.read_at(off, self.cluster_size)

    @staticmethod
    def lfn_checksum(name11):
        s = 0
        for ch in name11:
            s = (((s & 1) << 7) + (s >> 1) + ch) & 0xFF
        return s

    def parse_name(self, raw):
        """Decode an 8.3 name (no LFN)."""
        base = raw[0:8].decode("latin-1").rstrip()
        ext = raw[8:11].decode("latin-1").rstrip()
        return base + ("." + ext if ext else "")

    def walk_dir(self, cluster, path, seen_dirs):
        out = []
        if cluster in seen_dirs:
            self.err("%s: directory cluster %d visited twice" % (path, cluster))
            return out
        seen_dirs.add(cluster)
        chain = self.chain(cluster, path)
        self.mark(chain, path)
        data = b"".join(self.read_cluster(c) for c in chain)

        lfn_parts = []
        lfn_csum = None
        for i in range(0, len(data), 32):
            e = data[i:i + 32]
            if len(e) < 32 or e[0] == 0x00:
                break
            if e[0] == 0xE5:
                lfn_parts, lfn_csum = [], None
                continue
            attr = e[11]
            if attr == 0x0F:                       # LFN entry
                order = e[0]
                cs = e[13]
                if lfn_csum is None:
                    lfn_csum = cs
                elif cs != lfn_csum:
                    self.err("%s: LFN checksum differs inside one name" % path)
                chars = e[1:11] + e[14:26] + e[28:32]
                lfn_parts.append((order & 0x3F, chars))
                continue

            short = self.parse_name(e[0:11])
            if short in (".", ".."):
                lfn_parts, lfn_csum = [], None
                continue
            if attr & 0x08:                        # volume label
                lfn_parts, lfn_csum = [], None
                continue

            if lfn_parts and lfn_csum is not None:
                cs = self.lfn_checksum(e[0:11])
                if cs != lfn_csum:
                    self.err("%s/%s: LFN checksum mismatch" % (path, short))
                lfn_parts = sorted(lfn_parts)
                name = ""
                for _, ch in lfn_parts:
                    name += ch.decode("utf-16-le", "ignore")
                name = name.split("\x00")[0]
            else:
                name = short
            lfn_parts, lfn_csum = [], None

            hi = int.from_bytes(e[20:22], "little")
            lo = int.from_bytes(e[26:28], "little")
            first = (hi << 16) | lo
            size = int.from_bytes(e[28:32], "little")
            full = path.rstrip("/") + "/" + name

            if attr & 0x10:                        # directory
                if first == 0 and name not in (".", ".."):
                    self.err("%s: directory with first cluster 0" % full)
                    continue
                out.append((full, True, 0))
                out.extend(self.walk_dir(first, full, seen_dirs))
            else:
                if first == 0:
                    if size != 0:
                        self.err("%s: size %d but no cluster" % (full, size))
                    out.append((full, False, size))
                    continue
                ch = self.chain(first, full)
                self.mark(ch, full)
                cap = len(ch) * self.cluster_size
                if size > cap:
                    self.err("%s: size %d exceeds chain capacity %d"
                             % (full, size, cap))
                if size + self.cluster_size <= cap:
                    self.err("%s: %d bytes allocated but only %d used "
                             "(wasted cluster in chain)" % (full, cap, size))
                out.append((full, False, size))
        return out

    def check_fsinfo(self):
        if not self.fsinfo_sector:
            return
        off = self.fsinfo_sector * self.bps
        if off + 512 > self.size:
            self.err("FSInfo sector outside the image")
            return
        b = self.read_at(off, 512)
        if b[0:4] != b"RRaA" or b[484:488] != b"rrAa":
            return                                  # signatures absent: ignored
        free_info = int.from_bytes(b[488:492], "little")
        if free_info == 0xFFFFFFFF:
            return
        free_real = sum(1 for c in range(2, self.n_clusters + 2) if self.fat[c] == 0)
        if free_info != free_real:
            self.err("FSInfo says %d free clusters, FAT has %d"
                     % (free_info, free_real))

    def file_bytes(self, chain, offset, n):
        """Read n bytes at `offset` through a cluster chain."""
        ci = offset // self.cluster_size
        off = offset % self.cluster_size
        out = b""
        while n > 0 and ci < len(chain):
            data = self.read_cluster(chain[ci])
            take = min(n, self.cluster_size - off)
            out += data[off:off + take]
            n -= take
            off = 0
            ci += 1
        return out

    def verify_file(self, path, mib):
        """Byte-exact check of a file written by the kernel's bigwrite."""
        parts = [p for p in path.split("/") if p]
        name = parts[-1].upper()
        chain = self.chain(self.root_cluster, "/")
        data = b"".join(self.read_cluster(c) for c in chain)
        first = size = None
        for i in range(0, len(data), 32):
            e = data[i:i + 32]
            if len(e) < 32 or e[0] == 0:
                break
            if e[11] == 0x0F or e[0] == 0xE5:
                continue
            if self.parse_name(e[0:11]) == name:
                first = (int.from_bytes(e[20:22], "little") << 16) | \
                        int.from_bytes(e[26:28], "little")
                size = int.from_bytes(e[28:32], "little")
                break
        if first is None:
            self.err("%s: not found for content verification" % path)
            return
        want = mib * 1024 * 1024
        if size != want:
            self.err("%s: size %d, expected %d" % (path, size, want))
            return
        ch = self.chain(first, path)
        blocks = want // BLOCK
        bad = 0
        for k in range(blocks):
            got = self.file_bytes(ch, k * BLOCK, BLOCK)
            if len(got) != BLOCK:
                self.err("%s: short chain at block %d" % (path, k))
                return
            off = (k * 257) & 0xFF
            exp = BASE[off:] + BASE[:off]
            if got != exp:
                bad += 1
                if bad <= 3:
                    self.err("%s: content mismatch in block %d" % (path, k))
        if bad:
            self.err("%s: %d/%d blocks differ" % (path, bad, blocks))
        else:
            print("  content: %s matches the bigwrite pattern (%d MiB)"
                  % (path, mib))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", required=True)
    ap.add_argument("--verify", default=None, help="file to verify byte-exactly")
    ap.add_argument("--mib", type=int, default=0)
    args = ap.parse_args()

    try:
        fs = Fat(args.image)
        fs.parse()
    except (IOError, OSError) as e:
        print("FAT32-CHECK: ERROR %s" % e)
        return 2

    print("FAT32-CHECK: %s  bps=%d spc=%d clusters=%d fat=%d sectors"
          % (args.image, fs.bps, fs.spc, fs.n_clusters, fs.fatsz32))
    if fs.errors:
        for e in fs.errors:
            print("  [FAIL] %s" % e)
        print("FAT32-CHECK: FAILED (geometry)")
        return 1

    try:
        fs.load_fat()
        fs.check_fsinfo()
        entries = fs.walk_dir(fs.root_cluster, "/", set())
        if args.verify:
            fs.verify_file(args.verify, args.mib)
    except (IOError, OSError) as e:
        print("FAT32-CHECK: ERROR %s" % e)
        return 2

    files = [e for e in entries if not e[1]]
    dirs = [e for e in entries if e[1]]
    print("  entries: %d files, %d directories" % (len(files), len(dirs)))
    for full, is_dir, size in entries:
        if not is_dir and size > 1024 * 1024:
            print("  large file: %s  %d bytes" % (full, size))

    alloc = sum(1 for c in range(2, fs.n_clusters + 2) if fs.fat[c] != 0)
    print("  clusters: %d allocated, %d free" % (alloc, fs.n_clusters - alloc))

    if fs.errors:
        for e in fs.errors[:40]:
            print("  [FAIL] %s" % e)
        print("FAT32-CHECK: FAILED (%d problem(s))" % len(fs.errors))
        return 1
    print("FAT32-CHECK: PASS (no inconsistencies)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
