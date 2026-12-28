/*
 * ntfsbridge.c - implementation of ntfsbridge.h on top of libntfs-3g.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The operation sequencing (create, delete, rename-by-link/unlink, write,
 * truncate, utimens, statfs, readdir filtering) is adapted from the FUSE
 * driver src/ntfs-3g.c of ntfs-3g (Copyright the ntfs-3g authors, GPL-2.0+),
 * re-expressed by MFT reference instead of by path.
 *
 * Safety model: libntfs-3g has no locking (callers serialize), is never given
 * a path or file descriptor (only the nb_device callbacks), and is never
 * asked to recover, replay or reset anything.
 */
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ntfsbridge.h"

#include "ntfs-3g/types.h"
#include "ntfs-3g/layout.h"
#include "ntfs-3g/device.h"
#include "ntfs-3g/volume.h"
#include "ntfs-3g/dir.h"
#include "ntfs-3g/inode.h"
#include "ntfs-3g/attrib.h"
#include "ntfs-3g/unistr.h"
#include "ntfs-3g/cache.h"
#include "ntfs-3g/logging.h"
#include "ntfs-3g/mft.h"

#define NB_MAX_IO       (1u << 30)      /* single read/write cap: 1 GiB */
#define NB_CHUNK        (1u << 20)      /* largest single device callback */
/* nb_write hands the library up to this much at once. Each piece costs one $Bitmap and
 * one MFT record write (two seeks) besides the data, in the same order whatever the size.
 * The file's size is recorded before its data, so this also bounds how much of the file
 * being written can hold stale bytes if the device goes away in the middle. */
#ifndef NB_WRITE_CHUNK
#define NB_WRITE_CHUNK  (8u << 20)
#endif
#define NB_MAX_SECTOR   (1u << 20)
#define NB_NAME_UNITS   255
#define NTFS_EPOCH_DIFF 11644473600LL   /* seconds 1601-01-01 -> 1970-01-01 */

struct nb_volume {
    nb_device dev;
    struct ntfs_device *ndev;
    ntfs_volume *vol;
    uint8_t *bounce;            /* one sector */
    uint64_t eff_size;          /* size_bytes rounded down to a sector */
    uint64_t cursor;            /* for the seek/read/write device ops */
    uint64_t serial;
    nb_ref root_ref;
    nb_ro_reason ro;
    bool rw;                    /* mounted read/write */
    bool failed;                /* latched: a device write/sync failed */
    bool wrote;                 /* a pwrite succeeded since the last sync */
    /* rw volume whose on-disk state is exactly that of a clean unmount (marker
     * clear, everything durable). Set only by nb_quiesce; cleared by the first
     * mutating call (remark_busy) before it changes anything. Invariant: a volume
     * mounted read/write had its dirty flag clear before nb_mount set it, so
     * clearing it again can never hide a pre-existing "needs chkdsk" state. */
    bool quiescent;
    uint32_t tmp_seq;
#ifndef NB_NO_CACHE
    /* metadata read cache (see "Block cache" below) */
    struct nb_blk *bc_meta;     /* bc_sets * NB_BLK_WAYS entries, NULL = disabled */
    uint32_t bc_sets;           /* number of sets (see NB_BLK_BUDGET) */
    uint8_t *bc_data;           /* the same number of NB_BLK_SIZE-sized blocks */
    uint8_t *ra_buf;            /* staging buffer for one (read-ahead) fetch */
    uint8_t *span;              /* staging buffer for one unaligned small write */
    uint32_t bc_size;           /* block size: max(NB_BLK_SIZE, sector size) */
    uint64_t bc_clock;
    uint64_t ra_end;            /* device offset where the last fetch ended */
    unsigned ra_run;            /* consecutive sequential misses */
#endif
    /* the one inode kept open between nb_write calls (see "Held inode"); always
     * NULL when compiled with NB_NO_CACHE */
    ntfs_inode *hold;
};

/* ------------------------------------------------------------------------ */
/* Globals (libntfs-3g keeps process-wide encoding/logging state)             */
/* ------------------------------------------------------------------------ */

static void nb_global_init(void)
{
    static bool done;
    if (done)
        return;
    done = true;
    /* Always UTF-8, never locale-dependent; NO Unicode normalization. The
     * library defaults to NFC conversion on Apple platforms; turn it off. */
    ntfs_set_char_encoding(NULL);
    ntfs_macosx_normalize_filenames(0);
    /* Never print file names. Opt-in debug output for tests only. */
    if (getenv("NTFSBRIDGE_LOG")) {
        ntfs_log_set_handler(ntfs_log_handler_stderr);
        ntfs_log_set_levels(NTFS_LOG_LEVEL_ERROR | NTFS_LOG_LEVEL_PERROR |
                            NTFS_LOG_LEVEL_CRITICAL);
    } else {
        ntfs_log_set_handler(ntfs_log_handler_null);
        ntfs_log_set_levels(0);
    }
}

static int cur_errno(void)
{
    int e = errno;
    if (e == EOPNOTSUPP)
        e = ENOTSUP;
    return e > 0 ? e : EIO;
}

/* ------------------------------------------------------------------------ */
/* Sector-aligned device layer                                                */
/* ------------------------------------------------------------------------ */

/*
 * libntfs-3g has no block cache and the device is typically a raw disk, so
 * every small metadata read (MFT record, index block, $Bitmap piece, the
 * read half of a read-modify-write) would be a synchronous device round trip.
 * This is a bounded, write-through cache of device blocks that serves only
 * SMALL reads (<= NB_SMALL_READ; file data transfers bypass it and are never
 * copied). Coherence: every device write goes through cb_write(), which makes
 * all overlapping cached blocks consistent with the device before it returns
 * (patched after a successful small write, dropped otherwise); a failed write,
 * the failure latch and every mount/unmount transition drop the whole cache.
 * Writes are never delayed, reordered or coalesced. A session on a read-only
 * device assumes nobody else modifies the device underneath it.
 *
 * Size: a FIXED budget of NB_BLK_BUDGET = 16 MiB of block data whatever the
 * sector size (blocks are max(4 KiB, sector size); sets = budget / (ways *
 * block size): 1024 sets of 4 ways at 4 KiB, 256 at 16 KiB), so memory does not
 * grow with the sector size. nb_probe allocates no cache at all: it reads a handful
 * of metadata blocks and makes one pass over the bitmaps (large reads, which bypass
 * the cache anyway); measured on a 64 GiB volume the cache saved 8 of 49 device reads.
 * 16 MiB is enough for the MFT records and index blocks of a directory of ~15,000
 * entries (~1 KiB MFT record + ~0.1 KiB of index per entry) so a directory
 * listing followed by a getattr per entry hits the device once per block; small
 * enough for a File System extension. 4 KiB is the NTFS index block size and
 * the MFT record size on 4Kn volumes; with a smaller block, tiny reads would
 * each still cost a full device round trip.
 */
#define NB_BLK_SIZE     4096u
#define NB_BLK_BUDGET   (16u << 20)     /* bytes of cached block data per mounted volume */
#define NB_BLK_WAYS     4u
#define NB_SMALL_READ   (16u * 1024)    /* larger reads bypass the cache */
#define NB_RA_MAX       16u             /* read-ahead cap, in blocks (64 KiB) */
#define NB_BLK_MAX_SECTOR 16384u        /* larger sectors: cache disabled */
#define NB_SPAN_MAX     (64u * 1024)    /* unaligned writes up to this size go out as ONE device write */

#ifndef NB_NO_CACHE
struct nb_blk {
    uint64_t no;                /* block number = device offset / bc_size */
    uint64_t stamp;             /* last use (LRU within a set); 0 = cold read-ahead */
    uint8_t state;              /* 0 empty, 1 valid, 2 being overwritten (inside cb_write) */
};

static void bc_drop(struct nb_volume *v)
{
    if (v->bc_meta)
        memset(v->bc_meta, 0, (size_t)v->bc_sets * NB_BLK_WAYS * sizeof *v->bc_meta);
    v->ra_end = 0;
    v->ra_run = 0;
}

static void bc_free(struct nb_volume *v)
{
    free(v->bc_meta); free(v->bc_data); free(v->ra_buf); free(v->span);
    v->bc_meta = NULL; v->bc_data = NULL; v->ra_buf = NULL; v->span = NULL;
}

static void bc_init(struct nb_volume *v, uint32_t budget)
{
    uint32_t s = v->dev.sector_size;
    if (s > NB_BLK_MAX_SECTOR || !budget)
        return;                         /* no cache; everything works without it */
    v->bc_size = s > NB_BLK_SIZE ? s : NB_BLK_SIZE;
    v->bc_sets = budget / (NB_BLK_WAYS * v->bc_size);
    size_t n = (size_t)v->bc_sets * NB_BLK_WAYS;
    v->bc_meta = calloc(n, sizeof *v->bc_meta);
    v->bc_data = malloc(n * v->bc_size);
    v->ra_buf = malloc((size_t)NB_RA_MAX * v->bc_size);
    v->span = malloc(NB_SPAN_MAX + 2 * (size_t)s);
    if (!v->bc_meta || !v->bc_data || !v->ra_buf || !v->span) {
        bc_free(v);
    }
}

/* The cache serves reads only while it exists and the session has not failed. */
static bool bc_on(const struct nb_volume *v)
{
    return v->bc_meta && !v->failed;
}

/* Slot of block `no` in any state other than empty, or NULL. */
static struct nb_blk *bc_find(struct nb_volume *v, uint64_t no)
{
    struct nb_blk *set = v->bc_meta + (no % v->bc_sets) * NB_BLK_WAYS;
    for (unsigned w = 0; w < NB_BLK_WAYS; w++)
        if (set[w].state && set[w].no == no)
            return &set[w];
    return NULL;
}

static uint8_t *bc_bytes(struct nb_volume *v, const struct nb_blk *b)
{
    return v->bc_data + (size_t)(b - v->bc_meta) * v->bc_size;
}

/* Insert block `no` (not present) with the given contents. */
static void bc_put(struct nb_volume *v, uint64_t no, const uint8_t *data, bool cold)
{
    struct nb_blk *set = v->bc_meta + (no % v->bc_sets) * NB_BLK_WAYS, *vic = &set[0];
    for (unsigned w = 0; w < NB_BLK_WAYS; w++) {
        if (!set[w].state) { vic = &set[w]; break; }
        if (set[w].stamp < vic->stamp) vic = &set[w];
    }
    vic->no = no;
    vic->state = 1;
    vic->stamp = cold ? 0 : ++v->bc_clock;
    memcpy(bc_bytes(v, vic), data, v->bc_size);
}

/*
 * Fetch block `no` (a miss) from the device. A miss that starts exactly where
 * the previous fetch ended is a sequential scan (e.g. the allocator walking
 * $Bitmap 4 KiB at a time, or a directory's index blocks): the fetch then also
 * reads ahead 2, 4, ... up to NB_RA_MAX blocks in ONE device call. Read-ahead
 * blocks enter the cache "cold" (first to be evicted) so a long scan cannot
 * flush the useful metadata.
 */
static int bc_fetch(struct nb_volume *v, uint64_t no)
{
    uint32_t B = v->bc_size;
    uint64_t start = no * B;
    unsigned n = 1;
    if (start == v->ra_end && start) {
        if (v->ra_run < 8) v->ra_run++;
        n = 1u << (v->ra_run < 4 ? v->ra_run : 4);
        if (n > NB_RA_MAX) n = NB_RA_MAX;
    } else {
        v->ra_run = 0;
    }
    /* stop at the end of the device and at a block that is already cached */
    unsigned k = 1;
    while (k < n && (uint64_t)(no + k) * B < v->eff_size && !bc_find(v, no + k))
        k++;
    n = k;
    uint64_t len = (uint64_t)n * B;
    if (len > v->eff_size - start)
        len = v->eff_size - start;      /* multiple of the sector size */
    int r = v->dev.pread(v->dev.ctx, v->ra_buf, start, (size_t)len);
    if (r != 0) {
        bc_drop(v);
        return r > 0 ? r : EIO;
    }
    v->ra_end = start + len;
    for (unsigned i = 0; i < n; i++) {
        uint64_t have = len - (uint64_t)i * B;
        if (have < B)                   /* last, partial block of the device: pad */
            memset(v->ra_buf + (size_t)i * B + have, 0, B - have);
        bc_put(v, no + i, v->ra_buf + (size_t)i * B, i != 0);
    }
    return 0;
}

/* Serve a small aligned read from the cache, filling misses. */
static int bc_read(struct nb_volume *v, void *buf, uint64_t off, size_t len)
{
    uint32_t B = v->bc_size;
    uint8_t *out = buf;
    for (uint64_t pos = off, end = off + len; pos < end;) {
        uint64_t no = pos / B;
        struct nb_blk *b = bc_find(v, no);
        if (!b) {
            int r = bc_fetch(v, no);
            if (r)
                return r;
            b = bc_find(v, no);
            if (!b)
                return EIO;             /* cannot happen */
        }
        b->stamp = ++v->bc_clock;
        uint64_t in = pos - no * B, n = B - in;
        if (n > end - pos) n = end - pos;
        memcpy(out, bc_bytes(v, b) + in, (size_t)n);
        out += n; pos += n;
    }
    return 0;
}

/* Before a device write: overlapping cached blocks are no longer trustworthy.
 * A small write patches them afterwards; a large one just drops them. */
static void bc_before_write(struct nb_volume *v, uint64_t off, size_t len)
{
    bool small = len <= NB_SMALL_READ;
    for (uint64_t no = off / v->bc_size, last = (off + len - 1) / v->bc_size; no <= last; no++) {
        struct nb_blk *b = bc_find(v, no);
        if (b)
            b->state = small ? 2 : 0;
    }
}

/* After a device write: bring the blocks marked above in line with it. */
static void bc_after_write(struct nb_volume *v, const void *buf, uint64_t off, size_t len, bool ok)
{
    uint32_t B = v->bc_size;
    if (len > NB_SMALL_READ)
        return;
    for (uint64_t no = off / B, last = (off + len - 1) / B; no <= last; no++) {
        struct nb_blk *b = bc_find(v, no);
        if (!b)
            continue;
        if (!ok || b->state != 2) { b->state = 0; continue; }
        uint64_t bs = no * B, from = off > bs ? off : bs;
        uint64_t to = off + len < bs + B ? off + len : bs + B;
        memcpy(bc_bytes(v, b) + (from - bs), (const uint8_t *)buf + (from - off), (size_t)(to - from));
        b->state = 1;
    }
}
#else
static void bc_drop(struct nb_volume *v) { (void)v; }
static void bc_init(struct nb_volume *v, uint32_t budget) { (void)v; (void)budget; }
static void bc_free(struct nb_volume *v) { (void)v; }
#endif

#ifdef NB_SELFCHECK
/* Test oracle (not part of the contract, compiled only with -DNB_SELFCHECK):
 * compare every cached block with the device. Returns the number of valid
 * blocks, -1 if any block differs from the device or is in a transient state. */
int nb_selfcheck_cache(nb_volume *v);
int nb_selfcheck_cache(nb_volume *v)
{
#ifndef NB_NO_CACHE
    if (!v || !v->bc_meta)
        return 0;
    uint8_t *tmp = malloc(v->bc_size);
    int n = 0;
    if (!tmp)
        return -1;
    for (size_t i = 0; i < (size_t)v->bc_sets * NB_BLK_WAYS; i++) {
        struct nb_blk *b = &v->bc_meta[i];
        if (!b->state)
            continue;
        uint64_t start = b->no * v->bc_size;
        uint64_t len = v->eff_size - start < v->bc_size ? v->eff_size - start : v->bc_size;
        if (b->state != 1 || start >= v->eff_size ||
            v->dev.pread(v->dev.ctx, tmp, start, (size_t)len) != 0 ||
            memcmp(tmp, v->bc_data + i * v->bc_size, (size_t)len) != 0) {
            free(tmp);
            return -1;
        }
        n++;
    }
    free(tmp);
    return n;
#else
    (void)v;
    return 0;
#endif
}
#endif

/* The failure latch: a device write/sync/read failure fences all modification
 * and discards everything cached. */
static void latch(struct nb_volume *v)
{
    v->failed = true;
    bc_drop(v);
}


static int cb_read(struct nb_volume *v, void *buf, uint64_t off, size_t len)
{
    uint32_t s = v->dev.sector_size;
    if (!len || off % s || len % s || off > v->eff_size ||
        len > v->eff_size - off)
        return EIO;                     /* would be an unaligned/out of range call */
#ifndef NB_NO_CACHE
    int r = (bc_on(v) && len <= NB_SMALL_READ) ? bc_read(v, buf, off, len)
                                               : v->dev.pread(v->dev.ctx, buf, off, len);
#else
    int r = v->dev.pread(v->dev.ctx, buf, off, len);
#endif
    if (r == 0)
        return 0;
    /* A device read failure on a read/write volume (unplug, I/O error) latches
     * the same fence as a write failure: the read may be part of a
     * read-modify-write or of a metadata update whose outcome is now unknown.
     * Read-only sessions (probe, inspection, read-only mounts) never modify. */
    if (v->rw)
        latch(v);
    return r > 0 ? r : EIO;
}

static int cb_write(struct nb_volume *v, const void *buf, uint64_t off, size_t len)
{
    uint32_t s = v->dev.sector_size;
    if (!v->dev.writable || !v->rw)
        return EROFS;                   /* pwrite is never invoked */
    if (v->failed)
        return EIO;
    if (!len || off % s || len % s || off > v->eff_size ||
        len > v->eff_size - off)
        return EIO;
#ifndef NB_NO_CACHE
    if (v->bc_meta)
        bc_before_write(v, off, len);
#endif
    int r = v->dev.pwrite(v->dev.ctx, buf, off, len);
    if (r != 0) {
        latch(v);                       /* also drops the whole cache */
        return r > 0 ? r : EIO;
    }
#ifndef NB_NO_CACHE
    if (v->bc_meta)
        bc_after_write(v, buf, off, len, true);
#endif
    v->wrote = true;
    return 0;
}

/* Read [off, off+len) which must lie inside the device. */
static int dev_read(struct nb_volume *v, void *buf, uint64_t off, uint64_t len)
{
    uint32_t s = v->dev.sector_size;
    uint8_t *p = buf;
    int e;
    if (len > v->eff_size || off > v->eff_size - len)
        return EIO;
    if (off % s) {
        uint64_t base = off - off % s;
        size_t skip = (size_t)(off - base), n = s - skip;
        if (n > len)
            n = (size_t)len;
        if ((e = cb_read(v, v->bounce, base, s)))
            return e;
        memcpy(p, v->bounce + skip, n);
        p += n; off += n; len -= n;
    }
    uint64_t mid = len - len % s;
    while (mid) {
        size_t c = mid > NB_CHUNK ? NB_CHUNK : (size_t)mid;
        if ((e = cb_read(v, p, off, c)))
            return e;
        p += c; off += c; len -= c; mid -= c;
    }
    if (len) {
        if ((e = cb_read(v, v->bounce, off, s)))
            return e;
        memcpy(p, v->bounce, (size_t)len);
    }
    return 0;
}

/* Write with read-modify-write for partial sectors. */
static int dev_write(struct nb_volume *v, const void *buf, uint64_t off, uint64_t len)
{
    uint32_t s = v->dev.sector_size;
    const uint8_t *p = buf;
    int e;
    if (len > v->eff_size || off > v->eff_size - len)
        return EIO;
#ifndef NB_NO_CACHE
    if (v->span && len <= NB_SPAN_MAX && (off % s || len % s)) {
        /* An unaligned small write (typically the allocator's $Bitmap or an MFT
         * record update) is one read-modify-write of the covering sectors:
         * the (cached) edge sectors are read first, then ONE aligned device
         * write carries the same bytes the head/middle/tail writes below would. */
        uint64_t base = off - off % s, end = (off + len + s - 1) / s * s;
        size_t n = (size_t)(end - base);
        if (off % s && (e = cb_read(v, v->span, base, s)))
            return e;
        if ((off + len) % s && (n > s || off % s == 0) &&
            (e = cb_read(v, v->span + n - s, end - s, s)))
            return e;
        memcpy(v->span + (off - base), p, (size_t)len);
        return cb_write(v, v->span, base, n);
    }
#endif
    if (off % s) {
        uint64_t base = off - off % s;
        size_t skip = (size_t)(off - base), n = s - skip;
        if (n > len)
            n = (size_t)len;
        if ((e = cb_read(v, v->bounce, base, s)))
            return e;
        memcpy(v->bounce + skip, p, n);
        if ((e = cb_write(v, v->bounce, base, s)))
            return e;
        p += n; off += n; len -= n;
    }
    uint64_t mid = len - len % s;
    while (mid) {
        size_t c = mid > NB_CHUNK ? NB_CHUNK : (size_t)mid;
        if ((e = cb_write(v, p, off, c)))
            return e;
        p += c; off += c; len -= c; mid -= c;
    }
    if (len) {
        if ((e = cb_read(v, v->bounce, off, s)))
            return e;
        memcpy(v->bounce, p, (size_t)len);
        if ((e = cb_write(v, v->bounce, off, s)))
            return e;
    }
    return 0;
}

#define NV(d) ((struct nb_volume *)(d)->d_private)

static int op_open(struct ntfs_device *d, int flags)
{
    struct nb_volume *v = NV(d);
    if ((flags & O_ACCMODE) != O_RDONLY) {
        if (!v->dev.writable || !v->rw) {
            errno = EROFS;
            return -1;
        }
    } else {
        NDevSetReadOnly(d);
    }
    NDevSetOpen(d);
    v->cursor = 0;
    return 0;
}

static int op_close(struct ntfs_device *d)
{
    NDevClearOpen(d);   /* the caller-owned device is never closed here */
    return 0;
}

static s64 op_seek(struct ntfs_device *d, s64 off, int whence)
{
    struct nb_volume *v = NV(d);
    s64 base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (s64)v->cursor; break;
    case SEEK_END: base = (s64)v->eff_size; break;
    default: errno = EINVAL; return -1;
    }
    s64 np;
    if (__builtin_add_overflow(base, off, &np) || np < 0) {
        errno = EINVAL;
        return -1;
    }
    v->cursor = (uint64_t)np;
    return np;
}

static s64 op_pread(struct ntfs_device *d, void *b, s64 count, s64 offset)
{
    struct nb_volume *v = NV(d);
    if (!b || count < 0 || offset < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 0 || (uint64_t)offset >= v->eff_size)
        return 0;                       /* EOF */
    uint64_t n = (uint64_t)count;
    if (n > v->eff_size - (uint64_t)offset)
        n = v->eff_size - (uint64_t)offset;
    int e = dev_read(v, b, (uint64_t)offset, n);
    if (e) {
        errno = e;
        return -1;
    }
    return (s64)n;
}

static s64 op_pwrite(struct ntfs_device *d, const void *b, s64 count, s64 offset)
{
    struct nb_volume *v = NV(d);
    if (!b || count < 0 || offset < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 0)
        return 0;
    int e = dev_write(v, b, (uint64_t)offset, (uint64_t)count);
    if (e) {
        errno = e;
        return -1;
    }
    return count;
}

static s64 op_read(struct ntfs_device *d, void *b, s64 count)
{
    struct nb_volume *v = NV(d);
    s64 r = op_pread(d, b, count, (s64)v->cursor);
    if (r > 0)
        v->cursor += (uint64_t)r;
    return r;
}

static s64 op_write(struct ntfs_device *d, const void *b, s64 count)
{
    struct nb_volume *v = NV(d);
    s64 r = op_pwrite(d, b, count, (s64)v->cursor);
    if (r > 0)
        v->cursor += (uint64_t)r;
    return r;
}

static int op_sync(struct ntfs_device *d)
{
    struct nb_volume *v = NV(d);
    if (v->failed) {
        errno = EIO;
        return -1;
    }
    if (!v->wrote)
        return 0;                       /* nothing written: no device call */
    int r = v->dev.sync ? v->dev.sync(v->dev.ctx) : 0;
    if (r != 0) {
        latch(v);
        errno = r > 0 ? r : EIO;
        return -1;
    }
    v->wrote = false;
    NDevClearDirty(d);
    return 0;
}

static int op_stat(struct ntfs_device *d, struct stat *st)
{
    struct nb_volume *v = NV(d);
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFREG | 0600;
    st->st_size = (off_t)v->eff_size;
    st->st_blksize = (blksize_t)v->dev.sector_size;
    return 0;
}

static int op_ioctl(struct ntfs_device *d, unsigned long req, void *arg)
{
    (void)d; (void)req; (void)arg;
    errno = ENOTTY;
    return -1;
}

static struct ntfs_device_operations nb_ops = {
    op_open, op_close, op_seek, op_read, op_write,
    op_pread, op_pwrite, op_sync, op_stat, op_ioctl,
};

/* ------------------------------------------------------------------------ */
/* Names                                                                      */
/* ------------------------------------------------------------------------ */

/* Strict UTF-8 -> UTF-16LE. out must hold NB_NAME_UNITS + 1 units. */
static int name_to_ucs(const char *s, ntfschar *out, int *n)
{
    size_t bytes = strnlen(s, 4097);
    if (bytes > 4096)
        return ENAMETOOLONG;
    int units = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp;
        int len;
        uint8_t c = *p;
        if (c < 0x80) { cp = c; len = 1; }
        else if (c >= 0xC2 && c <= 0xDF) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if (c >= 0xF0 && c <= 0xF4) { cp = c & 0x07; len = 4; }
        else return EILSEQ;
        for (int i = 1; i < len; i++) {
            if ((p[i] & 0xC0) != 0x80)  /* also catches the NUL terminator */
                return EILSEQ;
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return EILSEQ;
        if (cp < 0x10000) {
            if (units < NB_NAME_UNITS + 1) out[units] = cpu_to_le16((u16)cp);
            units++;
        } else {
            cp -= 0x10000;
            if (units + 1 < NB_NAME_UNITS + 1) {
                out[units] = cpu_to_le16((u16)(0xD800 + (cp >> 10)));
                out[units + 1] = cpu_to_le16((u16)(0xDC00 + (cp & 0x3FF)));
            }
            units += 2;
        }
        p += len;
    }
    if (units > NB_NAME_UNITS)
        return ENAMETOOLONG;
    *n = units;
    return 0;
}

/* UTF-16LE -> UTF-8; -1 if not valid UTF-16 or contains NUL. out >= 3*n+1. */
static int ucs_to_name(const ntfschar *u, int n, char *out)
{
    char *o = out;
    for (int i = 0; i < n; i++) {
        uint32_t c = le16_to_cpu(u[i]);
        if (c == 0)
            return -1;
        if (c >= 0xD800 && c < 0xDC00) {
            if (i + 1 >= n)
                return -1;
            uint32_t d = le16_to_cpu(u[i + 1]);
            if (d < 0xDC00 || d >= 0xE000)
                return -1;
            c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
            i++;
        } else if (c >= 0xDC00 && c < 0xE000) {
            return -1;
        }
        if (c < 0x80) *o++ = (char)c;
        else if (c < 0x800) { *o++ = (char)(0xC0 | (c >> 6)); *o++ = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) {
            *o++ = (char)(0xE0 | (c >> 12)); *o++ = (char)(0x80 | ((c >> 6) & 0x3F));
            *o++ = (char)(0x80 | (c & 0x3F));
        } else {
            *o++ = (char)(0xF0 | (c >> 18)); *o++ = (char)(0x80 | ((c >> 12) & 0x3F));
            *o++ = (char)(0x80 | ((c >> 6) & 0x3F)); *o++ = (char)(0x80 | (c & 0x3F));
        }
    }
    *o = 0;
    return (int)(o - out);
}

/* Name for lookup: any valid name. For create/rename-destination: also Windows rules. */
static int parse_name(struct nb_volume *v, const char *name, bool strict,
                      ntfschar *u, int *n)
{
    if (!name)
        return EINVAL;
    int e = name_to_ucs(name, u, n);
    if (e)
        return e;
    if (*n == 0)
        return EINVAL;
    if (strict && ntfs_forbidden_names(v->vol, u, *n, TRUE))
        return EINVAL;
    return 0;
}

static bool is_dots(const ntfschar *u, int n)
{
    return (n == 1 && le16_to_cpu(u[0]) == '.') ||
           (n == 2 && le16_to_cpu(u[0]) == '.' && le16_to_cpu(u[1]) == '.');
}

/* ------------------------------------------------------------------------ */
/* Times                                                                      */
/* ------------------------------------------------------------------------ */

static struct timespec ntfs_to_ts(sle64 t)
{
    int64_t ticks = sle64_to_cpu(t);
    int64_t sec = ticks / 10000000, rem = ticks % 10000000;
    if (rem < 0) { rem += 10000000; sec--; }
    struct timespec ts = { (time_t)(sec - NTFS_EPOCH_DIFF), (long)(rem * 100) };
    return ts;
}

static int ts_to_ntfs(const struct timespec *ts, sle64 *out)
{
    int64_t t;
    if (ts->tv_nsec < 0 || ts->tv_nsec > 999999999)
        return EINVAL;
    if (__builtin_add_overflow((int64_t)ts->tv_sec, NTFS_EPOCH_DIFF, &t) ||
        __builtin_mul_overflow(t, (int64_t)10000000, &t) ||
        __builtin_add_overflow(t, (int64_t)(ts->tv_nsec / 100), &t) || t < 0)
        return ERANGE;
    *out = cpu_to_sle64(t);
    return 0;
}

static int close_ni(struct nb_volume *v, ntfs_inode *ni)
{
    if (!ni)
        return 0;
    if (ntfs_inode_close(ni))
        return v->failed ? EIO : cur_errno();
    return 0;
}

#ifndef NB_NO_CACHE
/*
 * Held inode. nb_write keeps the inode it just wrote open (dirty) so that a
 * stream of writes does not rewrite the MFT record and the parent's index
 * entry (size, times) on every call. ntfs_inode_close() is what syncs a dirty
 * inode to the device (MFT record, $FILE_NAME in the parent's $I30, attribute
 * list) and then parks it in libntfs-3g's inode cache; nothing else about the
 * inode changes on close. File DATA and cluster allocation reach the device
 * inside each nb_write exactly as before.
 *
 * Rules: libntfs-3g must never see the same inode open twice, and every other
 * call must observe the state a close would have produced. So nb_read and
 * nb_getattr on the held file use the held inode (its in-memory state IS the
 * current state), nb_write to another file closes the held one first, and EVERY
 * other entry point (lookup, readdir, create, remove, rename, truncate,
 * set_times, sync, unmount) closes it before opening anything. A failure of
 * that deferred close is returned by the call that triggered it (the original
 * nb_write already returned success) and latches the volume: acknowledged data
 * may not be on the device, so nothing may be modified any more and the
 * in-use flag stays set at unmount.
 */
static int hold_release(struct nb_volume *v)
{
    ntfs_inode *ni = v->hold;
    if (!ni)
        return 0;
    v->hold = NULL;
    if (close_ni(v, ni)) {
        latch(v);
        return EIO;                     /* whatever the library said: acknowledged data may be lost */
    }
    return 0;
}

static bool hold_is(const struct nb_volume *v, nb_ref ref)
{
    return v->hold && v->hold->mft_no == (ref & MFT_REF_MASK_CPU);
}
#else
#define hold_release(v) 0
#define hold_is(v, ref) false
#endif

/* ------------------------------------------------------------------------ */
/* Session setup                                                              */
/* ------------------------------------------------------------------------ */

static int session_new(const nb_device *dev, struct nb_volume **out, uint32_t cache_budget)
{
    nb_global_init();
    if (!dev || !out || !dev->pread || (dev->writable && !dev->pwrite))
        return EINVAL;
    uint32_t s = dev->sector_size;
    if (s < 512 || s > NB_MAX_SECTOR || (s & (s - 1)))
        return EINVAL;
    if (dev->size_bytes < s || dev->size_bytes > (uint64_t)INT64_MAX)
        return EINVAL;
    struct nb_volume *v = calloc(1, sizeof *v);
    if (!v)
        return ENOMEM;
    v->dev = *dev;
    v->eff_size = dev->size_bytes - dev->size_bytes % s;
    v->bounce = malloc(s);
    if (!v->bounce) {
        free(v);
        return ENOMEM;
    }
    bc_init(v, cache_budget);
    *out = v;
    return 0;
}

static void session_free(struct nb_volume *v)
{
    if (!v)
        return;
    bc_free(v);
    free(v->bounce);
    memset(v, 0, sizeof *v);
    free(v);
}

/* Mount with libntfs flags. On failure nothing is left allocated. */
static int lib_mount(struct nb_volume *v, unsigned long flags)
{
    bc_drop(v);                         /* every mount transition starts with an empty cache */
    v->rw = !(flags & NTFS_MNT_RDONLY);
    v->cursor = 0;
    struct ntfs_device *nd = ntfs_device_alloc("nb-device", 0, &nb_ops, v);
    if (!nd)
        return ENOMEM;
    ntfs_volume *vol = ntfs_device_mount(nd, flags);
    if (!vol) {
        int e = cur_errno();
        ntfs_device_free(nd);
        v->rw = false;
        return e;
    }
    ntfs_create_lru_caches(vol);
    v->ndev = nd;
    v->vol = vol;
    return 0;
}

static int lib_umount(struct nb_volume *v)
{
    int e = 0;
    if (v->vol) {
        if (ntfs_umount(v->vol, FALSE))
            e = cur_errno();
        v->vol = NULL;
        v->ndev = NULL;
    }
    v->rw = false;
    bc_drop(v);
    return v->failed ? EIO : e;
}

#ifdef NB_NO_CACHE
#define NB_LAZY_FREE 0
#else
#define NB_LAZY_FREE 1
#endif

/* Checks and setup shared by probe and mount, run on a freshly mounted volume. */
static int load_free_space(struct nb_volume *v)
{
    return ntfs_volume_get_free_space(v->vol) ? cur_errno() : 0;
}

/* want_free: also read $Bitmap and the MFT bitmap to count free space. The
 * inspection mount of nb_mount skips that (the volume is remounted read/write
 * right after and the count would be thrown away, a second full bitmap read). */
static int post_mount(struct nb_volume *v, bool want_free)
{
    int e;
    ntfs_volume *vol = v->vol;
    if (ntfs_version_is_supported(vol))
        return ENOTSUP;
    /* A volume larger than the device would let the allocator hand out
     * clusters we cannot address (truncated image). */
    if (vol->nr_clusters <= 0 || vol->cluster_size == 0 ||
        (uint64_t)vol->nr_clusters > UINT64_MAX / vol->cluster_size ||
        (uint64_t)vol->nr_clusters * vol->cluster_size > v->eff_size)
        return EIO;
    NVolClearCompression(vol);          /* never create compressed files */
    ntfs_set_shown_files(vol, FALSE, TRUE, FALSE);  /* hide metadata files */
    if (want_free && (e = load_free_space(v)))
        return e;
    /* Serial number: not kept by the library; read it from the boot sector. */
    uint8_t bs[512];
    if (dev_read(v, bs, 0, sizeof bs) == 0) {
        uint64_t sn = 0;
        for (int i = 7; i >= 0; i--)
            sn = (sn << 8) | bs[0x48 + i];
        v->serial = sn;
    }
    /* Remember the root reference (carries the sequence number). */
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root)
        return cur_errno();
    v->root_ref = MK_MREF(FILE_root, le16_to_cpu(root->mrec->sequence_number));
    if (ntfs_inode_close(root))
        return cur_errno();
    return 0;
}

static void fill_info(struct nb_volume *v, nb_volume_info *info)
{
    ntfs_volume *vol = v->vol;
    memset(info, 0, sizeof *info);
    const char *l = vol->vol_name ? vol->vol_name : "";
    size_t n = strnlen(l, sizeof info->label - 1);
    ntfschar tmp[NB_NAME_UNITS + 1];
    int units;
    char copy[sizeof info->label];
    /* the label must be valid UTF-8: drop bytes until it is (cut sequence) */
    for (;;) {
        memcpy(copy, l, n);
        copy[n] = 0;
        if (n == 0 || name_to_ucs(copy, tmp, &units) == 0)
            break;
        n--;
    }
    memcpy(info->label, copy, n + 1);
    info->serial = v->serial;
    info->cluster_size = vol->cluster_size;
    uint64_t cs = vol->cluster_size;
    info->total_bytes = (uint64_t)vol->nr_clusters * cs;
    int64_t fc = vol->free_clusters < 0 ? 0 : vol->free_clusters;
    if (fc > vol->nr_clusters)
        fc = vol->nr_clusters;
    info->free_bytes = (uint64_t)fc * cs;
    info->ntfs_major = vol->major_ver;
    info->ntfs_minor = vol->minor_ver;
    info->ro_reason = v->ro;
}

int nb_probe(const nb_device *dev, nb_volume_info *info)
{
    struct nb_volume *v;
    if (!info)
        return EINVAL;
    int e = session_new(dev, &v, 0);
    if (e)
        return e;
    e = lib_mount(v, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    if (!e) {
        e = post_mount(v, true);
        if (!e) {
            v->ro = NB_RO_REQUESTED;
            fill_info(v, info);
        }
        int ue = lib_umount(v);
        if (!e)
            e = ue;
    }
    session_free(v);
    return e;
}

/* Look one name up in a directory (does not open the target). An entry whose
 * stored name equals u exactly wins; only if there is none is the $UpCase
 * case-insensitive match used. libntfs-3g's index collation orders names by
 * (upcased name, then exact code units), so with NVolCaseSensitive set (the
 * library default, restored below) ntfs_inode_lookup_by_name() matches the
 * exact stored spelling only, and with it cleared it returns the first entry
 * that matches ignoring case. The flag also controls readdir lower-casing, so
 * it is cleared only around the second lookup. */
static int lookup_once(ntfs_inode *dir, const ntfschar *u, int n, u64 *mref)
{
    errno = 0;
    u64 r = ntfs_inode_lookup_by_name(dir, u, n);
    int e = errno;
    if (r == (u64)-1)
        return e == ENOENT ? ENOENT : (e > 0 ? (e == EOPNOTSUPP ? ENOTSUP : e) : EIO);
    *mref = r;
    return 0;
}

static int find_child(struct nb_volume *v, ntfs_inode *dir, const ntfschar *u, int n,
                      u64 *mref)
{
    ntfs_volume *vol = v->vol;
    NVolSetCaseSensitive(vol);
    int e = lookup_once(dir, u, n, mref);
    if (e != ENOENT)
        return e;
    NVolClearCaseSensitive(vol);
    e = lookup_once(dir, u, n, mref);
    NVolSetCaseSensitive(vol);
    return e;
}

/* The library's hibernation check only matches the exact name "hiberfil.sys". */
static bool hiberfil_present(struct nb_volume *v, int *err)
{
    static const char nm[] = "hiberfil.sys";
    ntfschar u[16];
    int n = 0;
    *err = 0;
    for (const char *p = nm; *p; p++)
        u[n++] = cpu_to_le16((u16)*p);
    ntfs_inode *root = ntfs_inode_open(v->vol, FILE_root);
    if (!root) { *err = cur_errno(); return false; }
    bool hib = false;
    u64 m;
    int e = find_child(v, root, u, n, &m);
    if (e == 0 && MREF(m) >= FILE_first_user) {
        ntfs_inode *ni = MREF(m) == FILE_root ? NULL : ntfs_inode_open(v->vol, MREF(m));
        if (ni) {
            ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
            if (na) {
                char hdr[4] = {0};
                if (na->data_size < 4096) {
                    hib = true;             /* same rule as the library */
                } else if (ntfs_attr_pread(na, 0, 4, hdr) == 4) {
                    hib = !memcmp(hdr, "hibr", 4) || !memcmp(hdr, "HIBR", 4);
                } else {
                    *err = cur_errno();
                }
                ntfs_attr_close(na);
            } else {
                *err = cur_errno();
            }
            ntfs_inode_close(ni);
        } else {
            *err = cur_errno();
        }
    } else if (e && e != ENOENT) {
        *err = e;
    }
    ntfs_inode_close(root);
    return hib;
}

static int sync_special(ntfs_inode *ni)
{
    if (ni && NInoDirty(ni) && ntfs_inode_sync(ni))
        return cur_errno();
    return 0;
}

/* Write all dirty system metadata and sync the device. User inodes are written
 * when they are closed, which every bridge call does before it returns. */
static int flush_all(struct nb_volume *v)
{
    ntfs_volume *vol = v->vol;
    int e = sync_special(vol->lcnbmp_ni);
    if (!e) e = sync_special(vol->mft_ni);
    if (!e) e = sync_special(vol->mftmirr_ni);
    if (!e && ntfs_device_sync(v->ndev))
        e = cur_errno();
    return v->failed ? EIO : e;
}

/* In-use marker. $Volume is MFT record 3, so ntfs_volume_write_flags() (which
 * updates vol->flags AND writes the record, mirror included, through the
 * device ops) is what persists it; the final flush reaches the device. */
static int set_flag_durably(struct nb_volume *v, bool dirty)
{
    ntfs_volume *vol = v->vol;
    le16 f = dirty ? (le16)(vol->flags | VOLUME_IS_DIRTY)
                   : (le16)(vol->flags & ~VOLUME_IS_DIRTY);
    if (ntfs_volume_write_flags(vol, f))
        return v->failed ? EIO : cur_errno();
    return flush_all(v);
}

static int set_in_use(struct nb_volume *v)
{
    return set_flag_durably(v, true);
}

/* Called by every mutating entry point after its argument checks and before
 * anything else (including hold_release) touches the device. Quiescent -> busy:
 * the marker is durable (written + device sync) before the first mutating byte.
 * On failure nothing was changed by the caller, the latch is set, EIO. */
static int remark_busy(struct nb_volume *v)
{
    if (!v->quiescent)
        return 0;
    v->quiescent = false;               /* conservative: the marker may be partly on disk */
    if (set_in_use(v)) {
        latch(v);
        return EIO;
    }
    return 0;
}

#ifndef NB_NO_CACHE
/*
 * Allocator cursors. libntfs-3g starts every session with data1_zone_pos at the
 * start of the data zone and mft_data_pos at record 24, and a first allocation
 * walks the bitmap from there in 4 KiB device reads until it finds a free bit:
 * on a large, mostly allocated volume that is tens of thousands of synchronous
 * reads before the first small file can be created. Both bitmaps are walked here
 * once, in 1 MiB reads, and the cursor is moved to the first 4 KiB piece (the
 * library's NTFS_LCNALLOC_BSIZE / PAGE_SIZE step) that contains a free bit. The
 * pieces skipped are all 0xFF, i.e. the allocator would have read and passed
 * over exactly them (lcnalloc.c: a piece with no zero bit yields no cluster and
 * the scan continues at the next piece; mft.c: bytes equal to 0xff are skipped),
 * so the first allocation lands on the same cluster / record as without the
 * seed; the library re-verifies every bit it hands out anyway. Read-only on the
 * device. Failure to read just leaves the library defaults.
 */
#define NB_SEED_READ (1u << 20)
#define NB_SEED_PIECE 4096u

/* Index of the first byte >= from (bitmap offset) that is not 0xFF, or -1. */
static s64 first_open_byte(ntfs_attr *na, s64 from, s64 limit, uint8_t *buf)
{
    for (s64 o = from; o < limit;) {
        s64 want = limit - o < (s64)NB_SEED_READ ? limit - o : (s64)NB_SEED_READ;
        s64 r = ntfs_attr_pread(na, o, want, buf);
        if (r <= 0)
            return -1;
        for (s64 i = 0; i < r; i++)
            if (buf[i] != 0xFF)
                return o + i;
        o += r;
    }
    return -1;
}

static void seed_alloc_cursors(struct nb_volume *v)
{
    ntfs_volume *vol = v->vol;
    uint8_t *buf = malloc(NB_SEED_READ);
    if (!buf)
        return;
    int saved = errno;
    if (vol->lcnbmp_na && vol->data1_zone_pos == vol->mft_zone_end && !vol->full_zones) {
        s64 from = vol->data1_zone_pos >> 3;
        s64 limit = (vol->nr_clusters + 7) >> 3;
        if (limit > vol->lcnbmp_na->data_size)
            limit = vol->lcnbmp_na->data_size;
        s64 at = first_open_byte(vol->lcnbmp_na, from, limit, buf);
        s64 pieces = at < 0 ? 0 : (at - from) / NB_SEED_PIECE;
        if (pieces > 0)
            vol->data1_zone_pos = (from + pieces * NB_SEED_PIECE) << 3;
    }
    if (vol->mftbmp_na && vol->mft_data_pos == 24) {
        s64 limit = vol->mftbmp_na->initialized_size;
        s64 recs = (s64)(vol->mft_na->allocated_size >> vol->mft_record_size_bits);
        if (limit > (recs + 7) >> 3)
            limit = (recs + 7) >> 3;
        /* The library never hands out records below RESERVED_MFT_RECORDS (64, a
         * private constant of mft.c): it moves a smaller start position up to it. */
        s64 at = first_open_byte(vol->mftbmp_na, 64 / 8, limit, buf);
        if (at > 64 / 8 && at * 8 < recs)
            vol->mft_data_pos = at * 8;
    }
    free(buf);
    errno = saved;
}
#else
static void seed_alloc_cursors(struct nb_volume *v) { (void)v; }
#endif

int nb_mount(const nb_device *dev, bool want_rw, nb_volume **out, nb_volume_info *info)
{
    struct nb_volume *v;
    if (!out || !info)
        return EINVAL;
    *out = NULL;
    int e = session_new(dev, &v, NB_BLK_BUDGET);
    if (e)
        return e;

    /* Step 1: inspect read-only. Nothing can be written in this mode. */
    e = lib_mount(v, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    if (!e)
        e = post_mount(v, !NB_LAZY_FREE);
    if (e)
        goto fail;

    nb_ro_reason why = NB_RO_NONE;
    if (!want_rw)
        why = NB_RO_REQUESTED;
    else if (!dev->writable)
        why = NB_RO_DEVICE;
    else if (v->vol->flags & VOLUME_IS_DIRTY)
        why = NB_RO_DIRTY_FLAG;
    else {
        int he;
        bool hib = hiberfil_present(v, &he);
        /* A hibernation check that itself fails (hiberfil.sys is a directory,
         * unreadable, ...) cannot prove the volume is not hibernated. */
        if (he || hib)
            why = NB_RO_HIBERNATED;
    }

    if (why != NB_RO_NONE && NB_LAZY_FREE && (e = load_free_space(v)))
        goto fail;                      /* staying on the inspection mount */
    if (why == NB_RO_NONE) {
        /* Step 2: the library performs its own journal/hibernation checks on a
         * read/write mount and fails BEFORE writing anything if they fail
         * (verified in volume.c: the only writes in ntfs_device_mount are
         * $LogFile reset (needs RECOVER, never passed) and fix_txf_data, both
         * after all checks). Never RECOVER, never IGNORE_HIBERFILE. */
        e = lib_umount(v);
        if (e)
            goto fail;
        e = lib_mount(v, NTFS_MNT_NONE);
        if (e == ENOTSUP || e == EOPNOTSUPP) {
            why = NB_RO_UNCLEAN_JOURNAL;
        } else if (e == EPERM) {
            why = NB_RO_HIBERNATED;
        } else if (e) {
            goto fail;
        } else {
            e = post_mount(v, true);
            if (e)
                goto fail;
        }
        if (why != NB_RO_NONE) {
            e = lib_mount(v, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
            if (!e)
                e = post_mount(v, true);
            if (e)
                goto fail;
        }
    }
    if (why == NB_RO_NONE) {
        /* Allocator seeding first: it only reads, and a failed read on a read/write
         * volume latches the failure fence (cb_read). Doing it before the in-use
         * marker means such a mount takes the read-only fallback below with the
         * marker never written, instead of ending up "read/write" but already
         * failed with a stuck marker. */
        seed_alloc_cursors(v);
        e = v->failed ? EIO : set_in_use(v);
    }
    if (why == NB_RO_NONE && e) {
        /* A read during seeding failed or the in-use marker could not be made
         * durable, so we must not modify anything. NB_RO_DIRTY_FLAG is the
         * closest existing reason: the volume's dirty-flag state is not under our
         * control, and that is what the caller shows. Writes are refused
         * (rw=false) before the read/write session is torn down; its failure
         * latch does not carry over. */
        v->rw = false;
        lib_umount(v);
        v->failed = false;
        v->wrote = false;
        why = NB_RO_DIRTY_FLAG;
        e = lib_mount(v, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
        if (!e)
            e = post_mount(v, true);
        if (e)
            goto fail;
    }
    v->ro = why;
    fill_info(v, info);
    *out = v;
    return 0;

fail:
    if (v->vol)
        lib_umount(v);
    session_free(v);
    return e ? e : EIO;
}

int nb_unmount(nb_volume *v)
{
    if (!v)
        return EINVAL;
    int e = 0;
    if (v->vol)
        e = hold_release(v);            /* a failed deferred close is reported here */
    if (!e && v->vol && v->rw && !v->failed && !v->quiescent) {
        /* (quiescent: already exactly what this would leave behind)
         * Everything else first; the flag is cleared only after all other data
         * and metadata reached the device. If anything fails the flag stays set
         * (the next mount is read-only) and the error is reported. */
        e = flush_all(v);
        if (!e)
            e = set_flag_durably(v, false);
    }
    int ue = lib_umount(v);
    session_free(v);
    return e ? e : ue;
}

int nb_sync(nb_volume *v)
{
    if (!v || !v->vol)
        return EINVAL;
    if (v->failed)
        return EIO;
    if (!v->rw)
        return 0;
    int e = hold_release(v);
    if (e)
        return e;
    return flush_all(v);
}

int nb_quiesce(nb_volume *v)
{
    if (!v || !v->vol)
        return EINVAL;
    if (!v->rw || v->quiescent)
        return 0;
    if (v->failed)
        return EIO;                     /* never clear the marker once latched */
    /* Order: deferred metadata, library metadata + device sync (flush_all), and
     * only then the marker, followed by its own flush. */
    int e = hold_release(v);
    if (!e)
        e = flush_all(v);
    if (!e && v->failed)
        e = EIO;
    if (!e)
        e = set_flag_durably(v, false);
    if (e) {
        latch(v);                       /* marker stays set (or the data was already durable) */
        return EIO;
    }
    v->quiescent = true;
    return 0;
}

int nb_is_quiescent(nb_volume *v)
{
    return v && v->vol && (!v->rw || (v->quiescent && !v->failed)) ? 1 : 0;
}

int nb_flush_metadata(nb_volume *v)
{
    if (!v || !v->vol)
        return EINVAL;
    if (!v->rw)
        return 0;                       /* read-only: nothing is ever held */
    if (v->failed)
        return EIO;
    return hold_release(v);             /* no-op when nothing is held; EIO + latch if the deferred write fails */
}

int nb_volume_get_info(nb_volume *v, nb_volume_info *info)
{
    if (!v || !v->vol || !info)
        return EINVAL;
    fill_info(v, info);
    return 0;
}

bool nb_has_failed(nb_volume *v)
{
    return v ? v->failed : false;
}

nb_ref nb_root(nb_volume *v)
{
    return v ? v->root_ref : 0;
}

/* ------------------------------------------------------------------------ */
/* Inode helpers                                                              */
/* ------------------------------------------------------------------------ */

static int mod_check(struct nb_volume *v)
{
    if (!v || !v->vol)
        return EINVAL;
    if (!v->rw || !v->dev.writable)
        return EROFS;
    if (v->failed)
        return EIO;
    return 0;
}


/* Open by reference. Metadata records are never reachable; the sequence
 * number is validated here (the library skips it for cached inodes and
 * reports EIO for a mismatch). Open by record number alone, then compare. */
static int open_ref(struct nb_volume *v, nb_ref ref, ntfs_inode **out)
{
    *out = NULL;
    if (!v || !v->vol)
        return EINVAL;
    u64 rec = ref & MFT_REF_MASK_CPU;
    u16 seq = (u16)(ref >> 48);
    if (rec < FILE_first_user && rec != FILE_root)
        return EPERM;
    if ((s64)rec >= (v->vol->mft_na->data_size >> v->vol->mft_record_size_bits))
        return ENOENT;
    if (hold_is(v, ref))
        return EIO;                     /* never open the held inode twice (callers release first) */
    ntfs_inode *ni = ntfs_inode_open(v->vol, rec);
    if (!ni)
        return cur_errno();
    if (MREF_LE(ni->mrec->base_mft_record) != 0) {
        ntfs_inode_close(ni);
        return ENOENT;
    }
    if (le16_to_cpu(ni->mrec->sequence_number) != seq) {
        ntfs_inode_close(ni);
        return ESTALE;
    }
    *out = ni;
    return 0;
}

static bool ni_is_dir(ntfs_inode *ni)
{
    return (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) != 0;
}

static bool ni_is_reparse(ntfs_inode *ni)
{
    return (ni->flags & FILE_ATTR_REPARSE_POINT) != 0;
}

static int open_dir(struct nb_volume *v, nb_ref ref, ntfs_inode **out)
{
    int e = open_ref(v, ref, out);
    if (e)
        return e;
    if (!ni_is_dir(*out)) {
        ntfs_inode_close(*out);
        *out = NULL;
        return ENOTDIR;
    }
    return 0;
}

/* Scan the $FILE_NAME attributes of ni: count non-DOS names, find the parent,
 * and tell whether a non-DOS name equal (case-insensitively) to u exists in
 * directory dir_mft. DOS 8.3 aliases are not user visible. */
static int scan_names2(struct nb_volume *v, ntfs_inode *ni, s64 dir_mft,
                       const ntfschar *u, int n, bool *visible,
                       uint32_t *nlink, nb_ref *parent, bool *exact,
                       ntfschar *stored, int *stored_n)
{
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    if (!ctx)
        return cur_errno();
    bool vis = false, ex = false;
    uint32_t links = 0;
    nb_ref par = 0;
    while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE, 0,
                             NULL, 0, ctx)) {
        ATTR_RECORD *a = ctx->attr;
        if (a->non_resident)
            continue;
        u32 vlen = le32_to_cpu(a->value_length);
        if (vlen < offsetof(FILE_NAME_ATTR, file_name) ||
            le16_to_cpu(a->value_offset) + (u64)vlen > le32_to_cpu(a->length))
            continue;
        FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)a + le16_to_cpu(a->value_offset));
        if (vlen < offsetof(FILE_NAME_ATTR, file_name) + 2u * fn->file_name_length)
            continue;
        if (fn->file_name_type == FILE_NAME_DOS)
            continue;
        links++;
        if (!par)
            par = le64_to_cpu(fn->parent_directory);
        if (dir_mft >= 0 && n > 0 &&
            (s64)MREF_LE(fn->parent_directory) == dir_mft &&
            ntfs_names_are_equal(fn->file_name, fn->file_name_length, u, n,
                                 IGNORE_CASE, v->vol->upcase, v->vol->upcase_len)) {
            bool is_exact = ntfs_names_are_equal(fn->file_name, fn->file_name_length,
                                 u, n, CASE_SENSITIVE, v->vol->upcase, v->vol->upcase_len);
            /* an exact spelling always wins over a case-insensitive one */
            if (stored && (!vis || (is_exact && !ex))) {
                memcpy(stored, fn->file_name, 2u * fn->file_name_length);
                *stored_n = fn->file_name_length;
            }
            vis = true;
            if (is_exact)
                ex = true;
        }
    }
    int e = errno;
    ntfs_attr_put_search_ctx(ctx);
    if (e != ENOENT)
        return e > 0 ? e : EIO;
    if (visible) *visible = vis;
    if (nlink) *nlink = links ? links : 1;
    if (parent) *parent = par;
    if (exact) *exact = ex;
    return 0;
}

static int scan_names(struct nb_volume *v, ntfs_inode *ni, s64 dir_mft,
                      const ntfschar *u, int n, bool *visible,
                      uint32_t *nlink, nb_ref *parent, bool *exact)
{
    return scan_names2(v, ni, dir_mft, u, n, visible, nlink, parent, exact, NULL, NULL);
}

/* Everything except nlink/parent: cannot fail. */
static void fill_attr_known(ntfs_inode *ni, nb_attr *a, uint32_t nlink, nb_ref parent)
{
    memset(a, 0, sizeof *a);
    a->ref = MK_MREF(ni->mft_no, le16_to_cpu(ni->mrec->sequence_number));
    a->parent = ni->mft_no == FILE_root ? a->ref : parent;
    uint32_t fl = le32_to_cpu(ni->flags);
    bool dir = ni_is_dir(ni);
    a->type = ni_is_reparse(ni) ? NB_REPARSE : (dir ? NB_DIR : NB_FILE);
    a->ntfs_flags = fl & (NB_FLAG_READONLY | NB_FLAG_HIDDEN | NB_FLAG_SYSTEM |
                          NB_FLAG_COMPRESSED | NB_FLAG_ENCRYPTED | NB_FLAG_SPARSE);
    a->nlink = nlink;
    if (!dir) {
        a->size = ni->data_size < 0 ? 0 : (uint64_t)ni->data_size;
        a->alloc_size = ni->allocated_size < 0 ? 0 : (uint64_t)ni->allocated_size;
    }
    a->btime = ntfs_to_ts(ni->creation_time);
    a->mtime = ntfs_to_ts(ni->last_data_change_time);
    a->ctime = ntfs_to_ts(ni->last_mft_change_time);
    a->atime = ntfs_to_ts(ni->last_access_time);
}

static int fill_attr(struct nb_volume *v, ntfs_inode *ni, nb_attr *a)
{
    uint32_t nlink = 1;
    nb_ref parent = 0;
    int e = scan_names(v, ni, -1, NULL, 0, NULL, &nlink, &parent, NULL);
    if (e)
        return e;
    fill_attr_known(ni, a, nlink, parent);
    return 0;
}

int nb_getattr(nb_volume *v, nb_ref ref, nb_attr *out)
{
    ntfs_inode *ni;
    if (!v || !out)
        return EINVAL;
    if (hold_is(v, ref)) {              /* the held inode is the current state */
        if (le16_to_cpu(v->hold->mrec->sequence_number) != (u16)(ref >> 48))
            return ESTALE;
        return fill_attr(v, v->hold, out);
    }
    int e = open_ref(v, ref, &ni);
    if (e)
        return e;
    e = fill_attr(v, ni, out);
    int ce = close_ni(v, ni);
    return e ? e : ce;
}

/* Resolve a user-visible name in an open directory and open the target.
 * The target is never the directory itself (or `avoid`): the library must not
 * hold the same inode open twice. */
static int lookup_open(struct nb_volume *v, ntfs_inode *dir, const ntfschar *u, int n,
                       ntfs_inode *avoid, ntfs_inode **out,
                       ntfschar *stored, int *stored_n)
{
    u64 m;
    *out = NULL;
    int e = find_child(v, dir, u, n, &m);
    if (e)
        return e;
    u64 rec = MREF(m);
    if (rec < FILE_first_user)
        return ENOENT;
    if (rec == dir->mft_no || (avoid && rec == avoid->mft_no))
        return EIO;                     /* corrupt: entry points at its own directory */
    if ((s64)rec >= (v->vol->mft_na->data_size >> v->vol->mft_record_size_bits))
        return ENOENT;
    ntfs_inode *ni = ntfs_inode_open(v->vol, rec);
    if (!ni)
        return cur_errno();
    bool vis = false;
    if (MREF_LE(ni->mrec->base_mft_record) != 0) {
        e = ENOENT;
    } else if ((e = scan_names2(v, ni, (s64)dir->mft_no, u, n, &vis, NULL, NULL, NULL,
                          stored, stored_n)) == 0 && !vis) {
        e = ENOENT;                     /* DOS-only alias, or index/inode mismatch */
    }
    if (e) {
        ntfs_inode_close(ni);
        return e;
    }
    *out = ni;
    return 0;
}

int nb_lookup(nb_volume *v, nb_ref dir, const char *name, nb_attr *out,
              char stored_name[NB_NAME_MAX])
{
    ntfschar u[NB_NAME_UNITS + 1], st[NB_NAME_UNITS + 1];
    int n, e, sn = 0;
    ntfs_inode *d, *ni;
    if (!v || !out || !name)
        return EINVAL;
    if ((e = parse_name(v, name, false, u, &n)))
        return e;
    if ((e = hold_release(v)))
        return e;
    if ((e = open_dir(v, dir, &d)))
        return e;
    if (is_dots(u, n)) {
        e = ENOENT;
    } else if ((e = lookup_open(v, d, u, n, NULL, &ni, st, &sn)) == 0) {
        e = fill_attr(v, ni, out);
        int ce = close_ni(v, ni);
        if (!e) e = ce;
        if (!e && stored_name) {
            /* sn == 0 cannot happen (visible name found); an unconvertible
             * stored spelling falls back to the query, which matched it. */
            if (sn <= 0 || ucs_to_name(st, sn, stored_name) < 0) {
                strncpy(stored_name, name, NB_NAME_MAX - 1);
                stored_name[NB_NAME_MAX - 1] = 0;
            }
        }
    }
    int ce = close_ni(v, d);
    return e ? e : ce;
}

struct rd_ctx {
    nb_dirent_cb cb;
    void *ctx;
    int err;
};

static int rd_fill(void *dirent, const ntfschar *name, const int len, const int ntype,
                   const s64 pos, const MFT_REF mref, const unsigned dt)
{
    struct rd_ctx *r = dirent;
    (void)pos;
    if (ntype == FILE_NAME_DOS || len <= 0 || len > NB_NAME_UNITS)
        return 0;
    u64 rec = MREF(mref);
    if (rec < FILE_first_user)          /* metadata (the library already hides it) */
        return 0;
    nb_type t;
    switch (dt) {
    case NTFS_DT_DIR: t = NB_DIR; break;
    case NTFS_DT_LNK:
    case NTFS_DT_REPARSE: t = NB_REPARSE; break;
    case NTFS_DT_UNKNOWN: return 0;     /* inode could not be decoded */
    default: t = NB_FILE; break;
    }
    char buf[3 * NB_NAME_UNITS + 1];
    if (ucs_to_name(name, len, buf) < 0)
        return 0;                       /* not valid UTF-16 */
    if (!strcmp(buf, ".") || !strcmp(buf, "..") || strchr(buf, '/'))
        return 0;                       /* would confuse path handling */
    int e = r->cb(r->ctx, buf, (nb_ref)mref, t);
    if (e) {
        r->err = e;
        return -1;
    }
    return 0;
}

int nb_readdir(nb_volume *v, nb_ref dir, nb_dirent_cb cb, void *ctx)
{
    ntfs_inode *d;
    if (!v || !cb)
        return EINVAL;
    int e = hold_release(v);
    if (e)
        return e;
    e = open_dir(v, dir, &d);
    if (e)
        return e;
    struct rd_ctx r = { cb, ctx, 0 };
    s64 pos = 0;
    if (ntfs_readdir(d, &pos, &r, rd_fill))
        e = r.err ? r.err : cur_errno();
    int ce = close_ni(v, d);
    return e ? e : ce;
}

/* ------------------------------------------------------------------------ */
/* Create / remove / rename                                                   */
/* ------------------------------------------------------------------------ */

int nb_create(nb_volume *v, nb_ref dir, const char *name, bool is_dir, nb_attr *out)
{
    ntfschar u[NB_NAME_UNITS + 1];
    int n, e;
    ntfs_inode *d, *ni;
    if (!v || !out || !name)
        return EINVAL;
    if ((e = mod_check(v)))
        return e;
    if ((e = parse_name(v, name, true, u, &n)))
        return e;
    if ((e = remark_busy(v)))
        return e;
    if ((e = hold_release(v)))
        return e;
    if ((e = open_dir(v, dir, &d)))
        return e;
    u64 m;
    if (ni_is_reparse(d)) {
        e = ENOTSUP;
    } else if ((e = find_child(v, d, u, n, &m)) == 0) {
        e = EEXIST;                     /* includes DOS aliases */
    } else if (e == ENOENT) {
        ni = ntfs_create(d, const_cpu_to_le32(0), u, (u8)n, is_dir ? S_IFDIR : S_IFREG);
        if (!ni) {
            e = v->failed ? EIO : cur_errno();
        } else {
            /* Point of no return: the file exists. Everything the caller needs
             * is taken from the open inode with calls that cannot fail. */
            e = 0;
            fill_attr_known(ni, out, 1,
                            MK_MREF(d->mft_no, le16_to_cpu(d->mrec->sequence_number)));
            NInoSetDirty(ni);
            /* closing needs the parent to sync its index: avoid reopening */
            if (ntfs_inode_close_in_dir(ni, d)) {
                int ce = v->failed ? EIO : cur_errno();
                if (!e) e = ce;
            }
            ntfs_inode_update_times(d, NTFS_UPDATE_MCTIME);
        }
    }
    int ce = close_ni(v, d);
    if (!e) e = ce;
    if (e)
        memset(out, 0, sizeof *out);
    return v->failed ? EIO : e;
}

/* ntfs_delete() always closes both inodes it is given. */
static int unlink_name(struct nb_volume *v, ntfs_inode *dir, ntfs_inode *ni,
                       const ntfschar *u, int n)
{
    /* ntfs_delete() matches the stored spelling exactly: resolve it first */
    ntfschar st[NB_NAME_UNITS + 1];
    int sn = 0;
    int e = scan_names2(v, ni, (s64)dir->mft_no, u, n, NULL, NULL, NULL, NULL, st, &sn);
    if (e || sn == 0) {
        close_ni(v, ni);
        close_ni(v, dir);
        return e ? e : ENOENT;
    }
    u = st;
    n = sn;
    if (ntfs_delete(v->vol, NULL, ni, dir, u, (u8)n))
        return v->failed ? EIO : cur_errno();
    return v->failed ? EIO : 0;
}

int nb_remove(nb_volume *v, nb_ref dir, const char *name, nb_ref ref)
{
    ntfschar u[NB_NAME_UNITS + 1];
    int n, e;
    ntfs_inode *d, *ni;
    if (!v || !name)
        return EINVAL;
    if ((e = mod_check(v)))
        return e;
    if ((e = parse_name(v, name, false, u, &n)))
        return e;
    if (is_dots(u, n))
        return EINVAL;
    if ((ref & MFT_REF_MASK_CPU) < FILE_first_user)
        return EPERM;
    if ((e = remark_busy(v)))
        return e;
    if ((e = hold_release(v)))
        return e;
    if ((e = open_dir(v, dir, &d)))
        return e;
    if (ni_is_reparse(d)) {
        close_ni(v, d);
        return ENOTSUP;
    }
    if ((e = lookup_open(v, d, u, n, NULL, &ni, NULL, NULL))) {
        close_ni(v, d);
        return e;
    }
    if (MK_MREF(ni->mft_no, le16_to_cpu(ni->mrec->sequence_number)) != ref)
        e = ESTALE;
    else if (ni_is_dir(ni) && ntfs_check_empty_dir(ni))
        e = cur_errno();                /* ENOTEMPTY (also if it has 2+ links) */
    if (e) {
        close_ni(v, ni);
        close_ni(v, d);
        return e;
    }
    return unlink_name(v, d, ni, u, n);
}

/* Add a hard link name to ni in dir (rename building block). */
static int link_name(struct nb_volume *v, u64 ni_mft, u64 dir_mft,
                     const ntfschar *u, int n)
{
    ntfs_inode *ni = NULL, *d = NULL;
    int e = 0;
    if (ni_mft == dir_mft)
        return EINVAL;
    d = ntfs_inode_open(v->vol, dir_mft);
    if (!d)
        return cur_errno();
    ni = ntfs_inode_open(v->vol, ni_mft);
    if (!ni) {
        e = cur_errno();
        close_ni(v, d);
        return e;
    }
    if (ntfs_link(ni, d, u, (u8)n)) {
        e = cur_errno();
    } else {
        ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
        ntfs_inode_update_times(d, NTFS_UPDATE_MCTIME);
    }
    /* close the directory first: the new FILE_NAME sync needs it indexed */
    int ce = close_ni(v, d);
    if (!e) e = ce;
    ce = close_ni(v, ni);
    if (!e) e = ce;
    return v->failed ? EIO : e;
}

/* Remove the name u in dir_mft, which must resolve to ni_mft. */
static int unlink_expect(struct nb_volume *v, u64 dir_mft, const ntfschar *u, int n,
                         u64 ni_mft)
{
    ntfs_inode *d = ntfs_inode_open(v->vol, dir_mft);
    if (!d)
        return cur_errno();
    u64 m;
    int e = find_child(v, d, u, n, &m);
    if (e == 0 && MREF(m) != ni_mft)
        e = ESTALE;
    if (e == 0 && ni_mft == dir_mft)
        e = EIO;
    if (e) {
        close_ni(v, d);
        return e;
    }
    ntfs_inode *ni = ntfs_inode_open(v->vol, ni_mft);
    if (!ni) {
        e = cur_errno();
        close_ni(v, d);
        return e;
    }
    return unlink_name(v, d, ni, u, n);
}

/* First non-DOS parent directory of ni (directories have exactly one name). */
static int parent_mft(struct nb_volume *v, ntfs_inode *ni, u64 *out)
{
    nb_ref par = 0;
    int e = scan_names(v, ni, -1, NULL, 0, NULL, NULL, &par, NULL);
    if (e)
        return e;
    if (!par)
        return EIO;
    *out = MREF(par);
    return 0;
}

/* Is ddir inside the subtree rooted at src_mft (or equal to it)? Walks the
 * parent chain; never opens an inode that is already open. */
static int check_not_in_subtree(struct nb_volume *v, u64 src_mft, ntfs_inode *sdir,
                                ntfs_inode *ddir)
{
    ntfs_inode *cur = ddir;
    bool owned = false;
    int e = 0;
    for (int depth = 0;; depth++) {
        if (depth >= 4096) { e = EIO; break; }
        if (cur->mft_no == src_mft) { e = EINVAL; break; }
        if (cur->mft_no == FILE_root) break;
        u64 p;
        if ((e = parent_mft(v, cur, &p)))
            break;
        if (p == FILE_root) break;      /* reached the root without meeting src */
        if (p == src_mft) { e = EINVAL; break; }
        if (p < FILE_first_user || p == cur->mft_no || p == ddir->mft_no) {
            e = EIO;                    /* corrupt parent chain / cycle */
            break;
        }
        ntfs_inode *next = sdir;
        bool next_owned = false;
        if (p != sdir->mft_no) {
            next = ntfs_inode_open(v->vol, p);
            if (!next) { e = cur_errno(); break; }
            next_owned = true;
        }
        if (owned)
            close_ni(v, cur);
        cur = next;
        owned = next_owned;
    }
    if (owned)
        close_ni(v, cur);
    return e;
}

static int make_tmp_name(struct nb_volume *v, ntfs_inode *d, ntfschar *u, int *n)
{
    for (int tries = 0; tries < 64; tries++) {
        char buf[48];
        snprintf(buf, sizeof buf, ".nbtmp-%08x", ++v->tmp_seq);
        int len = (int)strlen(buf);
        for (int i = 0; i < len; i++)
            u[i] = cpu_to_le16((u16)buf[i]);
        *n = len;
        u64 m;
        int e = find_child(v, d, u, len, &m);
        if (e == ENOENT)
            return 0;
        if (e != 0)
            return e;
    }
    return EEXIST;
}


/* Rename = add the new name, then remove the old one (no atomic primitive
 * exists in libntfs-3g); on any failure the new name is rolled back.
 * Replacing an existing target follows ntfs_fuse_safe_rename(): the old
 * target is first kept under a temporary name until the new name is in place. */
int nb_rename(nb_volume *v, nb_ref src_dir, const char *src_name, nb_ref src_ref,
              nb_ref dst_dir, const char *dst_name, bool replace)
{
    ntfschar su[NB_NAME_UNITS + 1], du[NB_NAME_UNITS + 1], tu[NB_NAME_UNITS + 1];
    int sn, dn, tn = 0, e;
    if (!v || !src_name || !dst_name)
        return EINVAL;
    if ((e = mod_check(v)))
        return e;
    if ((e = parse_name(v, src_name, false, su, &sn)))
        return e;
    if ((e = parse_name(v, dst_name, true, du, &dn)))
        return e;
    if (is_dots(su, sn))
        return EINVAL;

    bool same_dir = (src_dir & MFT_REF_MASK_CPU) == (dst_dir & MFT_REF_MASK_CPU);
    if (same_dir && src_dir != dst_dir)
        return ESTALE;
    if ((e = remark_busy(v)))
        return e;
    ntfs_inode *sdir = NULL, *ddir = NULL, *sni = NULL, *dni = NULL;
    if ((e = hold_release(v)))
        return e;
    if ((e = open_dir(v, src_dir, &sdir)))
        return e;
    ddir = sdir;
    if (!same_dir && (e = open_dir(v, dst_dir, &ddir))) {
        close_ni(v, sdir);
        return e;
    }
    u64 smft = 0, dmft = 0, sdmft = sdir->mft_no, ddmft = ddir->mft_no;
    bool s_dir = false, dest_exists = false, case_only = false, noop = false;

    if (ni_is_reparse(ddir) || ni_is_reparse(sdir)) { e = ENOTSUP; goto out; }
    {
        u64 sm;
        if (find_child(v, sdir, su, sn, &sm) == 0 && ddir != sdir &&
            MREF(sm) == ddir->mft_no) {
            e = EINVAL;                 /* a directory into itself */
            goto out;
        }
    }
    if ((e = lookup_open(v, sdir, su, sn, ddir, &sni, NULL, NULL)))
        goto out;
    if (MK_MREF(sni->mft_no, le16_to_cpu(sni->mrec->sequence_number)) != src_ref) {
        e = ESTALE;                     /* the name now refers to something else */
        goto out;
    }
    smft = sni->mft_no;
    s_dir = ni_is_dir(sni);

    u64 m;
    e = find_child(v, ddir, du, dn, &m);
    if (e == 0) {
        dest_exists = true;
        dmft = MREF(m);
        if (dmft < FILE_first_user) { e = EPERM; goto out; }
    } else if (e != ENOENT) {
        goto out;
    }
    e = 0;

    if (dest_exists && dmft == smft) {
        /* Same inode. A case-only rename is exactly: same directory, the
         * destination spelling is not stored (it resolved case-insensitively)
         * and the two names are equal ignoring case. Anything else (the same
         * spelling, another hard link of the file) changes nothing (POSIX). */
        bool vis = false, exact = false;
        if (!same_dir) { noop = true; goto out; }
        if ((e = scan_names(v, sni, (s64)sdmft, du, dn, &vis, NULL, NULL, &exact)))
            goto out;
        if (!exact && ntfs_names_are_equal(su, sn, du, dn, IGNORE_CASE,
                                           v->vol->upcase, v->vol->upcase_len))
            case_only = true;
        else
            noop = true;
    }
    close_ni(v, sni);
    sni = NULL;
    if (noop)
        goto out;

    if (s_dir && (e = check_not_in_subtree(v, smft, sdir, ddir)))
        goto out;

    bool d_dir = false;
    if (dest_exists && !case_only) {
        if (dmft == sdmft || dmft == ddmft) { e = EINVAL; goto out; }
        if (!replace) { e = EEXIST; goto out; }
        dni = ntfs_inode_open(v->vol, dmft);
        if (!dni) { e = cur_errno(); goto out; }
        bool vis = false;
        if (MREF_LE(dni->mrec->base_mft_record) != 0 ||
            (e = scan_names(v, dni, (s64)ddmft, du, dn, &vis, NULL, NULL, NULL))) {
            if (!e) e = EIO;
            goto out;
        }
        if (!vis) { e = EEXIST; goto out; }     /* a DOS alias is never replaced */
        d_dir = ni_is_dir(dni);
        if (s_dir && !d_dir) e = ENOTDIR;
        else if (!s_dir && d_dir) e = EISDIR;
        else if (d_dir && ntfs_check_empty_dir(dni)) e = cur_errno();   /* ENOTEMPTY */
        if (e) goto out;
        close_ni(v, dni);
        dni = NULL;
    }
    if (dest_exists || case_only) {
        if ((e = make_tmp_name(v, ddir, tu, &tn)))
            goto out;
    }
    /* All inodes are reopened per step (as the FUSE driver does per call). */
    close_ni(v, ddir == sdir ? NULL : ddir);
    close_ni(v, sdir);
    sdir = ddir = NULL;

    if (case_only) {
        if ((e = link_name(v, smft, sdmft, tu, tn)))
            return e;
        if ((e = unlink_expect(v, sdmft, su, sn, smft))) {
            unlink_expect(v, sdmft, tu, tn, smft);
            return e;
        }
        if ((e = link_name(v, smft, sdmft, du, dn))) {
            link_name(v, smft, sdmft, su, sn);      /* restore */
            unlink_expect(v, sdmft, tu, tn, smft);
            return e;
        }
        return unlink_expect(v, sdmft, tu, tn, smft);
    }
    if (!dest_exists) {
        if ((e = link_name(v, smft, ddmft, du, dn)))
            return e;
        if ((e = unlink_expect(v, sdmft, su, sn, smft))) {
            unlink_expect(v, ddmft, du, dn, smft);  /* roll back the new name */
            return e;
        }
        return 0;
    }
    /* replace an existing, different target */
    if ((e = link_name(v, dmft, ddmft, tu, tn)))
        return e;
    if ((e = unlink_expect(v, ddmft, du, dn, dmft))) {
        unlink_expect(v, ddmft, tu, tn, dmft);
        return e;
    }
    if ((e = link_name(v, smft, ddmft, du, dn))) {
        link_name(v, dmft, ddmft, du, dn);          /* put the old target back */
        unlink_expect(v, ddmft, tu, tn, dmft);
        return e;
    }
    if ((e = unlink_expect(v, sdmft, su, sn, smft))) {
        unlink_expect(v, ddmft, du, dn, smft);
        link_name(v, dmft, ddmft, du, dn);
        unlink_expect(v, ddmft, tu, tn, dmft);
        return e;
    }
    /* Drops the old target. The rename itself is complete: if only this last
     * removal fails the leftover ".nbtmp-" name is logged (as the reference
     * driver does) and success is returned. */
    if ((e = unlink_expect(v, ddmft, tu, tn, dmft)))
        ntfs_log_error("rename done; leftover temporary name not removed (error %d)\n", e);
    return 0;
out:
    if (sni) close_ni(v, sni);
    if (dni) close_ni(v, dni);
    if (ddir && ddir != sdir) close_ni(v, ddir);
    if (sdir) close_ni(v, sdir);
    return v->failed ? EIO : e;
}

/* ------------------------------------------------------------------------ */
/* File data                                                                  */
/* ------------------------------------------------------------------------ */

/* The data attribute of an open, validated inode, with the access checks. */
static int data_attr(ntfs_inode *ni, bool modify, ntfs_attr **nap)
{
    int e = 0;
    *nap = NULL;
    if (ni_is_reparse(ni))
        e = ENOTSUP;
    else if (ni_is_dir(ni))
        e = EISDIR;
    else if (ni->flags & FILE_ATTR_ENCRYPTED)
        e = EACCES;
    else if (modify && (ni->flags & FILE_ATTR_COMPRESSED))
        e = ENOTSUP;
    if (e)
        return e;
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) {
        e = errno == ENOENT ? EIO : cur_errno();
    } else if (na->data_flags & ATTR_IS_ENCRYPTED) {
        e = EACCES;
    } else if (modify && (na->data_flags & ATTR_COMPRESSION_MASK)) {
        e = ENOTSUP;
    }
    if (e) {
        if (na) ntfs_attr_close(na);
        return e;
    }
    *nap = na;
    return 0;
}

static int open_data(struct nb_volume *v, nb_ref ref, bool modify,
                     ntfs_inode **nip, ntfs_attr **nap)
{
    ntfs_inode *ni;
    int e = open_ref(v, ref, &ni);
    *nip = NULL;
    *nap = NULL;
    if (e)
        return e;
    if ((e = data_attr(ni, modify, nap))) {
        ntfs_inode_close(ni);
        return e;
    }
    *nip = ni;
    return 0;
}

int nb_read(nb_volume *v, nb_ref ref, uint64_t offset, void *buf, size_t len, size_t *done)
{
    ntfs_inode *ni;
    ntfs_attr *na;
    if (!v || !done || (len && !buf))
        return EINVAL;
    *done = 0;
    if (len > NB_MAX_IO || offset > (uint64_t)INT64_MAX ||
        len > (uint64_t)INT64_MAX - offset)
        return EINVAL;
    bool held = hold_is(v, ref);
    int e;
    if (held) {                         /* read through the held inode, which stays open */
        ni = v->hold;
        if (le16_to_cpu(ni->mrec->sequence_number) != (u16)(ref >> 48))
            return ESTALE;
        e = data_attr(ni, false, &na);
    } else {
        e = open_data(v, ref, false, &ni, &na);
    }
    if (e)
        return e;
    /* No atime update: reads never write to the volume. */
    uint64_t size = na->data_size < 0 ? 0 : (uint64_t)na->data_size;
    size_t want = 0;
    if (offset < size)
        want = (uint64_t)len > size - offset ? (size_t)(size - offset) : len;
    size_t got = 0;
    while (got < want) {
        s64 r = ntfs_attr_pread(na, (s64)(offset + got), (s64)(want - got),
                                (uint8_t *)buf + got);
        if (r <= 0) {
            if (got == 0)
                e = r < 0 ? cur_errno() : EIO;   /* data_size said bytes exist */
            break;
        }
        if ((uint64_t)r > want - got) { e = EIO; break; }
        got += (size_t)r;
    }
    ntfs_attr_close(na);
    int ce = held ? 0 : close_ni(v, ni);
    if (e || ce)
        return e ? e : ce;
    *done = got;
    return 0;
}

int nb_write(nb_volume *v, nb_ref ref, uint64_t offset, const void *buf, size_t len, size_t *done)
{
    ntfs_inode *ni;
    ntfs_attr *na;
    if (!v || !done || (len && !buf))
        return EINVAL;
    *done = 0;
    if (len > NB_MAX_IO || offset > (uint64_t)INT64_MAX ||
        len > (uint64_t)INT64_MAX - offset)
        return EINVAL;
    int e = mod_check(v);
    if (e)
        return e;
    if ((e = remark_busy(v)))
        return e;
    if (hold_is(v, ref)) {
        ni = v->hold;
        if (le16_to_cpu(ni->mrec->sequence_number) != (u16)(ref >> 48))
            return ESTALE;
        if ((e = data_attr(ni, true, &na)))
            return e;
    } else {
        if ((e = hold_release(v)))      /* another file: its deferred close happens now */
            return e;
        if ((e = open_data(v, ref, true, &ni, &na)))
            return e;
    }
    size_t got = 0;
    while (got < len) {
        size_t c = len - got > NB_WRITE_CHUNK ? NB_WRITE_CHUNK : len - got;
        s64 r = ntfs_attr_pwrite(na, (s64)(offset + got), (s64)c, (const uint8_t *)buf + got);
        if (r <= 0) {
            e = r < 0 ? cur_errno() : EIO;
            break;
        }
        got += (size_t)r;
        if ((size_t)r < c)
            break;
    }
    ntfs_attr_close(na);
    if (got > 0) {
        ni->flags |= FILE_ATTR_ARCHIVE;
        ntfs_inode_update_times(ni, NTFS_UPDATE_MCTIME);
    }
#ifndef NB_NO_CACHE
    v->hold = ni;                       /* closed (synced) by the next call that needs it */
    int ce = 0;
#else
    int ce = close_ni(v, ni);
#endif
    if (v->failed)
        return EIO;                     /* durability of what we wrote is unknown */
    if (ce)
        return ce;
    if (got == 0 && len != 0)
        return e ? e : EIO;
    *done = got;
    return 0;
}

int nb_truncate(nb_volume *v, nb_ref ref, uint64_t size)
{
    ntfs_inode *ni;
    ntfs_attr *na;
    if (!v)
        return EINVAL;
    if (size > (uint64_t)INT64_MAX)
        return EINVAL;
    int e = mod_check(v);
    if (e)
        return e;
    if ((e = remark_busy(v)))
        return e;
    if ((e = hold_release(v)))
        return e;
    if ((e = open_data(v, ref, true, &ni, &na)))
        return e;
    s64 old = na->data_size;
    if (ntfs_attr_truncate(na, (s64)size)) {
        e = cur_errno();
    } else {
        if (old != (s64)size)
            ni->flags |= FILE_ATTR_ARCHIVE;
        ntfs_inode_update_times(ni, NTFS_UPDATE_MCTIME);
    }
    ntfs_attr_close(na);
    int ce = close_ni(v, ni);
    if (v->failed)
        return EIO;
    return e ? e : ce;
}

int nb_set_times(nb_volume *v, nb_ref ref, const struct timespec *btime,
                 const struct timespec *mtime, const struct timespec *atime)
{
    ntfs_inode *ni;
    sle64 b = 0, m = 0, a = 0;
    bool set_b = false, set_m = false, set_a = false;
    bool now_m = false, now_a = false;
    if (!v)
        return EINVAL;
    int e = mod_check(v);
    if (e)
        return e;
    if (btime && btime->tv_nsec != UTIME_OMIT) {
        if (btime->tv_nsec == UTIME_NOW) return EINVAL;
        if ((e = ts_to_ntfs(btime, &b))) return e;
        set_b = true;
    }
    if (mtime && mtime->tv_nsec != UTIME_OMIT) {
        if (mtime->tv_nsec == UTIME_NOW) now_m = true;
        else if ((e = ts_to_ntfs(mtime, &m))) return e;
        else set_m = true;
    }
    if (atime && atime->tv_nsec != UTIME_OMIT) {
        if (atime->tv_nsec == UTIME_NOW) now_a = true;
        else if ((e = ts_to_ntfs(atime, &a))) return e;
        else set_a = true;
    }
    if ((e = remark_busy(v)))
        return e;
    if ((e = hold_release(v)))
        return e;
    if ((e = open_ref(v, ref, &ni)))
        return e;
    if (set_b || set_m || set_a || now_m || now_a) {
        ntfs_time_update_flags mask = NTFS_UPDATE_CTIME;
        if (now_a) mask |= NTFS_UPDATE_ATIME;
        if (now_m) mask |= NTFS_UPDATE_MTIME;
        if (set_b) ni->creation_time = b;
        if (set_m) ni->last_data_change_time = m;
        if (set_a) ni->last_access_time = a;
        ntfs_inode_update_times(ni, mask);  /* ctime = now, marks dirty (as utimens) */
    }
    int ce = close_ni(v, ni);
    if (v->failed)
        return EIO;
    return ce;
}
