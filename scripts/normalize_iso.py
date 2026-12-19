#!/usr/bin/env python3
"""normalize_iso.py - make the EFI FAT image inside a GRUB ISO deterministic.

FIXED (v4.14.0): P2-21 follow-up.

grub-mkrescue builds its El Torito UEFI boot image (efi.img, FAT12/16/32)
with mformat/mcopy and then imports that image into the ISO.  mformat/mcopy
leave the free clusters at the end of the image holding whatever was in the
process buffer (stack/heap pointers and other run-time garbage), so two
otherwise identical builds differ by a few dozen bytes in unallocated space.
Pinning time() (fixed_time.so) and SOURCE_DATE_EPOCH removes every timestamp
and UUID difference, but not this allocator residue.

This tool reads the ISO9660 primary volume descriptor and the El Torito boot
catalog, locates the EFI boot image that starts with a FAT boot sector, and
zeroes only clusters whose FAT entry is 0 (genuinely free).  Allocated
clusters, directory entries, both FAT copies and the boot sector are never
modified, so the filesystem and the boot path are unchanged.

The tool is idempotent and leaves ISOs without an EFI FAT image untouched.
Exit status: 0 on success (including "nothing to do"), 1 on I/O error.
"""
import os
import struct
import sys
import time

ISO_SECTOR = 2048
ENTRY_SIZE = 32
DEFAULT_EPOCH = 1767229261  # 2026-01-01 01:01:01 UTC (same as ISO_EPOCH)


def u16(buf, off):
    return struct.unpack_from("<H", buf, off)[0]


def u32(buf, off):
    return struct.unpack_from("<I", buf, off)[0]


def find_boot_catalog(data):
    """Return the El Torito boot catalog LBA, or None."""
    total = len(data) // ISO_SECTOR
    for lba in range(16, min(total, 64)):
        vd = data[lba * ISO_SECTOR:(lba + 1) * ISO_SECTOR]
        if len(vd) < ISO_SECTOR or vd[1:6] != b"CD001":
            continue
        if vd[0] == 0 and vd[7:39].startswith(b"EL TORITO SPECIFICATION"):
            return u32(vd, 0x47)
    return None


def iter_boot_images(data, catalog_lba):
    """Yield (load_rba, load_sectors) for every bootable catalog entry."""
    off = catalog_lba * ISO_SECTOR
    if off + 64 > len(data):
        return
    cat = data[off:off + 4096]
    if cat[0] != 0x01 or cat[30:32] != b"\x55\xaa":
        return
    pos = 32
    while pos + ENTRY_SIZE <= len(cat):
        ent = cat[pos:pos + ENTRY_SIZE]
        head = ent[0]
        if head in (0x90, 0x91, 0x92, 0x93):
            # Section header; the boot entries of that platform follow.
            pos += ENTRY_SIZE
            continue
        if head == 0x88:
            count = u16(ent, 6)
            rba = u32(ent, 8)
            yield rba, count
        elif head == 0x00:
            # No more entries in this catalog.
            break
        pos += ENTRY_SIZE


def looks_like_fat(img):
    if len(img) < 512 or img[510:512] != b"\x55\xaa":
        return False
    fs = img[54:62]
    fs32 = img[82:90]
    return (fs.startswith(b"FAT") or fs.startswith(b"MSDO")
            or fs32.startswith(b"FAT"))


def normalize_fat_image(data, img_off, img_len):
    """Zero free clusters of the FAT image at [img_off, img_off+img_len).

    Returns (clusters_zeroed, bytes_zeroed, description).  Raises ValueError
    when the BPB is not a supported FAT layout (the caller leaves the ISO
    alone in that case).
    """
    img = data[img_off:img_off + img_len]
    if not looks_like_fat(img):
        raise ValueError("not a FAT boot sector")

    bps = u16(img, 11)
    spc = img[13]
    reserved = u16(img, 14)
    nfats = img[16]
    root_entries = u16(img, 17)
    tot16 = u16(img, 19)
    fatsz16 = u16(img, 22)
    tot32 = u32(img, 32)
    fatsz32 = u32(img, 36)

    if bps not in (512, 1024, 2048, 4096) or spc == 0 or nfats == 0:
        raise ValueError("bad BPB geometry")
    total = tot16 if tot16 else tot32
    fatsz = fatsz16 if fatsz16 else fatsz32
    if total == 0 or fatsz == 0:
        raise ValueError("bad total/FAT size")
    root_dir_sectors = ((root_entries * 32) + bps - 1) // bps
    first_data = reserved + nfats * fatsz + root_dir_sectors
    if first_data >= total:
        raise ValueError("bad data area start")
    data_sectors = total - first_data
    clusters = data_sectors // spc
    if clusters < 1:
        raise ValueError("no data clusters")
    if clusters < 4085:
        bits = 12
    elif clusters < 65525:
        bits = 16
    else:
        bits = 28
    fat_off = reserved * bps
    fat_len = fatsz * bps
    if fat_off + fat_len > len(img):
        raise ValueError("FAT outside image")
    fat = img[fat_off:fat_off + fat_len]

    def fat_value(n):
        if bits == 12:
            p = n + (n >> 1)
            if p + 1 >= len(fat):
                return 0xFFF
            w = fat[p] | (fat[p + 1] << 8)
            return ((w >> 4) & 0xFFF) if (n & 1) else (w & 0xFFF)
        if bits == 16:
            p = n * 2
            return u16(fat, p) if p + 2 <= len(fat) else 0xFFFF
        p = n * 4
        return (u32(fat, p) & 0x0FFFFFFF) if p + 4 <= len(fat) else 0x0FFFFFFF

    zeroed_clusters = 0
    zeroed_bytes = 0
    for cl in range(2, clusters + 2):
        if fat_value(cl) != 0:
            continue                       # allocated (or reserved/bad/EOC)
        start = first_data * bps + (cl - 2) * spc * bps
        length = spc * bps
        if start + length > img_len:
            continue
        abs_off = img_off + start
        chunk = data[abs_off:abs_off + length]
        if any(chunk):
            data[abs_off:abs_off + length] = b"\x00" * length
            zeroed_bytes += length
            zeroed_clusters += 1
    desc = "FAT%d bps=%d spc=%d clusters=%d" % (bits, bps, spc, clusters)
    return zeroed_clusters, zeroed_bytes, desc, total * bps


def iso_epoch_stamp(epoch):
    """The 7-byte ISO9660 binary date for @epoch in UTC (GMT offset 0)."""
    tm = time.gmtime(epoch)
    return bytes((tm.tm_year - 1900, tm.tm_mon, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec, 0))


def normalize_sua(data, start, end, stamp, ce_queue, used=None):
    """Pin every Rock Ridge TF timestamp in the System Use area [start,end).

    Returns the number of 7-byte dates changed.  CE continuation areas are
    queued for a separate pass (they are shared by several records)."""
    changed = 0
    p = start
    while p + 4 <= end:
        sig = bytes(data[p:p + 2])
        ln = data[p + 2]
        if ln < 4 or p + ln > end:
            break
        if sig == b"TF" and ln >= 5:
            flags = data[p + 4]
            q = p + 5
            for bit in range(7):
                if flags & (1 << bit):
                    if q + 7 <= p + ln:
                        if bytes(data[q:q + 7]) != stamp:
                            data[q:q + 7] = stamp
                            changed += 1
                    q += 7
        elif sig == b"CE" and ln >= 28:
            ce_lba = u32(data, p + 4)
            ce_off = u32(data, p + 12)
            ce_len = u32(data, p + 20)
            if ce_len > 0:
                ce_queue.append((ce_lba * ISO_SECTOR + ce_off, ce_len))
                if used is not None:
                    used.append((ce_lba, (ce_len + ISO_SECTOR - 1) // ISO_SECTOR))
        p += ln
    return changed


def normalize_iso_tree_dates(data, stamp, used=None):
    """Pin ISO9660 directory recording dates and Rock Ridge TF timestamps.

    grub-mkrescue creates a few helper files/directories (/.disk/..., /System)
    in its private staging directory at build time; their mtimes are "now"
    and xorriso copies them into the directory records even when
    SOURCE_DATE_EPOCH pins the volume dates.  Rewriting only the date fields
    of the existing records makes the image independent of that clock input.
    Both the primary and any supplementary (Joliet) directory trees are
    walked."""
    changed = 0
    roots = []
    for lba in range(16, min(len(data) // ISO_SECTOR, 128)):
        vd = data[lba * ISO_SECTOR:(lba + 1) * ISO_SECTOR]
        if len(vd) < ISO_SECTOR or vd[1:6] != b"CD001":
            continue
        if vd[0] == 255:
            break
        if vd[0] in (1, 2):
            root_len = u32(vd, 156 + 10)
            roots.append((u32(vd, 156 + 2), root_len))
    stack = list(roots)
    seen_dirs = set()
    ce_queue = []
    seen_ce = set()
    while stack or ce_queue:
        if not stack:
            start, length = ce_queue.pop()
            key = (start, length)
            if key in seen_ce or length <= 0 or start < 0 or start + length > len(data):
                continue
            seen_ce.add(key)
            changed += normalize_sua(data, start, start + length, stamp, ce_queue, used)
            continue
        lba, size = stack.pop()
        key = (lba, size)
        if key in seen_dirs or size < 34:
            continue
        seen_dirs.add(key)
        off = lba * ISO_SECTOR
        end = min(off + size, len(data))
        if off + 34 > end:
            continue
        pos = off
        while pos + 34 <= end:
            rl = data[pos]
            if rl == 0:
                # Records never cross a 2048-byte sector boundary; a zero
                # length byte means padding up to the next sector.
                pos = ((pos // ISO_SECTOR) + 1) * ISO_SECTOR
                continue
            if rl < 34 or pos + rl > end:
                break
            if bytes(data[pos + 18:pos + 25]) != stamp:
                data[pos + 18:pos + 25] = stamp
                changed += 1
            name_len = data[pos + 32]
            flags = data[pos + 25]
            ext_lba = u32(data, pos + 2)
            ext_len = u32(data, pos + 10)
            if used is not None and ext_len > 0:
                used.append((ext_lba, (ext_len + ISO_SECTOR - 1) // ISO_SECTOR))
            sua = pos + 33 + name_len
            if (name_len & 1) == 0:        # padding byte after even-length id
                sua += 1
            if sua < pos + rl:
                changed += normalize_sua(data, sua, pos + rl, stamp, ce_queue, used)
            if flags & 0x02:               # directory record
                if not (name_len == 1 and data[pos + 33] in (0, 1)):
                    if ext_len >= 34:
                        stack.append((ext_lba, ext_len))
            pos += rl
    return changed


def main(argv):
    if len(argv) not in (2, 3):
        print("usage: normalize_iso.py <os.iso> [epoch]", file=sys.stderr)
        return 2
    path = argv[1]
    epoch = int(argv[2]) if len(argv) == 3 else int(
        os.environ.get("SOURCE_DATE_EPOCH", DEFAULT_EPOCH))
    try:
        with open(path, "rb") as fh:
            data = bytearray(fh.read())
    except OSError as exc:
        print("normalize_iso: cannot read %s: %s" % (path, exc), file=sys.stderr)
        return 1

    catalog = find_boot_catalog(data)
    if catalog is None:
        print("normalize_iso: no El Torito catalog in %s (left untouched)" % path)
        return 0

    touched = False
    stamp = iso_epoch_stamp(epoch)
    used = []
    n_dates = normalize_iso_tree_dates(data, stamp, used)
    if n_dates:
        print("normalize_iso: pinned %d ISO/Rock Ridge date field(s) to epoch %d"
              % (n_dates, epoch))
        touched = True

    boots = list(iter_boot_images(data, catalog))
    used.append((catalog, 1))
    for rba, load_sectors in boots:
        if rba and load_sectors:
            used.append((rba, (load_sectors * 512 + ISO_SECTOR - 1) // ISO_SECTOR))
    done = set()
    fat_images = []
    for rba, load_sectors in boots:
        img_off = rba * ISO_SECTOR
        if rba == 0 or rba in done or img_off + 512 > len(data):
            continue
        done.add(rba)
        # The FAT image size comes from its BPB; load_sectors is only used as
        # an upper bound sanity check (grub-mkrescue fills it with the whole
        # efi.img length in 512-byte sectors).
        cap = min(len(data) - img_off,
                  load_sectors * 512 if load_sectors else len(data) - img_off)
        if cap < 4096 or not looks_like_fat(data[img_off:img_off + cap]):
            continue
        try:
            ncl, nbytes, desc, img_bytes = normalize_fat_image(data, img_off, cap)
        except (ValueError, struct.error) as exc:
            print("normalize_iso: EFI image at LBA %d skipped (%s)" % (rba, exc))
            continue
        fat_images.append((rba, img_bytes))
        print("normalize_iso: efi.img at LBA %d (%s): %d free cluster(s), %d byte(s) zeroed"
              % (rba, desc, ncl, nbytes))
        if nbytes:
            touched = True

    # grub-mkrescue/xorriso leaves an unallocated gap after the EFI FAT
    # image (e.g. LBA 1513..1614 in the standard build).  The bytes written
    # there are stale library/process memory and vary between runs.  Nothing
    # in the ISO refers to them: zero the gap up to the next extent that the
    # directory tree / boot catalog / CE areas actually use.
    occupied_starts = sorted(set(l for l, b in used if b > 0))
    for rba, img_bytes in fat_images:
        end_sector = rba + (img_bytes + ISO_SECTOR - 1) // ISO_SECTOR
        next_used = None
        for l in occupied_starts:
            if l > end_sector:
                next_used = l
                break
        if next_used is None or next_used <= end_sector:
            continue
        gs = end_sector * ISO_SECTOR
        ge = min(next_used * ISO_SECTOR, len(data))
        if ge > gs and any(data[gs:ge]):
            data[gs:ge] = b"\x00" * (ge - gs)
            print("normalize_iso: zeroed %d unallocated padding sector(s) after efi.img (LBA %d..%d)"
                  % (next_used - end_sector, end_sector, next_used - 1))
            touched = True

    if touched:
        tmp = path + ".normalize.tmp"
        try:
            with open(tmp, "wb") as fh:
                fh.write(data)
            os.replace(tmp, path)
        except OSError as exc:
            print("normalize_iso: cannot write %s: %s" % (path, exc), file=sys.stderr)
            try:
                os.unlink(tmp)
            except OSError:
                pass
            return 1
    else:
        print("normalize_iso: no free-cluster residue found (idempotent no-op)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
