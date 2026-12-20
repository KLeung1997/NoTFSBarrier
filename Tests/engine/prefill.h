/*
 * Test/bench helper: mark part of an image's $Bitmap as allocated, directly with
 * libntfs-3g on the image file (NOT through the bridge). Requires harness.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PREFILL_H
#define PREFILL_H
#include "ntfs-3g/types.h"
#include "ntfs-3g/layout.h"
#include "ntfs-3g/device.h"
#include "ntfs-3g/volume.h"
#include "ntfs-3g/attrib.h"
#include "ntfs-3g/bitmap.h"

static inline int lb_open(struct ntfs_device *d, int fl) { (void)fl; NDevSetOpen(d); return 0; }
static inline int lb_close(struct ntfs_device *d) { NDevClearOpen(d); return 0; }
static inline s64 lb_seek(struct ntfs_device *d, s64 off, int wh) { return lseek(*(int *)d->d_private, off, wh); }
static inline s64 lb_rd(struct ntfs_device *d, void *b, s64 c) { return read(*(int *)d->d_private, b, (size_t)c); }
static inline s64 lb_wr(struct ntfs_device *d, const void *b, s64 c) { return write(*(int *)d->d_private, b, (size_t)c); }
static inline s64 lb_pread(struct ntfs_device *d, void *b, s64 c, s64 o) { return pread(*(int *)d->d_private, b, (size_t)c, o); }
static inline s64 lb_pwrite(struct ntfs_device *d, const void *b, s64 c, s64 o) { return pwrite(*(int *)d->d_private, b, (size_t)c, o); }
static inline int lb_sync(struct ntfs_device *d) { (void)d; return 0; }
static inline int lb_stat(struct ntfs_device *d, struct stat *st) { return fstat(*(int *)d->d_private, st); }
static inline int lb_ioctl(struct ntfs_device *d, unsigned long r, void *a) { (void)d; (void)r; (void)a; errno = ENOTTY; return -1; }
static struct ntfs_device_operations lb_ops = { lb_open, lb_close, lb_seek, lb_rd, lb_wr, lb_pread, lb_pwrite, lb_sync, lb_stat, lb_ioctl };

/* Mark clusters [from_frac, to_frac) of the volume used in $Bitmap, leaving a short free
 * run (8 clusters) every ~2048 clusters, i.e. a partly full, fragmented volume. Setup
 * only, done directly with libntfs-3g on the file (not through the bridge). */
static inline void prefill_bitmap(const char *path, double from_frac, double to_frac, bool holes)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) { perror("open"); exit(2); }
    struct ntfs_device *nd = ntfs_device_alloc("bench", 0, &lb_ops, &fd);
    ntfs_volume *vol = nd ? ntfs_device_mount(nd, NTFS_MNT_NONE) : NULL;
    if (!vol) { printf("prefill: libntfs mount failed (%s)\n", strerror(errno)); exit(2); }
    s64 lo = (s64)((double)vol->nr_clusters * from_frac) / 8, hi = (s64)((double)vol->nr_clusters * to_frac) / 8;
    if (lo < vol->mft_zone_end / 8) lo = vol->mft_zone_end / 8;
    uint8_t *b = malloc(1 << 20);
    uint64_t st = 12345;
    for (s64 o = lo; o < hi;) {
        size_t n = (size_t)(hi - o > (1 << 20) ? (1 << 20) : hi - o);
        memset(b, 0xFF, n);
        for (size_t i = 0; holes && i + 256 <= n; i += 256)
            if (rng_next(&st) % 3 == 0) b[i + rng_next(&st) % 256] = 0;
        if (ntfs_attr_pwrite(vol->lcnbmp_na, o, (s64)n, b) != (s64)n) { printf("prefill write failed\n"); exit(2); }
        o += n;
    }
    free(b);
    if (ntfs_umount(vol, FALSE)) { printf("prefill umount failed\n"); exit(2); }
    close(fd);
}


#endif
