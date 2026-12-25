/*
 * squashfs.c - Squashfs 4.0 read-only filesystem driver for AuroraOS
 *
 * Implements a read-only Squashfs driver that integrates with the VFS.
 * Supports:
 *   - Superblock reading and verification
 *   - Metadata decompression (zlib)
 *   - Inode table reading (basic and extended inode types)
 *   - Directory traversal
 *   - File content reading (with zlib decompression of data blocks)
 *   - Fragment handling
 *
 * Includes a simplified zlib inflate decompressor for data blocks.
 * Block device I/O is abstracted through struct block_device.
 */
#include "squashfs.h"
#include "fs.h"
#include "vfs.h"
#include "block_dev.h"
#include "mb2_modules.h"       /* S6: image delivery as a Multiboot2 module */
#include "include/log.h"
#include "include/errno.h"
#include "include/selftest.h"  /* S6: squashfs_mount_selftest results */
#include "include/string.h"
#include "mem.h"

/* Forward declarations of VFS ops tables */
static struct file_ops squashfs_file_ops;
static struct file_ops squashfs_dir_ops;

/*
 * FIXED (v4.11.0): P1-18 — Squashfs 4.0 symlink inode layouts.  The shared
 * squashfs.h carries the common/basic structures but had no symlink type, so
 * symlink inodes fell through to the "unknown type" default branch and became
 * zero-length regular files: `cat <link>` produced nothing and path
 * resolution through a link reported ENOENT.
 */
struct squashfs_symlink_inode {
    struct squashfs_base_inode base;
    uint32_t symlink_size;       /* target length including the trailing NUL */
    /* Followed by char symlink[symlink_size] */
} __attribute__((packed));

struct squashfs_lsymlink_inode {
    struct squashfs_base_inode base;
    uint32_t nlink;
    uint32_t symlink_size;       /* target length including the trailing NUL */
    /* Followed by char symlink[symlink_size] then the 32-bit xattr index */
} __attribute__((packed));

/* ================================================================
 * Bitstream reader for inflate
 * ================================================================ */

struct bitstream {
    const uint8_t *data;
    uint32_t       size;       /* Total bytes */
    uint32_t       byte_pos;   /* Current byte position */
    uint32_t       bit_pos;    /* Current bit position within current byte (0-7) */
    /* FIXED (v4.6.0): RPT-§10.6 — truncation must be an error, not a silent
     * stream of zero bits (which made a corrupt block decode to garbage). */
    int            error;
};

static void bs_init(struct bitstream *bs, const uint8_t *data, uint32_t size) {
    bs->data = data;
    bs->size = size;
    bs->byte_pos = 0;
    bs->bit_pos = 0;
    bs->error = 0;
}

static uint32_t bs_read_bits(struct bitstream *bs, int nbits) {
    uint32_t result = 0;
    for (int i = 0; i < nbits; i++) {
        if (bs->byte_pos >= bs->size) {
            bs->error = 1;
            return result;
        }
        uint32_t bit = (bs->data[bs->byte_pos] >> bs->bit_pos) & 1;
        result |= (bit << i);
        bs->bit_pos++;
        if (bs->bit_pos >= 8) {
            bs->bit_pos = 0;
            bs->byte_pos++;
        }
    }
    return result;
}

static void bs_align_byte(struct bitstream *bs) {
    if (bs->bit_pos > 0) {
        bs->bit_pos = 0;
        bs->byte_pos++;
    }
}

static uint32_t bs_bytes_read(const struct bitstream *bs)
    __attribute__((unused)); /* debug/stat helper for the decompressor */
static uint32_t bs_bytes_read(const struct bitstream *bs) {
    return bs->byte_pos + (bs->bit_pos > 0 ? 1 : 0);
}

/* ================================================================
 * Simplified inflate decompressor
 *
 * Supports:
 *   - Stored blocks (BTYPE=0)
 *   - Fixed Huffman blocks (BTYPE=1)
 *   - Dynamic Huffman blocks (BTYPE=2) - basic support
 *
 * This is a minimal implementation sufficient for most Squashfs images.
 * ================================================================ */

/* Huffman code tree (up to 288 literal/length codes + 32 distance codes) */
#define MAX_HUFFMAN_CODES  288
#define MAX_DIST_CODES     32
#define MAX_CODE_LEN       15

struct huffman_tree {
    /* Canonical Huffman: sorted by code length, then by symbol */
    uint16_t symbols[MAX_HUFFMAN_CODES];
    uint16_t codes[MAX_HUFFMAN_CODES];
    uint8_t  lengths[MAX_HUFFMAN_CODES];
    uint16_t count;
    /* Lookup table: for each code length, the starting code */
    uint16_t max_code[MAX_CODE_LEN + 1];
    uint16_t min_code[MAX_CODE_LEN + 1];
    int16_t  val_ptrs[MAX_CODE_LEN + 1];  /* index into symbols[] */
};

static void huffman_build(struct huffman_tree *tree,
                          const uint8_t *lengths, int count) {
    int i;
    uint16_t bl_count[MAX_CODE_LEN + 1];

    memset(bl_count, 0, sizeof(bl_count));
    tree->count = 0;

    /* Count the number of codes for each length */
    for (i = 0; i < count; i++) {
        uint8_t len = lengths[i];
        if (len > 0) {
            bl_count[len]++;
            tree->symbols[tree->count] = (uint16_t)i;
            tree->lengths[tree->count] = len;
            tree->count++;
        }
    }

    /* Sort by code length, then by symbol value within same length */
    for (i = 0; i < (int)tree->count; i++) {
        for (int j = i + 1; j < (int)tree->count; j++) {
            if (tree->lengths[j] < tree->lengths[i] ||
                (tree->lengths[j] == tree->lengths[i] &&
                 tree->symbols[j] < tree->symbols[i])) {
                uint8_t tl = tree->lengths[i];
                tree->lengths[i] = tree->lengths[j];
                tree->lengths[j] = tl;
                uint16_t ts = tree->symbols[i];
                tree->symbols[i] = tree->symbols[j];
                tree->symbols[j] = ts;
            }
        }
    }

    /* Generate canonical codes */
    uint16_t code = 0;
    for (int len = 1; len <= MAX_CODE_LEN; len++) {
        if (bl_count[len] > 0) {
            tree->min_code[len] = code;
            tree->val_ptrs[len] = 0;
            /* Find first symbol with this length */
            for (i = 0; i < (int)tree->count; i++) {
                if (tree->lengths[i] == len) {
                    tree->val_ptrs[len] = (int16_t)i;
                    break;
                }
            }
            tree->max_code[len] = code + bl_count[len] - 1;
            code = (uint16_t)((code + bl_count[len]) << 1);
        } else {
            /* FIXED (v4.6.0): RPT-§10.6 — an unused code length must never
             * match.  The old 0xFFFF sentinel made `code <= max_code` true
             * for every prefix, so the first symbol of every fixed-Huffman
             * block (and of any tree with a missing length) decoded wrong —
             * real mksquashfs images were unreadable.  val_ptrs[len] == -1
             * is the "no such length" marker used by huffman_decode(). */
            tree->max_code[len] = 0;
            tree->min_code[len] = 0xFFFF;
            tree->val_ptrs[len] = -1;
        }
    }
}

static int huffman_decode(struct huffman_tree *tree, struct bitstream *bs) {
    uint16_t code = 0;
    for (int len = 1; len <= MAX_CODE_LEN; len++) {
        uint32_t bit = bs_read_bits(bs, 1);
        if (bs->error) return -1;
        code = (uint16_t)((code << 1) | bit);
        if (tree->val_ptrs[len] >= 0 &&
            code >= tree->min_code[len] && code <= tree->max_code[len]) {
            int idx = tree->val_ptrs[len] + (code - tree->min_code[len]);
            if (idx >= 0 && idx < (int)tree->count) {
                return tree->symbols[idx];
            }
            return -1;
        }
    }
    return -1;
}

/* Fixed Huffman code lengths for literal/length alphabet (RFC 1951) */
static void build_fixed_ll_tree(struct huffman_tree *tree) {
    uint8_t lengths[288];
    int i;
    for (i = 0; i <= 143; i++) lengths[i] = 8;
    for (i = 144; i <= 255; i++) lengths[i] = 9;
    for (i = 256; i <= 279; i++) lengths[i] = 7;
    for (i = 280; i <= 287; i++) lengths[i] = 8;
    huffman_build(tree, lengths, 288);
}

static void build_fixed_dist_tree(struct huffman_tree *tree) {
    uint8_t lengths[32];
    for (int i = 0; i < 32; i++) lengths[i] = 5;
    huffman_build(tree, lengths, 32);
}

/* Length and distance base/extra bits tables (RFC 1951) */
static const uint16_t length_base[] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t length_extra[] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const uint16_t dist_base[] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289,
    16385, 24577
};
static const uint8_t dist_extra[] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* Code length alphabet order (RFC 1951) */
static const int cl_order[] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

/*
 * inflate: Decompress a raw deflate stream.
 * @in: compressed input data
 * @in_size: size of input data
 * @out: output buffer (must be pre-allocated)
 * @out_size: size of output buffer
 * Returns number of output bytes written, or 0 on error.
 */
static uint32_t inflate(const uint8_t *in, uint32_t in_size,
                        uint8_t *out, uint32_t out_size) {
    struct bitstream bs;
    bs_init(&bs, in, in_size);

    uint32_t out_pos = 0;
    int bfinal;

    do {
        bfinal = (int)bs_read_bits(&bs, 1);
        int btype = (int)bs_read_bits(&bs, 2);
        if (bs.error) return 0;

        if (btype == 0) {
            /* Stored block (no compression) */
            bs_align_byte(&bs);
            if (bs.byte_pos + 4 > in_size) return 0;
            uint16_t len = (uint16_t)in[bs.byte_pos] |
                           ((uint16_t)in[bs.byte_pos + 1] << 8);
            uint16_t nlen = (uint16_t)in[bs.byte_pos + 2] |
                            ((uint16_t)in[bs.byte_pos + 3] << 8);
            if (len != (uint16_t)(~nlen & 0xFFFF)) return 0;
            bs.byte_pos += 4;

            if (out_pos + len > out_size) return 0;
            if (bs.byte_pos + len > in_size) return 0;
            memcpy(out + out_pos, in + bs.byte_pos, len);
            out_pos += len;
            bs.byte_pos += len;
        } else if (btype == 1 || btype == 2) {
            /* Fixed Huffman (btype==1) or Dynamic Huffman (btype==2) */
            struct huffman_tree ll_tree, dist_tree;

            if (btype == 1) {
                build_fixed_ll_tree(&ll_tree);
                build_fixed_dist_tree(&dist_tree);
            } else {
                /* Dynamic Huffman */
                int hlit = (int)bs_read_bits(&bs, 5) + 257;
                int hdist = (int)bs_read_bits(&bs, 5) + 1;
                int hclen = (int)bs_read_bits(&bs, 4) + 4;
                if (bs.error) return 0;

                if (hlit > 288 || hdist > 32) return 0;

                uint8_t cl_lengths[19];
                memset(cl_lengths, 0, sizeof(cl_lengths));
                for (int i = 0; i < hclen; i++) {
                    cl_lengths[cl_order[i]] = (uint8_t)bs_read_bits(&bs, 3);
                }
                if (bs.error) return 0;

                struct huffman_tree cl_tree;
                huffman_build(&cl_tree, cl_lengths, 19);

                uint8_t ll_lengths[288];
                uint8_t dist_lengths[32];
                memset(ll_lengths, 0, sizeof(ll_lengths));
                memset(dist_lengths, 0, sizeof(dist_lengths));

                int total_syms = hlit + hdist;
                int sym_idx = 0;
                while (sym_idx < total_syms) {
                    int sym = huffman_decode(&cl_tree, &bs);
                    if (sym < 0) return 0;

                    if (sym < 16) {
                        if (sym_idx < hlit)
                            ll_lengths[sym_idx] = (uint8_t)sym;
                        else
                            dist_lengths[sym_idx - hlit] = (uint8_t)sym;
                        sym_idx++;
                    } else if (sym == 16) {
                        if (sym_idx == 0) return 0;
                        int repeat = (int)bs_read_bits(&bs, 2) + 3;
                        uint8_t prev = (sym_idx <= hlit) ?
                            ll_lengths[sym_idx - 1] :
                            dist_lengths[sym_idx - hlit - 1];
                        for (int r = 0; r < repeat && sym_idx < total_syms; r++) {
                            if (sym_idx < hlit)
                                ll_lengths[sym_idx] = prev;
                            else
                                dist_lengths[sym_idx - hlit] = prev;
                            sym_idx++;
                        }
                    } else if (sym == 17) {
                        int repeat = (int)bs_read_bits(&bs, 3) + 3;
                        for (int r = 0; r < repeat && sym_idx < total_syms; r++) {
                            if (sym_idx < hlit)
                                ll_lengths[sym_idx] = 0;
                            else
                                dist_lengths[sym_idx - hlit] = 0;
                            sym_idx++;
                        }
                    } else if (sym == 18) {
                        int repeat = (int)bs_read_bits(&bs, 7) + 11;
                        for (int r = 0; r < repeat && sym_idx < total_syms; r++) {
                            if (sym_idx < hlit)
                                ll_lengths[sym_idx] = 0;
                            else
                                dist_lengths[sym_idx - hlit] = 0;
                            sym_idx++;
                        }
                    }
                }

                huffman_build(&ll_tree, ll_lengths, hlit);
                huffman_build(&dist_tree, dist_lengths, hdist);
            }

            /* Decode literal/length and distance codes */
            int done = 0;
            while (!done) {
                int sym = huffman_decode(&ll_tree, &bs);
                if (sym < 0) return 0;

                if (sym < 256) {
                    /* Literal byte */
                    if (out_pos >= out_size) return 0;
                    out[out_pos++] = (uint8_t)sym;
                } else if (sym == 256) {
                    /* End of block */
                    done = 1;
                } else {
                    /* Length value */
                    int len_idx = sym - 257;
                    if (len_idx < 0 || len_idx >= 29) return 0;
                    uint32_t length = length_base[len_idx];
                    int extra = length_extra[len_idx];
                    if (extra > 0) {
                        length += bs_read_bits(&bs, extra);
                        if (bs.error) return 0;
                    }

                    /* Distance */
                    int dist_sym = huffman_decode(&dist_tree, &bs);
                    if (dist_sym < 0 || dist_sym >= 30) return 0;
                    uint32_t dist = dist_base[dist_sym];
                    extra = dist_extra[dist_sym];
                    if (extra > 0) {
                        dist += bs_read_bits(&bs, extra);
                        if (bs.error) return 0;
                    }

                    if (dist > out_pos) return 0;
                    if (out_pos + length > out_size) return 0;

                    /* Copy from output buffer (LZ77 back-reference) */
                    uint32_t src = out_pos - dist;
                    for (uint32_t i = 0; i < length; i++) {
                        out[out_pos++] = out[src++];
                    }
                }
            }
        } else {
            /* Invalid block type */
            return 0;
        }
    } while (!bfinal);

    return out_pos;
}

/*
 * zlib_decompress: Decompress zlib-wrapped deflate data.
 * Skips the 2-byte zlib header and verifies the 4-byte Adler-32 trailer.
 * @in: compressed input (zlib format)
 * @in_size: size of compressed data
 * @out: output buffer
 * @out_size: expected uncompressed size
 * Returns number of output bytes, or 0 on error.
 */
static uint32_t adler32(const uint8_t *p, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; i++) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static uint32_t zlib_decompress(const uint8_t *in, uint32_t in_size,
                                uint8_t *out, uint32_t out_size) {
    if (in_size < 6) return 0;

    /* Check zlib header: CMF and FLG */
    uint8_t cmf = in[0];
    uint8_t flg = in[1];
    uint8_t cm = cmf & 0x0F;

    if (cm != 8) {
        /* Not deflate compression */
        return 0;
    }
    /* zlib window size must fit our 8K metadata / <=1M data blocks. */
    if (cmf >> 4 > 7) return 0;

    /* Check header checksum: (CMF*256 + FLG) % 31 == 0 */
    if (((uint16_t)cmf * 256 + flg) % 31 != 0) {
        return 0;
    }

    /* FIXED (v4.6.0): RPT-§10.6 — a preset dictionary cannot be provided by
     * squashfs.  The old code skipped the dictionary ID and inflated the
     * stream anyway, producing silently wrong data. */
    if (flg & 0x20) return 0;

    /* Decompress the deflate stream */
    uint32_t result = inflate(in + 2, in_size - 2 - 4, out, out_size);
    if (result == 0) return 0;

    /* FIXED (v4.6.0): RPT-§10.6 — verify the Adler-32 trailer instead of
     * trusting the decompressor output. */
    uint32_t stored = ((uint32_t)in[in_size - 4] << 24) |
                      ((uint32_t)in[in_size - 3] << 16) |
                      ((uint32_t)in[in_size - 2] << 8) |
                      (uint32_t)in[in_size - 1];
    if (stored != adler32(out, result)) {
        log_printf(LOG_LEVEL_WARN, "squashfs: zlib Adler-32 mismatch\n");
        return 0;
    }
    return result;
}

/* ================================================================
 * Block device helpers
 * ================================================================ */

static int read_bytes(struct block_device *bdev, uint64_t offset,
                      uint32_t size, void *buf) {
    /* FIXED (v4.6.0): RPT-§10.6/§10.7 — 512 was hardcoded as the sector size;
     * derive it from the device and pass the exact buffer length. */
    if (!bdev || !buf || size == 0) return -EINVAL;
    uint32_t dev_bs = bdev->block_size;
    if (dev_bs == 0) return -EINVAL;
    uint64_t sector = offset / dev_bs;
    uint32_t sector_off = (uint32_t)(offset % dev_bs);
    uint64_t bytes_needed = (uint64_t)sector_off + size;
    uint64_t sectors = (bytes_needed + dev_bs - 1) / dev_bs;
    if (sectors == 0 || sectors > UINT32_MAX || sectors > SIZE_MAX / dev_bs)
        return -EINVAL;

    size_t alloc = (size_t)sectors * dev_bs;
    uint8_t *temp = (uint8_t *)kmalloc(alloc);
    if (!temp) return -ENOMEM;

    if (block_dev_read(bdev, temp, sector, (int)sectors, alloc) < 0) {
        kfree(temp);
        return -EIO;
    }

    memcpy(buf, temp + sector_off, size);
    kfree(temp);
    return 0;
}

/* ================================================================
 * Metadata reading
 * ================================================================ */

/*
 * Read a metadata block from the Squashfs archive.
 * Metadata is stored in 8KB compressed blocks.
 * Returns the uncompressed data (caller must kfree), or NULL on error.
 */
static uint8_t *squashfs_read_metadata(struct squashfs_sb_info *sbi,
                                       uint64_t offset, uint32_t *out_size,
                                       uint32_t *out_disk_size) {
    uint32_t meta_block_size = 8192;
    uint16_t size_field;

    /* Read the 2-byte size field */
    if (read_bytes(sbi->bdev, offset, 2, &size_field) < 0)
        return NULL;

    int compressed = !(size_field & 0x8000);
    uint32_t size = size_field & 0x7FFF;
    if (out_disk_size) *out_disk_size = 2 + size;

    if (size == 0) {
        if (out_size) *out_size = 0;
        return NULL;
    }

    /* FIXED (v4.6.0): RPT-§4.13 — a metadata block is at most 8 KiB; a
     * compressed size larger than that is forged/corrupt input and cannot be
     * a valid block.  This is also what made the old "fall back to reading
     * it as uncompressed" path overflow uncomp_buf (kmalloc(8192) but
     * size up to 32767). */
    if (size > meta_block_size) {
        log_printf(LOG_LEVEL_ERR,
                   "squashfs: metadata size %u exceeds %u\n", size,
                   meta_block_size);
        return NULL;
    }

    if (compressed) {
        uint32_t uncomp_size = meta_block_size;
        uint8_t *comp_buf = (uint8_t *)kmalloc(size);
        uint8_t *uncomp_buf = (uint8_t *)kmalloc(uncomp_size);
        if (!comp_buf || !uncomp_buf) {
            if (comp_buf) kfree(comp_buf);
            if (uncomp_buf) kfree(uncomp_buf);
            return NULL;
        }

        if (read_bytes(sbi->bdev, offset + 2, size, comp_buf) < 0) {
            kfree(comp_buf);
            kfree(uncomp_buf);
            return NULL;
        }

        uint32_t result = zlib_decompress(comp_buf, size,
                                          uncomp_buf, uncomp_size);
        kfree(comp_buf);

        /* FIXED (v4.6.0): RPT-§4.13 — NO fallback to "treat it as
         * uncompressed": that path copied up to 32767 attacker-controlled
         * bytes into an 8192-byte heap buffer.  A failed inflate is an I/O
         * error, full stop. */
        if (result == 0) {
            log_printf(LOG_LEVEL_ERR,
                       "squashfs: metadata decompression failed (size=%u)\n", size);
            kfree(uncomp_buf);
            return NULL;
        }

        if (out_size) *out_size = result;
        return uncomp_buf;
    } else {
        /* Uncompressed */
        uint8_t *buf = (uint8_t *)kmalloc(size);
        if (!buf) return NULL;

        if (read_bytes(sbi->bdev, offset + 2, size, buf) < 0) {
            kfree(buf);
            return NULL;
        }

        if (out_size) *out_size = size;
        return buf;
    }
}

/*
 * Read a data block from the Squashfs archive.
 * Data blocks use the block size from the superblock.
 */
static uint8_t *squashfs_read_data_block(struct squashfs_sb_info *sbi,
                                         uint64_t offset, uint32_t csize,
                                         uint32_t *out_size) {
    if (csize == 0) {
        /* Sparse block: all zeros */
        uint32_t bsize = sbi->sblk.block_size;
        uint8_t *buf = (uint8_t *)kmalloc(bsize);
        if (buf) {
            memset(buf, 0, bsize);
            if (out_size) *out_size = bsize;
        }
        return buf;
    }

    int compressed = !(csize & SQUASHFS_COMPRESSED_BIT);
    uint32_t actual_size = SQUASHFS_COMPRESSED_SIZE(csize);

    if (compressed) {
        uint32_t bsize = sbi->sblk.block_size;
        /* FIXED (v4.6.0): RPT-§10.6 — a compressed block can never be larger
         * than the uncompressed block size; reject forged sizes instead of
         * allocating/decompressing them. */
        if (actual_size == 0 || actual_size > bsize) {
            log_printf(LOG_LEVEL_ERR,
                       "squashfs: invalid compressed block size %u (block %u)\n",
                       actual_size, bsize);
            return NULL;
        }
        uint8_t *comp_buf = (uint8_t *)kmalloc(actual_size);
        uint8_t *uncomp_buf = (uint8_t *)kmalloc(bsize);
        if (!comp_buf || !uncomp_buf) {
            if (comp_buf) kfree(comp_buf);
            if (uncomp_buf) kfree(uncomp_buf);
            return NULL;
        }

        if (read_bytes(sbi->bdev, offset, actual_size, comp_buf) < 0) {
            kfree(comp_buf);
            kfree(uncomp_buf);
            return NULL;
        }

        uint32_t result = zlib_decompress(comp_buf, actual_size,
                                          uncomp_buf, bsize);
        kfree(comp_buf);

        if (result == 0) {
            kfree(uncomp_buf);
            return NULL;
        }

        if (out_size) *out_size = result;
        return uncomp_buf;
    } else {
        /* Uncompressed data block */
        uint8_t *buf = (uint8_t *)kmalloc(actual_size);
        if (!buf) return NULL;

        if (read_bytes(sbi->bdev, offset, actual_size, buf) < 0) {
            kfree(buf);
            return NULL;
        }

        if (out_size) *out_size = actual_size;
        return buf;
    }
}

/* ================================================================
 * Superblock and inode reading
 * ================================================================ */

/*
 * squashfs_read_superblock: Read and verify the superblock.
 */
static int squashfs_read_superblock(struct squashfs_sb_info *sbi) {
    if (read_bytes(sbi->bdev, 0, sizeof(struct squashfs_superblock),
                   &sbi->sblk) < 0) {
        log_printf(LOG_LEVEL_ERR, "squashfs: failed to read superblock\n");
        return -EIO;
    }

    if (sbi->sblk.s_magic != SQUASHFS_MAGIC) {
        log_printf(LOG_LEVEL_ERR, "squashfs: invalid magic 0x%08x\n",
                   sbi->sblk.s_magic);
        return -EINVAL;
    }

    /*
     * FIXED (v4.1.8): Validate block_size from the superblock to prevent
     * integer overflow in block count calculations (num_blocks = (file_size +
     * block_size - 1) / block_size) and to prevent kmalloc with excessively
     * large or zero block sizes. Squashfs block_size is typically 4KB-1MB,
     * encoded as log2. (C-5: block size integer overflow)
     */
    if (sbi->sblk.block_size == 0 || sbi->sblk.block_size > (1U << 20) ||
        (sbi->sblk.block_size & (sbi->sblk.block_size - 1)) != 0 ||
        sbi->sblk.block_size < 4096) {
        log_printf(LOG_LEVEL_ERR, "squashfs: invalid block_size %u (max 1MB)\n",
                   sbi->sblk.block_size);
        return -EINVAL;
    }
    /* FIXED (v4.6.0): RPT-§10.6 — validate the rest of the superblock against
     * the device and the format version before trusting any offset from it. */
    if (sbi->sblk.block_log < 12 || sbi->sblk.block_log > 20 ||
        (uint32_t)(1u << sbi->sblk.block_log) != sbi->sblk.block_size) {
        log_printf(LOG_LEVEL_ERR, "squashfs: block_log %u inconsistent with size %u\n",
                   sbi->sblk.block_log, sbi->sblk.block_size);
        return -EINVAL;
    }
    if (sbi->sblk.major != 4 || sbi->sblk.minor != 0) {
        log_printf(LOG_LEVEL_ERR, "squashfs: unsupported version %u.%u\n",
                   sbi->sblk.major, sbi->sblk.minor);
        return -EINVAL;
    }
    if (sbi->sblk.compression != SQUASHFS_COMP_ZLIB) {
        /* This driver implements only zlib/deflate.  Silently trying to
         * inflate e.g. an LZ4/XZ image produced garbage or an infinite loop
         * of zeros; refuse the mount instead. */
        log_printf(LOG_LEVEL_ERR,
                   "squashfs: unsupported compression %u (only zlib supported)\n",
                   sbi->sblk.compression);
        return -EINVAL;
    }
    uint64_t dev_bytes = sbi->bdev->total_sectors *
                         (uint64_t)sbi->bdev->block_size;
    if (sbi->sblk.bytes_used == 0 || sbi->sblk.bytes_used > dev_bytes ||
        sbi->sblk.bytes_used < sizeof(struct squashfs_superblock)) {
        log_printf(LOG_LEVEL_ERR,
                   "squashfs: bytes_used %llu outside device (%llu bytes)\n",
                   (unsigned long long)sbi->sblk.bytes_used,
                   (unsigned long long)dev_bytes);
        return -EINVAL;
    }
    if (sbi->sblk.inode_table_start >= sbi->sblk.bytes_used ||
        sbi->sblk.directory_table_start >= sbi->sblk.bytes_used) {
        log_printf(LOG_LEVEL_ERR, "squashfs: table offsets outside archive\n");
        return -EINVAL;
    }
    if (sbi->sblk.fragment_table_start != UINT64_MAX &&
        (sbi->sblk.fragment_table_start == 0 ||
         sbi->sblk.fragment_table_start >= sbi->sblk.bytes_used)) {
        log_printf(LOG_LEVEL_ERR, "squashfs: fragment table offset invalid\n");
        return -EINVAL;
    }

    log_printf(LOG_LEVEL_INFO,
               "squashfs: version %u.%u, %u inodes, block_size=%u, "
               "compression=%u, bytes_used=%llu\n",
               sbi->sblk.major, sbi->sblk.minor,
               sbi->sblk.inode_count, sbi->sblk.block_size,
               sbi->sblk.compression, sbi->sblk.bytes_used);

    return 0;
}

/*
 * squashfs_read_inode: Read an inode from the inode table.
 * @sbi: filesystem private data
 * @inode_number: inode number (1-based, or use the raw offset)
 * @out_info: output inode info (caller must fill start_block, file_size, etc.)
 * Returns 0 on success, negative on error.
 *
 * Note: This function reads the inode from the inode table at the given
 * metadata offset. The caller is responsible for knowing the correct
 * metadata offset for the inode.
 */
/*
 * FIXED (v4.15.1): P3-9 — resolve a squashfs uid/gid index through the id
 * table (a sequence of metadata blocks holding little-endian u32 ids).
 * Out-of-range indices fall back to root (0) instead of rejecting an image.
 */
static uint32_t squashfs_id_resolve(struct squashfs_sb_info *sbi,
                                    uint16_t idx) {
    if (!sbi) return 0;
    if (idx >= sbi->sblk.no_ids) return 0;
    uint64_t off = sbi->sblk.id_table_start;
    uint32_t left = idx;
    for (int guard = 0; guard < 4096; guard++) {
        uint32_t usize = 0, dsize = 0;
        uint8_t *meta = squashfs_read_metadata(sbi, off, &usize, &dsize);
        if (!meta) break;
        uint32_t cnt = usize / 4;
        if (left < cnt) {
            const uint8_t *p = meta + (size_t)left * 4;
            uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            kfree(meta);
            return v;
        }
        left -= cnt;
        kfree(meta);
        if (dsize == 0) break;
        off += dsize;
    }
    return 0;
}

static int squashfs_read_inode_raw(struct squashfs_sb_info *sbi,
                                   uint64_t inode_ref,
                                   struct squashfs_inode_info *info,
                                   char **out_symlink_target) {
    if (out_symlink_target) *out_symlink_target = NULL;
    /* FIXED (v4.6.0): RPT-§10.6 — a Squashfs 4.0 inode reference is
     * (metadata-block offset relative to inode_table_start) << 16 |
     * (offset within the *uncompressed* metadata block).  The old code
     * treated the reference as an absolute archive offset and parsed at
     * offset 0, so real mksquashfs inode tables were read from the wrong
     * place. */
    uint64_t block_rel = inode_ref >> 16;
    uint32_t inode_off = (uint32_t)(inode_ref & 0xFFFF);
    if (block_rel > UINT64_MAX - sbi->sblk.inode_table_start) return -EIO;
    uint64_t meta_offset = sbi->sblk.inode_table_start + block_rel;
    if (meta_offset >= sbi->sblk.bytes_used) return -EIO;

    uint32_t meta_size = 0;
    uint8_t *meta = squashfs_read_metadata(sbi, meta_offset, &meta_size, NULL);
    if (!meta) return -EIO;

    if (inode_off > meta_size || meta_size - inode_off < 2) {
        kfree(meta);
        return -EIO;
    }
    uint8_t *inode_data = meta + inode_off;
    uint32_t avail = meta_size - inode_off;

    uint16_t inode_type = (uint16_t)inode_data[0] |
                          ((uint16_t)inode_data[1] << 8);
    info->inode_type = inode_type;
    info->inode_ref = inode_ref;
    info->uid_idx = 0;
    info->gid_idx = 0;

    switch (inode_type) {
    case SQUASHFS_REG_TYPE: {
        if (avail < sizeof(struct squashfs_reg_inode)) {
            kfree(meta);
            return -EIO;
        }
        struct squashfs_reg_inode *ri = (struct squashfs_reg_inode *)inode_data;
        info->mode = ri->mode;
        info->uid_idx = ri->uid;
        info->gid_idx = ri->gid;
        info->inode_number = ri->inode_number;
        info->is_dir = 0;
        uint64_t fsize = ri->file_size;
        if (fsize > UINT32_MAX) { kfree(meta); return -EFBIG; }
        if ((uint64_t)ri->start_block >= sbi->sblk.bytes_used &&
            fsize != 0) { kfree(meta); return -EIO; }
        info->start_block = ri->start_block;
        info->file_size = (uint32_t)fsize;
        info->fragment_index = ri->fragment;
        info->fragment_offset = ri->offset;
        info->block_count = 0;
        info->block_list = NULL;

        /* FIXED (v4.6.0): RPT-§10.6 — number of full data blocks.  When the
         * tail lives in a fragment (the normal mksquashfs layout) the tail
         * block is NOT in block_list; only the full blocks are. */
        uint32_t block_size = sbi->sblk.block_size;
        if (block_size == 0) { kfree(meta); return -EIO; }
        uint64_t nblocks;
        if (ri->fragment != SQUASHFS_FRAGMENT_INDEX_NONE &&
            (fsize % block_size) != 0) {
            nblocks = fsize / block_size;
        } else {
            nblocks = (fsize + block_size - 1) / block_size;
        }
        if (nblocks > UINT32_MAX) { kfree(meta); return -EFBIG; }
        info->block_count = (uint32_t)nblocks;

        if (nblocks > 0) {
            /* Bounds check: ensure block list fits within metadata buffer */
            if ((uint64_t)sizeof(struct squashfs_reg_inode) + nblocks * 4 >
                avail) {
                kfree(meta);
                return -EIO;
            }
            info->block_list = (uint32_t *)kmalloc((size_t)nblocks *
                                                   sizeof(uint32_t));
            if (!info->block_list) {
                kfree(meta);
                return -ENOMEM;
            }
            uint8_t *blist = inode_data + sizeof(struct squashfs_reg_inode);
            for (uint32_t i = 0; i < (uint32_t)nblocks; i++) {
                uint32_t e = ((uint32_t)blist[i * 4]) |
                             ((uint32_t)blist[i * 4 + 1] << 8) |
                             ((uint32_t)blist[i * 4 + 2] << 16) |
                             ((uint32_t)blist[i * 4 + 3] << 24);
                if (SQUASHFS_COMPRESSED_SIZE(e) > block_size) {
                    kfree(info->block_list);
                    info->block_list = NULL;
                    info->block_count = 0;
                    kfree(meta);
                    return -EIO;
                }
                info->block_list[i] = e;
            }
        }
        break;
    }
    case SQUASHFS_LREG_TYPE: {
        if (avail < sizeof(struct squashfs_lreg_inode)) {
            kfree(meta);
            return -EIO;
        }
        struct squashfs_lreg_inode *lri = (struct squashfs_lreg_inode *)inode_data;
        info->mode = lri->mode;
        info->uid_idx = lri->uid;
        info->gid_idx = lri->gid;
        info->inode_number = lri->inode_number;
        info->is_dir = 0;
        /* FIXED (v4.6.0): RPT-§10.6 — parse the real 64-bit fields instead of
         * the old misaligned struct (sparse/nlink/fragment/offset were read
         * four bytes early).  This driver represents sizes in 32 bits. */
        uint64_t fsize = lri->file_size;
        uint64_t sblock = lri->start_block;
        if (fsize > UINT32_MAX || sblock > UINT32_MAX) {
            kfree(meta);
            return -EFBIG;
        }
        if (sblock >= sbi->sblk.bytes_used && fsize != 0) {
            kfree(meta);
            return -EIO;
        }
        info->start_block = (uint32_t)sblock;
        info->file_size = (uint32_t)fsize;
        info->fragment_index = lri->fragment;
        info->fragment_offset = lri->offset;
        info->block_count = 0;
        info->block_list = NULL;

        uint32_t block_size = sbi->sblk.block_size;
        if (block_size == 0) { kfree(meta); return -EIO; }
        uint64_t nblocks;
        if (lri->fragment != SQUASHFS_FRAGMENT_INDEX_NONE &&
            (fsize % block_size) != 0) {
            nblocks = fsize / block_size;
        } else {
            nblocks = (fsize + block_size - 1) / block_size;
        }
        if (nblocks > UINT32_MAX) { kfree(meta); return -EFBIG; }
        info->block_count = (uint32_t)nblocks;

        if (nblocks > 0) {
            if ((uint64_t)sizeof(struct squashfs_lreg_inode) + nblocks * 4 >
                avail) {
                kfree(meta);
                return -EIO;
            }
            info->block_list = (uint32_t *)kmalloc((size_t)nblocks *
                                                   sizeof(uint32_t));
            if (!info->block_list) {
                kfree(meta);
                return -ENOMEM;
            }
            uint8_t *blist = inode_data + sizeof(struct squashfs_lreg_inode);
            for (uint32_t i = 0; i < (uint32_t)nblocks; i++) {
                uint32_t e = ((uint32_t)blist[i * 4]) |
                             ((uint32_t)blist[i * 4 + 1] << 8) |
                             ((uint32_t)blist[i * 4 + 2] << 16) |
                             ((uint32_t)blist[i * 4 + 3] << 24);
                if (SQUASHFS_COMPRESSED_SIZE(e) > block_size) {
                    kfree(info->block_list);
                    info->block_list = NULL;
                    info->block_count = 0;
                    kfree(meta);
                    return -EIO;
                }
                info->block_list[i] = e;
            }
        }
        break;
    }
    case SQUASHFS_DIR_TYPE: {
        if (avail < sizeof(struct squashfs_dir_inode)) {
            kfree(meta);
            return -EIO;
        }
        struct squashfs_dir_inode *di = (struct squashfs_dir_inode *)inode_data;
        info->mode = di->mode;
        info->uid_idx = di->uid;
        info->gid_idx = di->gid;
        info->inode_number = di->inode_number;
        info->start_block = di->start_block;
        info->file_size = di->file_size;
        info->is_dir = 1;
        info->block_list = NULL;
        info->block_count = 0;
        info->fragment_index = 0;
        info->fragment_offset = di->offset;
        break;
    }
    case SQUASHFS_LDIR_TYPE: {
        if (avail < sizeof(struct squashfs_ldir_inode)) {
            kfree(meta);
            return -EIO;
        }
        struct squashfs_ldir_inode *ldi = (struct squashfs_ldir_inode *)inode_data;
        info->mode = ldi->mode;
        info->uid_idx = ldi->uid;
        info->gid_idx = ldi->gid;
        info->inode_number = ldi->inode_number;
        info->start_block = ldi->start_block;
        info->file_size = ldi->file_size;
        info->is_dir = 1;
        info->block_list = NULL;
        info->block_count = 0;
        info->fragment_index = 0;
        info->fragment_offset = ldi->offset;
        break;
    }
    case SQUASHFS_SYMLINK_TYPE:
    case SQUASHFS_LSYMLINK_TYPE: {
        /*
         * FIXED (v4.11.0): P1-18 — parse the symlink target and hand it to the
         * VFS.  Without this branch SYMLINK/LSYMLINK inodes became empty
         * regular files (file_size 0, no symlink_target), so open()/readlink()
         * on any link in the image silently misbehaved.
         */
        uint32_t symlink_size = 0;
        uint32_t hdr_len = 0;
        if (inode_type == SQUASHFS_SYMLINK_TYPE) {
            if (avail < sizeof(struct squashfs_symlink_inode)) {
                kfree(meta);
                return -EIO;
            }
            const struct squashfs_symlink_inode *si =
                (const struct squashfs_symlink_inode *)inode_data;
            info->mode = si->base.mode;
            info->uid_idx = si->base.uid;
            info->gid_idx = si->base.gid;
            info->inode_number = si->base.inode_number;
            symlink_size = si->symlink_size;
            hdr_len = (uint32_t)sizeof(*si);
        } else {
            if (avail < sizeof(struct squashfs_lsymlink_inode)) {
                kfree(meta);
                return -EIO;
            }
            const struct squashfs_lsymlink_inode *lsi =
                (const struct squashfs_lsymlink_inode *)inode_data;
            info->mode = lsi->base.mode;
            info->uid_idx = lsi->base.uid;
            info->gid_idx = lsi->base.gid;
            info->inode_number = lsi->base.inode_number;
            symlink_size = lsi->symlink_size;
            hdr_len = (uint32_t)sizeof(*lsi);
        }
        /* A target cannot be empty and must lie inside the metadata block we
         * actually read (this driver reads metadata one block at a time; a
         * target crossing a metadata-block boundary is reported as corrupt
         * instead of being guessed from bytes that are not there). */
        if (symlink_size == 0 || symlink_size > 65535u ||
            (uint64_t)hdr_len + symlink_size > (uint64_t)avail) {
            kfree(meta);
            return -EIO;
        }
        if (out_symlink_target) {
            char *target = (char *)kmalloc((size_t)symlink_size + 1);
            if (!target) {
                kfree(meta);
                return -ENOMEM;
            }
            memcpy(target, inode_data + hdr_len, symlink_size);
            target[symlink_size] = '\0';
            /* The stored length normally includes the NUL; if it does not,
             * target[symlink_size] above already terminated the string. */
            *out_symlink_target = target;
        }
        info->is_dir = 0;
        info->file_size = 0;
        info->start_block = 0;
        info->block_list = NULL;
        info->block_count = 0;
        info->fragment_index = SQUASHFS_FRAGMENT_INDEX_NONE;
        info->fragment_offset = 0;
        break;
    }
    case SQUASHFS_BLKDEV_TYPE:
    case SQUASHFS_LBLKDEV_TYPE:
    case SQUASHFS_CHRDEV_TYPE:
    case SQUASHFS_LCHRDEV_TYPE:
    case SQUASHFS_FIFO_TYPE:
    case SQUASHFS_LFIFO_TYPE:
    case SQUASHFS_SOCKET_TYPE:
    case SQUASHFS_LSOCKET_TYPE:
    default:
        info->is_dir = 0;
        info->file_size = 0;
        info->start_block = 0;
        info->block_list = NULL;
        info->block_count = 0;
        info->fragment_index = SQUASHFS_FRAGMENT_INDEX_NONE;
        info->fragment_offset = 0;
        break;
    }

    info->uid = squashfs_id_resolve(sbi, info->uid_idx);
    info->gid = squashfs_id_resolve(sbi, info->gid_idx);
    kfree(meta);
    return 0;
}

/* ================================================================
 * Directory reading
 * ================================================================ */

/*
 * squashfs_read_directory: Read directory entries from a directory inode.
 * @sbi: filesystem private data
 * @info: directory inode info
 * @callback: called for each directory entry
 * @arg: user data passed to callback
 * Returns 0 on success, negative on error.
 *
 * The callback receives: (name, inode_offset, inode_type, arg)
 * and should return 0 to continue, or non-zero to stop.
 */
typedef int (*squashfs_dir_callback)(const char *name, uint64_t inode_ref,
                                     uint16_t type, void *arg);

static int squashfs_read_directory(struct squashfs_sb_info *sbi,
                                   struct squashfs_inode_info *info,
                                   squashfs_dir_callback callback,
                                   void *arg) {
    /* On-disk notes (verified against real mksquashfs 4.0 images):
     *   - the directory inode's start_block is relative to directory_table_start;
     *   - `offset` is where this listing STARTS inside the (uncompressed)
     *     metadata block; `file_size` is an UPPER BOUND on the listing length
     *     (mksquashfs can over-count it by a few padding bytes), so complete
     *     header/entry records are parsed and the bound is never trusted as an
     *     exact length;
     *   - dir_header.count is (entries - 1), dir_entry.size is (name_len - 1);
     *   - a listing can continue into the following metadata block. */
    uint32_t dir_size = info->file_size;
    uint64_t meta_offset = sbi->sblk.directory_table_start + info->start_block;
    if (sbi->sblk.directory_table_start == UINT64_MAX ||
        meta_offset >= sbi->sblk.bytes_used) return -EIO;

    uint32_t start_off = info->fragment_offset;
    if (dir_size == 0) return 0;
    if (dir_size > (1u << 20)) {
        log_printf(LOG_LEVEL_ERR, "squashfs: implausible directory size %u\n",
                   dir_size);
        return -EINVAL;
    }

    /* Directory table end: the first table that starts after this one. */
    uint64_t table_end = sbi->sblk.bytes_used;
    {
        const uint64_t starts[4] = {
            sbi->sblk.fragment_table_start,
            sbi->sblk.export_table_start,
            sbi->sblk.id_table_start,
            sbi->sblk.xattr_id_table_start
        };
        for (int i = 0; i < 4; i++) {
            if (starts[i] != UINT64_MAX && starts[i] > meta_offset &&
                starts[i] < table_end) {
                table_end = starts[i];
            }
        }
    }

    /* Read the listing bytes from (possibly compressed) metadata blocks. */
    uint8_t *dir_data = (uint8_t *)kmalloc(dir_size);
    if (!dir_data) return -ENOMEM;
    memset(dir_data, 0, dir_size);

    uint32_t read_pos = 0;
    uint64_t cur_offset = meta_offset;
    int first = 1;

    while (read_pos < dir_size) {
        uint32_t meta_size = 0;
        uint32_t disk_size = 0;
        uint8_t *block = squashfs_read_metadata(sbi, cur_offset, &meta_size,
                                                &disk_size);
        if (!block) {
            kfree(dir_data);
            return -EIO;
        }
        if (disk_size == 0) {   /* corrupt: no forward progress possible */
            kfree(block);
            kfree(dir_data);
            return -EIO;
        }

        uint32_t src_off = first ? start_off : 0;
        first = 0;
        if (src_off < meta_size) {
            uint32_t avail = meta_size - src_off;
            uint32_t to_copy = dir_size - read_pos;
            if (to_copy > avail) to_copy = avail;
            memcpy(dir_data + read_pos, block + src_off, to_copy);
            read_pos += to_copy;
        }

        /* FIXED (v4.6.0): RPT-§10.6 — the next metadata block is located
         * after the *on-disk* (possibly compressed) block, not after the
         * decompressed size. */
        cur_offset += disk_size;
        kfree(block);
        if (meta_size < 8192) break;      /* last metadata block of the table */
        if (cur_offset >= table_end) break;
    }
    if (read_pos < sizeof(struct squashfs_dir_header)) {
        log_printf(LOG_LEVEL_ERR,
                   "squashfs: directory listing unreadable (%u byte(s))\n",
                   (unsigned)read_pos);
        kfree(dir_data);
        return -EIO;
    }

    /* Parse the complete header/entry records (read_pos, not dir_size). */
    uint32_t pos = 0;
    while (pos + sizeof(struct squashfs_dir_header) <= read_pos) {
        const struct squashfs_dir_header *dh =
            (const struct squashfs_dir_header *)(dir_data + pos);
        uint32_t entries = dh->count + 1;   /* on-disk count = entries - 1 */
        if (entries > 256) {
            kfree(dir_data);
            return -EIO;
        }
        uint32_t dir_start = dh->start_block;
        pos += sizeof(struct squashfs_dir_header);

        for (uint32_t i = 0; i < entries; i++) {
            if (pos + sizeof(struct squashfs_dir_entry) > read_pos) {
                kfree(dir_data);
                return -EIO;
            }
            const struct squashfs_dir_entry *de =
                (const struct squashfs_dir_entry *)(dir_data + pos);
            /* on-disk `name_size` = name length - 1 (names are not NUL
             * terminated and are not padded). */
            uint32_t name_len = (uint32_t)de->name_size + 1;
            uint16_t inode_offset = de->offset;
            uint16_t entry_type = de->type;
            pos += sizeof(struct squashfs_dir_entry);

            if (name_len > 255 || pos + name_len > read_pos) {
                kfree(dir_data);
                return -EIO;
            }

            char name_buf[256];
            memcpy(name_buf, dir_data + pos, name_len);
            name_buf[name_len] = '\0';
            pos += name_len;

            /* FIXED (v4.6.0): RPT-§10.6 — build the 64-bit inode reference
             * (inode-table metadata block offset << 16 | in-block offset). */
            uint64_t inode_ref = ((uint64_t)dir_start << 16) | inode_offset;

            int ret = callback(name_buf, inode_ref, entry_type, arg);
            if (ret != 0) {
                kfree(dir_data);
                return ret;
            }
        }
    }

    kfree(dir_data);
    return 0;
}

/* ================================================================
 * Lookup callback data
 * ================================================================ */
struct squashfs_lookup_data {
    const char *name;
    struct squashfs_inode_info *found_info;
    int found;
};

static int squashfs_lookup_cb(const char *name, uint64_t inode_ref,
                              uint16_t type, void *arg) {
    struct squashfs_lookup_data *data = (struct squashfs_lookup_data *)arg;
    if (strcmp(name, data->name) == 0) {
        data->found = 1;
        /* We can't read the inode here because we don't have sbi */
        /* Store the reference for later */
        data->found_info->inode_ref = inode_ref;
        data->found_info->inode_type = type;
        return 1; /* Stop iteration */
    }
    return 0;
}

/*
 * squashfs_lookup: Look up a file by name in a directory.
 */
static int squashfs_lookup(struct squashfs_sb_info *sbi,
                           struct squashfs_inode_info *dir_info,
                           const char *name,
                           struct squashfs_inode_info *out_info,
                           char **out_symlink_target) {
    struct squashfs_lookup_data data;
    data.name = name;
    data.found_info = out_info;
    data.found = 0;
    memset(out_info, 0, sizeof(*out_info));

    int ret = squashfs_read_directory(sbi, dir_info, squashfs_lookup_cb, &data);
    if (ret < 0) return ret;
    if (!data.found) return -ENOENT;

    /* Read the actual inode info */
    out_info->sbi = sbi;
    return squashfs_read_inode_raw(sbi, out_info->inode_ref, out_info,
                                   out_symlink_target);
}

/* ================================================================
 * Directory stream reads (getdents64 / kernel shell `ls`)
 *
 * squashfs_dir_ops.read used to be NULL, so reading a squashfs directory
 * returned nothing: `ls /squashfs` printed "0 entries" and user-space
 * getdents64() failed even though lookup() worked.  This renders the same
 * ext2_dir_entry records that ramfs/ext2 produce (the syscall layer converts
 * them to linux_dirent64); "." and ".." are synthesised because squashfs
 * does not store them.  The byte offset is a position in this virtual
 * record stream, so large directories resume correctly across reads.
 * ================================================================ */

struct squashfs_dirent_state {
    uint8_t *out;
    size_t   used;
    size_t   count;
    off_t    stream_pos;   /* position in the virtual record stream */
    off_t    offset;       /* how much of the stream the caller already read */
    int      stop;
    int      full;         /* stopped because the caller buffer is too small */
};

/* squashfs inode type -> ext2 directory entry file type. */
static uint8_t squashfs_dirent_file_type(uint16_t inode_type) {
    switch (inode_type) {
    case SQUASHFS_DIR_TYPE:
    case SQUASHFS_LDIR_TYPE:
        return 2;   /* EXT2_FT_DIR */
    case SQUASHFS_SYMLINK_TYPE:
    case SQUASHFS_LSYMLINK_TYPE:
        return 7;   /* EXT2_FT_SYMLINK */
    case SQUASHFS_BLKDEV_TYPE:
    case SQUASHFS_LBLKDEV_TYPE:
        return 4;   /* EXT2_FT_BLKDEV */
    case SQUASHFS_CHRDEV_TYPE:
    case SQUASHFS_LCHRDEV_TYPE:
        return 3;   /* EXT2_FT_CHRDEV */
    default:
        return 1;   /* EXT2_FT_REG_FILE */
    }
}

/* Append one ext2_dir_entry record; returns 1 when the caller buffer is full. */
static int squashfs_emit_dirent(struct squashfs_dirent_state *st,
                                const char *name, size_t name_len,
                                uint8_t file_type) {
    size_t rec_len = (8 + name_len + 3) & ~3UL;
    off_t start = st->stream_pos;
    if (start < st->offset) {                 /* consumed by an earlier read */
        st->stream_pos = start + (off_t)rec_len;
        return 0;
    }
    if (st->used + rec_len > st->count) return 1;   /* no room: do not consume */

    uint8_t *p = st->out + st->used;
    p[0] = p[1] = p[2] = p[3] = 0;            /* synthetic d_ino */
    p[4] = (uint8_t)(rec_len & 0xFF);
    p[5] = (uint8_t)((rec_len >> 8) & 0xFF);
    p[6] = (uint8_t)name_len;
    p[7] = file_type;
    memcpy(p + 8, name, name_len);
    st->used += rec_len;
    st->stream_pos = start + (off_t)rec_len;
    return 0;
}

static int squashfs_readdir_cb(const char *name, uint64_t inode_ref,
                               uint16_t type, void *arg) {
    (void)inode_ref;
    struct squashfs_dirent_state *st = (struct squashfs_dirent_state *)arg;
    size_t name_len = strlen(name);
    if (name_len == 0 || name_len > 255) return 0;
    if (squashfs_emit_dirent(st, name, name_len,
                             squashfs_dirent_file_type(type))) {
        st->full = 1;                         /* buffer too small */
        st->stop = 1;
        return 1;                             /* stop iteration */
    }
    return 0;
}

static ssize_t squashfs_dir_read(struct file *filp, void *buf, size_t count,
                                 off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;
    struct squashfs_inode_info *info =
        (struct squashfs_inode_info *)filp->inode->priv;
    if (!info->is_dir) return -ENOTDIR;
    /*
     * FIXED (v4.11.0): P2-36 — "buffer too small" used to be reported as 0,
     * which user space treats as end-of-directory and silently loses entries.
     * A buffer that cannot hold even one record is EINVAL (getdents64
     * semantics); a buffer too small for the *next* record while records were
     * already emitted returns those records (the caller retries with a bigger
     * buffer).  Returning 0 now means only a true end of stream.
     */
    if (count < 16) return -EINVAL;

    struct squashfs_dirent_state st;
    memset(&st, 0, sizeof(st));
    st.out        = (uint8_t *)buf;
    st.count      = count;
    st.stream_pos = 0;          /* always walk the stream from its start and
                                 * skip what the caller already consumed */
    st.offset     = *offset;

    if (squashfs_emit_dirent(&st, ".", 1, 2)) { st.stop = 1; st.full = 1; }
    if (!st.stop && squashfs_emit_dirent(&st, "..", 2, 2)) {
        st.stop = 1;
        st.full = 1;
    }
    if (!st.stop) {
        int ret = squashfs_read_directory(info->sbi, info,
                                          squashfs_readdir_cb, &st);
        if (ret < 0 && st.used == 0) return ret;
    }
    *offset = st.stream_pos;
    if (st.used == 0) {
        /* Nothing emitted: either the stream really ended, or the caller's
         * buffer cannot hold the next record.  Distinguish the two so user
         * space never mistakes "buffer too small" for EOF. */
        return st.full ? -EINVAL : 0;
    }
    return (ssize_t)st.used;
}

/* ================================================================
 * File reading
 * ================================================================ */

/*
 * FIXED (v4.6.0): RPT-§10.6 — resolve a fragment table entry.  The fragment
 * table is two-level: an array of u64 metadata-block offsets at
 * sblk.fragment_table_start, followed by metadata blocks containing 16-byte
 * squashfs_fragment_entry records.  The old driver never read it, so any
 * file with a tail block in a fragment (the default mksquashfs layout) read
 * short.
 */
static int squashfs_read_fragment_entry(struct squashfs_sb_info *sbi,
                                        uint32_t index,
                                        struct squashfs_fragment_entry *out) {
    if (!sbi || !out) return -EINVAL;
    if (index >= sbi->sblk.frag_count) return -EINVAL;
    if (sbi->sblk.fragment_table_start == UINT64_MAX ||
        sbi->sblk.fragment_table_start == 0 ||
        sbi->sblk.fragment_table_start >= sbi->sblk.bytes_used)
        return -EINVAL;

    const uint64_t entries_per_meta =
        8192 / sizeof(struct squashfs_fragment_entry);
    uint64_t idx_block = (uint64_t)index / entries_per_meta;
    uint64_t entry_off = ((uint64_t)index % entries_per_meta) *
                         sizeof(struct squashfs_fragment_entry);

    uint64_t ptr_table_off = sbi->sblk.fragment_table_start + idx_block * 8;
    if (ptr_table_off + 8 > sbi->sblk.bytes_used) return -EIO;

    uint64_t meta_pos = 0;
    if (read_bytes(sbi->bdev, ptr_table_off, 8, &meta_pos) < 0) return -EIO;
    if (meta_pos == UINT64_MAX || meta_pos >= sbi->sblk.bytes_used) return -EIO;

    uint32_t meta_size = 0;
    uint8_t *meta = squashfs_read_metadata(sbi, meta_pos, &meta_size, NULL);
    if (!meta) return -EIO;

    if (entry_off + sizeof(struct squashfs_fragment_entry) > meta_size) {
        kfree(meta);
        return -EIO;
    }
    memcpy(out, meta + entry_off, sizeof(*out));
    kfree(meta);

    if (out->start_block >= sbi->sblk.bytes_used) return -EIO;
    return 0;
}

/*
 * squashfs_read_file: Read file content from a regular file inode.
 */
static ssize_t squashfs_read_file(struct squashfs_sb_info *sbi,
                                  struct squashfs_inode_info *info,
                                  uint8_t *buf, size_t count,
                                  uint64_t offset) {
    uint32_t file_size = info->file_size;
    if (offset >= file_size) return 0;
    /* FIXED (v4.6.0): RPT-§10.6 — bounds-check without a 64-bit addition that
     * could wrap for a huge caller count. */
    if (count > (size_t)((uint64_t)file_size - offset))
        count = (size_t)((uint64_t)file_size - offset);

    uint32_t block_size = sbi->sblk.block_size;
    if (block_size == 0) return -EIO;
    size_t total_read = 0;

    /* Offset at which the block list ends and the fragment tail begins. */
    uint64_t data_blocks_bytes = (uint64_t)info->block_count * block_size;

    /*
     * FIXED (v4.11.0): P3 — the archive offset of the current data block is
     * maintained incrementally.  The old code re-summed block_list[0..idx]
     * for every chunk, i.e. O(n^2) block-size additions for a whole file.
     * block_idx is monotonically non-decreasing here, so one forward pass is
     * enough and produces exactly the same offsets.
     */
    uint64_t block_offset = info->start_block;
    uint32_t cur_block = 0;

    while (total_read < count) {
        uint32_t block_idx = (uint32_t)(offset / block_size);
        uint32_t block_off = (uint32_t)(offset % block_size);

        if (offset >= data_blocks_bytes) {
            /* FIXED (v4.6.0): RPT-§10.6 — tail data lives in a fragment
             * block.  Read the fragment once and serve this chunk from it. */
            if (info->fragment_index == SQUASHFS_FRAGMENT_INDEX_NONE) break;

            struct squashfs_fragment_entry fe;
            if (squashfs_read_fragment_entry(sbi, info->fragment_index,
                                             &fe) < 0) break;

            uint32_t frag_uncomp = 0;
            uint8_t *frag_data = squashfs_read_data_block(
                sbi, fe.start_block, fe.size, &frag_uncomp);
            if (!frag_data) {
                return total_read > 0 ? (ssize_t)total_read : -EIO;
            }

            uint64_t within = (uint64_t)info->fragment_offset +
                              (offset - data_blocks_bytes);
            if (within >= frag_uncomp) {
                kfree(frag_data);
                break;
            }
            size_t chunk = frag_uncomp - (size_t)within;
            if (chunk > count - total_read) chunk = count - total_read;
            memcpy(buf + total_read, frag_data + within, chunk);
            kfree(frag_data);

            offset += chunk;
            total_read += chunk;
            continue;
        }

        if (block_idx >= info->block_count) break;

        /* If the block_list allocation failed during inode read, avoid
         * NULL pointer dereference. */
        if (!info->block_list) break;

        uint32_t csize = info->block_list[block_idx];
        uint32_t uncomp_size;

        /* Advance the cached archive offset to block_idx (monotonic). */
        while (cur_block < block_idx) {
            uint32_t bs = info->block_list[cur_block];
            if (bs != 0) block_offset += SQUASHFS_COMPRESSED_SIZE(bs);
            cur_block++;
        }

        uint8_t *block_data = squashfs_read_data_block(sbi, block_offset,
                                                       csize, &uncomp_size);
        if (!block_data) return total_read > 0 ? (ssize_t)total_read : -EIO;

        size_t chunk;
        if (block_off >= uncomp_size) {
            kfree(block_data);
            break;
        }
        chunk = (size_t)(uncomp_size - block_off);
        if (chunk > count - total_read) chunk = count - total_read;

        memcpy(buf + total_read, block_data + block_off, chunk);
        kfree(block_data);

        offset += chunk;
        total_read += chunk;
    }

    return (ssize_t)total_read;
}

/* ================================================================
 * VFS integration — inode creation
 * ================================================================ */

static struct inode *squashfs_make_inode(struct squashfs_sb_info *sbi,
                                         const char *name,
                                         struct squashfs_inode_info *info,
                                         struct dentry *dentry,
                                         char *symlink_target) {
    struct squashfs_inode_info *priv = (struct squashfs_inode_info *)
        kmalloc(sizeof(*priv));
    if (!priv) return NULL;
    memcpy(priv, info, sizeof(*priv));
    priv->sbi = sbi;
    priv->block_list = NULL;

    /* Copy block_list if present */
    if (info->block_list && info->block_count > 0) {
        priv->block_list = (uint32_t *)kmalloc(
            info->block_count * sizeof(uint32_t));
        if (!priv->block_list) {
            /* FIXED (v4.6.0): RPT-§10.6 — a failed copy must not leave the
             * priv pointing at the caller's buffer (dangling after kfree). */
            kfree(priv);
            return NULL;
        }
        memcpy(priv->block_list, info->block_list,
               info->block_count * sizeof(uint32_t));
    }

    struct inode *inode = (struct inode *)kmalloc(sizeof(*inode));
    if (!inode) {
        if (priv->block_list) kfree(priv->block_list);
        kfree(priv);
        return NULL;
    }
    memset(inode, 0, sizeof(*inode));
    inode->heap_allocated = 1;  /* FIXED (v4.5.0): P1-INODE-LEAK */
    /* FIXED (v4.6.0): RPT-§4.9 — creator reference for the frozen fs.h
     * inode reference protocol. */
    inode->refcount = 1;

    char *name_copy = NULL;
    if (name) {
        size_t name_len = strlen(name);
        name_copy = (char *)kmalloc(name_len + 1);
        if (!name_copy) {
            if (priv->block_list) kfree(priv->block_list);
            kfree(priv);
            kfree(inode);
            return NULL;
        }
        memcpy(name_copy, name, name_len);
        name_copy[name_len] = '\0';
    }

    inode->name   = name_copy;
    inode->priv   = priv;
    inode->dentry = dentry;
    inode->size   = (size_t)info->file_size;
    /* FIXED (v4.11.0): P1-18 — ownership of the parsed symlink target is
     * transferred to the inode; the VFS frees it through release_inode(). */
    inode->symlink_target = symlink_target;
    if (symlink_target) inode->size = strlen(symlink_target);
    /*
     * FIXED (v4.15.1): P3-9 — propagate the image's permission bits and
     * ownership.  squashfs_make_inode left mode/uid/gid zero, so every file
     * on a read-only volume looked like the VFS default 0644/0755 root-owned.
     */
    inode->mode = (int)(info->mode & 0x0FFFu);
    inode->uid  = (int)info->uid;
    inode->gid  = (int)info->gid;

    if (info->is_dir) {
        inode->ops    = &squashfs_dir_ops;
        inode->is_dir = 1;
        /* P1-NLINK: read-only image — "." self-link; exact on-disk
         * nlink is not parsed (documented limitation). */
        inode->nlink  = 2;
    } else {
        inode->ops    = &squashfs_file_ops;
        inode->is_dir = 0;
        inode->nlink  = 1;   /* P1-NLINK */
    }

    return inode;
}

/*
 * FIXED (v4.6.0): RPT-§4.9 — squashfs inodes own a nested block_list, so they
 * must provide the container release callback required by the fs.h inode
 * reference protocol (VFS calls it once at refcount 0).
 */
static void squashfs_release_inode(struct inode *inode) {
    if (!inode) return;
    struct squashfs_inode_info *priv =
        (struct squashfs_inode_info *)inode->priv;
    if (priv) {
        if (priv->block_list) kfree(priv->block_list);
        kfree(priv);
    }
    if (inode->name) kfree((void *)inode->name);
    if (inode->symlink_target) kfree(inode->symlink_target);
    kfree(inode);
}

/* ================================================================
 * VFS file operations for Squashfs files
 * ================================================================ */

static int squashfs_file_open(struct inode *inode, struct file *filp) {
    (void)filp;
    if (!inode || !inode->priv) return -EINVAL;
    return 0;
}

static ssize_t squashfs_file_read(struct file *filp, void *buf, size_t count,
                                  off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;
    /* FIXED (v4.6.0): RPT-§10.6 — reject a negative file offset. */
    if (*offset < 0) return -EINVAL;

    struct squashfs_inode_info *info =
        (struct squashfs_inode_info *)filp->inode->priv;
    struct squashfs_sb_info *sbi = info->sbi;

    ssize_t ret = squashfs_read_file(sbi, info, (uint8_t *)buf, count,
                                     (uint64_t)(*offset));
    if (ret > 0) *offset += (off_t)ret;
    return ret;
}

static ssize_t squashfs_file_write(struct file *filp, const void *buf,
                                   size_t count, off_t *offset) {
    (void)filp; (void)buf; (void)count; (void)offset;
    return -EROFS;  /* Read-only filesystem */
}

static int squashfs_file_close(struct inode *inode, struct file *filp) {
    (void)inode;
    (void)filp;
    return 0;
}

/* ================================================================
 * VFS directory lookup callback
 * ================================================================ */

static int squashfs_dir_lookup(struct inode *dir, struct dentry *dentry) {
    if (!dir || !dir->priv || !dentry) return -EINVAL;

    struct squashfs_inode_info *info =
        (struct squashfs_inode_info *)dir->priv;
    if (!info->is_dir) return -ENOTDIR;

    struct squashfs_sb_info *sbi = info->sbi;
    const char *lookup_name = dentry->name;

    struct squashfs_inode_info found_info;
    /* FIXED (v4.11.0): P1-18 — the parsed symlink target travels out of
     * lookup and is owned by the new inode. */
    char *symlink_target = NULL;
    int ret = squashfs_lookup(sbi, info, lookup_name, &found_info,
                              &symlink_target);
    if (ret < 0) return ret;

    struct inode *child_inode = squashfs_make_inode(sbi, lookup_name,
                                                    &found_info, dentry,
                                                    symlink_target);
    /* FIXED (v4.6.0): RPT-§10.6 — make_inode deep-copies block_list; release
     * the parse-time array so every lookup does not leak it. */
    if (found_info.block_list) {
        kfree(found_info.block_list);
        found_info.block_list = NULL;
    }
    if (!child_inode) {
        if (symlink_target) kfree(symlink_target);
        return -ENOMEM;
    }

    dentry->inode = child_inode;
    return 0;
}

static int squashfs_dir_create(struct inode *dir, const char *name, int flags) {
    (void)dir; (void)name; (void)flags;
    return -EROFS;
}

static int squashfs_dir_mkdir(struct inode *dir, const char *name) {
    (void)dir; (void)name;
    return -EROFS;
}

static int squashfs_dir_rmdir(struct inode *dir, const char *name) {
    (void)dir; (void)name;
    return -EROFS;
}

static int squashfs_dir_unlink(struct inode *dir, const char *name) {
    (void)dir; (void)name;
    return -EROFS;
}

/* ================================================================
 * VFS file operations tables
 * ================================================================ */

static struct file_ops squashfs_file_ops = {
    .open   = squashfs_file_open,
    .read   = squashfs_file_read,
    .write  = squashfs_file_write,
    .close  = squashfs_file_close,
    .lookup = NULL,
    .create = NULL,
    .mkdir  = NULL,
    .rmdir  = NULL,
    .unlink = NULL,
    .release_inode = squashfs_release_inode,  /* FIXED (v4.6.0): RPT-§4.9 */
};

static struct file_ops squashfs_dir_ops = {
    .open   = squashfs_file_open,
    .read   = squashfs_dir_read,   /* S6: getdents64()/ls directory stream */
    .write  = NULL,
    .close  = squashfs_file_close,
    .lookup = squashfs_dir_lookup,
    .create = squashfs_dir_create,
    .mkdir  = squashfs_dir_mkdir,
    .rmdir  = squashfs_dir_rmdir,
    .unlink = squashfs_dir_unlink,
    .release_inode = squashfs_release_inode,  /* FIXED (v4.6.0): RPT-§4.9 */
};

/* ================================================================
 * squashfs_mount: Mount a Squashfs filesystem
 * ================================================================ */

struct super_block *squashfs_mount(struct block_device *bdev) {
    if (!bdev) return NULL;

    log_printf(LOG_LEVEL_INFO, "squashfs: mounting from '%s'\n", bdev->name);

    /* Allocate filesystem-private data */
    struct squashfs_sb_info *sbi = (struct squashfs_sb_info *)
        kmalloc(sizeof(*sbi));
    if (!sbi) return NULL;
    memset(sbi, 0, sizeof(*sbi));
    sbi->bdev = bdev;

    /* Read the superblock */
    if (squashfs_read_superblock(sbi) < 0) {
        kfree(sbi);
        return NULL;
    }

    /* Read the root inode */
    struct squashfs_inode_info root_info;
    memset(&root_info, 0, sizeof(root_info));
    root_info.sbi = sbi;

    /* FIXED (v4.11.0): P1-18 — a (bogus but possible) symlink root inode
     * yields a target that must be owned by the root inode or freed. */
    char *root_target = NULL;
    int ret = squashfs_read_inode_raw(sbi, sbi->sblk.root_inode, &root_info,
                                      &root_target);
    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR,
                   "squashfs: failed to read root inode\n");
        if (root_info.block_list) kfree(root_info.block_list);
        if (root_target) kfree(root_target);
        kfree(sbi);
        return NULL;
    }

    /* Create the root inode */
    struct inode *root_inode = squashfs_make_inode(sbi, "/", &root_info, NULL,
                                                   root_target);
    if (root_info.block_list) kfree(root_info.block_list);

    if (!root_inode) {
        log_printf(LOG_LEVEL_ERR,
                   "squashfs: failed to create root inode\n");
        if (root_target) kfree(root_target);
        kfree(sbi);
        return NULL;
    }

    /* Create the super_block */
    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        /* FIXED (v4.11.0): P1-17 — the old failure path leaked inode->name
         * (and, for a file/symlink root, priv->block_list and
         * inode->symlink_target).  Release the whole inode container. */
        squashfs_release_inode(root_inode);
        kfree(sbi);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));
    sb->fs_name = "squashfs";
    sb->root    = root_inode;
    sb->sb_data = sbi;

    log_printf(LOG_LEVEL_INFO, "squashfs: mounted successfully\n");
    return sb;
}

/* ================================================================
 * S6 self-test: image delivery + mount + read-back
 *
 * The acceptance criterion for S6 is not "the driver compiles" -- it is that
 * a .sqfs image is provided, a block device is registered for it so the
 * existing fs.c mount branch actually runs, and files can be read back
 * through the VFS.  This test encodes exactly that:
 *
 *   - no image delivered on this boot path (e.g. the UEFI loader path, which
 *     has no Multiboot2 module list) => ONE explicit "not applicable" PASS
 *     line, so the assertion count stays honest instead of inventing checks;
 *   - image delivered => /squashfs must be mounted and the two known files
 *     must read back byte-for-byte through the normal file_ops read path.
 *
 * The expected contents are the staging tree written by
 * scripts/build_squashfs_image.sh; scripts/verify_s6_squashfs.sh also reads
 * the same two files over the serial shell.
 * ================================================================ */

#define SQFS_TEST_README \
    "AuroraOS squashfs test image.\n" \
    "Mounted read-only from the Multiboot2 module at /squashfs.\n"
#define SQFS_TEST_HELLO \
    "Hello from squashfs data/hello.txt\n"

/* Read a whole file through the VFS and compare it with `want`.
 * Returns 1 on an exact match, 0 otherwise. */
static int squashfs_selftest_read_expect(const char *path, const char *want) {
    struct file *f = vfs_open(path, O_RDONLY);
    if (!f) return 0;

    char buf[256];
    size_t len = 0;
    int ok = 1;
    for (;;) {
        if (len >= sizeof(buf) - 1) { ok = 0; break; }   /* larger than any test file */
        ssize_t n = vfs_read(f, buf + len, sizeof(buf) - 1 - len);
        if (n < 0) { ok = 0; break; }
        if (n == 0) break;
        len += (size_t)n;
    }
    vfs_close(f);
    if (!ok) return 0;

    buf[len] = '\0';
    size_t want_len = strlen(want);
    return len == want_len && memcmp(buf, want, want_len) == 0;
}

int squashfs_mount_selftest(void) {
    int failures = 0;

    if (!mb2_squashfs_present()) {
        /* Honest skip: there is no .sqfs image to mount on this boot path. */
        failures += !selftest_check(
            "squashfs: not applicable (no sqfs image delivered on this boot path)",
            1);
        return failures;
    }

    /* The delivered image must have been mounted by fs.c at /squashfs. */
    struct inode *root = vfs_lookup_ref("/squashfs");
    int mounted = (root && root->is_dir);
    if (root) vfs_iput(root);
    failures += !selftest_check(
        "squashfs: delivered image mounted at /squashfs", mounted);
    if (!mounted) return failures;

    failures += !selftest_check(
        "squashfs: /squashfs/readme.txt content matches the image",
        squashfs_selftest_read_expect("/squashfs/readme.txt", SQFS_TEST_README));

    failures += !selftest_check(
        "squashfs: nested /squashfs/data/hello.txt content matches the image",
        squashfs_selftest_read_expect("/squashfs/data/hello.txt", SQFS_TEST_HELLO));

    return failures;
}