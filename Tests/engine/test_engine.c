/*
 * NTFS bridge test suite. Every scenario runs for device sector sizes 512
 * and 4096 on images made by mkntfs under build/test-images/ (regular
 * files only: nothing under /dev, nothing mounted by the OS, no sudo).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "harness.h"
#include "unsafe_images.h"
#include <sys/time.h>

int g_checks, g_fails;
int g_skip;                     /* set by a scenario that did not run */
const char *g_root;
char g_imgdir[512];

#define MiB (1ull << 20)
#define GiB (1ull << 30)

/* ---- small helpers ------------------------------------------------------- */

static void put_file(nb_volume *v, nb_ref dir, const char *name, const void *data,
                     size_t len, nb_ref *ref)
{
    nb_attr a;
    CHECK_RC(mk_file(v, dir, name, &a), 0);
    if (ref) *ref = a.ref;
    size_t off = 0;
    while (off < len) {
        size_t done = 0;
        int e = nb_write(v, a.ref, off, (const char *)data + off, len - off, &done);
        CHECK_RC(e, 0);
        if (e || !done) break;
        off += done;
    }
    CHECK_EQ(off, len);
}

static bool file_sha_is(nb_volume *v, nb_ref ref, const void *want, size_t len)
{
    uint8_t *got = NULL;
    size_t n = 0;
    if (read_all(v, ref, &got, &n)) return false;
    bool ok = n == len && sha_eq(sha_of(got, n), sha_of(want, len));
    free(got);
    return ok;
}

static int path_in(char *out, size_t n, const char *name, uint32_t S)
{
    ipath(out, n, name, S);
    return 0;
}

/* ======================================================================= */
/* a. probe / mount / unmount; non-NTFS rejected                             */
/* ======================================================================= */

static void t_probe_mount(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "a-base", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "TESTVOL"), 0);

    img m;
    nb_volume_info info;
    CHECK_RC(img_open(&m, p, S, true), 0);
    nb_device d = img_dev(&m);
    CHECK_RC(nb_probe(&d, &info), 0);
    CHECK(strcmp(info.label, "TESTVOL") == 0);
    CHECK_EQ(info.cluster_size, 4096);
    CHECK_EQ(info.ntfs_major, 3);
    CHECK_EQ(info.ntfs_minor, 1);
    CHECK(info.total_bytes > 60 * MiB && info.total_bytes <= m.size);
    CHECK(info.free_bytes > 50 * MiB && info.free_bytes < info.total_bytes);
    CHECK(info.serial != 0);
    CHECK_EQ(m.writes, 0);
    CHECK_EQ(m.syncs, 0);
    CHECK_EQ(m.violations, 0);
    CHECK(m.reads > 0);
    img_close(&m);

    /* argument validation */
    CHECK_RC(nb_probe(NULL, &info), EINVAL);
    CHECK_RC(nb_probe(&d, NULL), EINVAL);
    nb_device bad = d;
    bad.sector_size = 100;  CHECK_RC(nb_probe(&bad, &info), EINVAL);
    bad.sector_size = 768;  CHECK_RC(nb_probe(&bad, &info), EINVAL);
    bad = d; bad.pread = NULL; CHECK_RC(nb_probe(&bad, &info), EINVAL);
    bad = d; bad.pwrite = NULL; bad.writable = true; CHECK_RC(nb_probe(&bad, &info), EINVAL);
    nb_volume *vol = (nb_volume *)1;
    CHECK_RC(nb_mount(NULL, true, &vol, &info), EINVAL);
    CHECK(vol == NULL);

    /* requested read-only */
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_REQUESTED);
    nb_attr a;
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "x", &a), EROFS);
    CHECK_RC(nb_unmount(s.vol), 0); s.vol = NULL;
    CHECK_EQ(s.im.writes, 0); CHECK_EQ(s.im.syncs, 0); CHECK_EQ(s.im.violations, 0);
    img_close(&s.im);

    /* non-writable device, read/write wanted */
    CHECK_RC(sess_mount(&s, p, S, false, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_DEVICE);
    CHECK_RC(mk_dir(s.vol, nb_root(s.vol), "x", &a), EROFS);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0); CHECK_EQ(s.im.violations, 0);

    /* read/write */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    nb_volume_info i2;
    CHECK_RC(nb_volume_get_info(s.vol, &i2), 0);
    CHECK_EQ(i2.free_bytes, s.info.free_bytes);
    CHECK(!nb_has_failed(s.vol));
    CHECK_RC(nb_sync(s.vol), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));

    /* things that are not NTFS */
    static const struct { const char *name; int kind; } bads[] = {
        { "zeros", 0 }, { "random", 1 }, { "truncated", 2 }, { "onesector", 3 }, { "ntfs-sig-only", 4 },
    };
    for (size_t i = 0; i < sizeof bads / sizeof bads[0]; i++) {
        char bp[600];
        snprintf(bp, sizeof bp, "%s/a-%s-%u.img", g_imgdir, bads[i].name, S);
        int fd = open(bp, O_CREAT | O_RDWR | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (bads[i].kind == 0) { CHECK_EQ(ftruncate(fd, 1 * MiB), 0); }
        if (bads[i].kind == 1) {
            uint8_t *r = malloc(1 * MiB); fill_rand(r, 1 * MiB, 77);
            CHECK_EQ(write(fd, r, 1 * MiB), (ssize_t)(1 * MiB)); free(r);
        }
        if (bads[i].kind == 2) {                  /* first 3 MiB of a valid 64 MiB volume */
            close(fd);
            CHECK_RC(run_cmd("head -c %llu '%s' > '%s'", 3 * MiB, p, bp), 0);
            fd = open(bp, O_RDWR);
        }
        if (bads[i].kind == 3) {                  /* the boot sector only */
            close(fd);
            CHECK_RC(run_cmd("head -c %u '%s' > '%s'", S, p, bp), 0);
            fd = open(bp, O_RDWR);
        }
        if (bads[i].kind == 4) {                  /* valid-looking boot sector, rest zero */
            close(fd);
            CHECK_RC(run_cmd("head -c %u '%s' > '%s' && truncate -s 8m '%s'", S, p, bp, bp), 0);
            fd = open(bp, O_RDWR);
        }
        if (fd >= 0) close(fd);
        unsigned char before[32], after[32];
        CHECK_EQ(ui_file_digest(bp, before), 0);
        img mm;
        CHECK_RC(img_open(&mm, bp, S, true), 0);
        nb_device dd = img_dev(&mm);
        int e = nb_probe(&dd, &info);
        if (bads[i].kind <= 1) CHECK(e == EINVAL || e == ENOTSUP);
        else CHECK(e != 0);
        printf("      (%s: probe -> %d %s)\n", bads[i].name, e, e ? strerror(e) : "ok");
        nb_volume *vv = (nb_volume *)1;
        CHECK(nb_mount(&dd, true, &vv, &info) != 0);
        CHECK(vv == NULL);
        CHECK_EQ(mm.writes, 0);
        CHECK_EQ(mm.violations, 0);
        img_close(&mm);
        CHECK_EQ(ui_file_digest(bp, after), 0);
        CHECK(memcmp(before, after, 32) == 0);
        unlink(bp);
    }
}

/* ======================================================================= */
/* b. data integrity                                                         */
/* ======================================================================= */

static void t_data(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "b-data", S);
    CHECK_RC(make_image(p, S, 256 * MiB, "DATA"), 0);
    static const size_t sizes[] = { 0, 1, 4095, 4096, 4097, 1 * MiB, 64 * MiB };
    enum { N = sizeof sizes / sizeof sizes[0] };
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_ref root = nb_root(s.vol);
    nb_ref refs[N];
    sha want[N];
    for (int i = 0; i < N; i++) {
        size_t n = sizes[i];
        uint8_t *b = malloc(n ? n : 1);
        fill_rand(b, n, 1000 + i);
        want[i] = sha_of(b, n);
        char nm[64];
        snprintf(nm, sizeof nm, "file-%zu", n);
        put_file(s.vol, root, nm, b, n, &refs[i]);
        nb_attr a;
        CHECK_RC(nb_getattr(s.vol, refs[i], &a), 0);
        CHECK_EQ(a.size, n);
        CHECK(a.alloc_size >= n);
        CHECK_EQ(a.type, NB_FILE);
        CHECK_EQ(a.nlink, 1);
        CHECK(file_sha_is(s.vol, refs[i], b, n));
        /* odd-sized, odd-offset reads and reads past EOF */
        if (n > 10) {
            uint8_t tmp[5000];
            size_t done = 99;
            size_t off = n / 3, want_len = sizeof tmp;
            CHECK_RC(nb_read(s.vol, refs[i], off, tmp, want_len, &done), 0);
            size_t exp = n - off < want_len ? n - off : want_len;
            CHECK_EQ(done, exp);
            CHECK(memcmp(tmp, b + off, done) == 0);
        }
        size_t done = 99;
        uint8_t one;
        CHECK_RC(nb_read(s.vol, refs[i], n, &one, 1, &done), 0);
        CHECK_EQ(done, 0);
        CHECK_RC(nb_read(s.vol, refs[i], n + 1000, &one, 1, &done), 0);
        CHECK_EQ(done, 0);
        free(b);
    }
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));

    /* everything survives a remount */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    root = nb_root(s.vol);
    for (int i = 0; i < N; i++) {
        char nm[64];
        snprintf(nm, sizeof nm, "file-%zu", sizes[i]);
        nb_attr a;
        CHECK_RC(nb_lookup(s.vol, root, nm, &a, NULL), 0);
        CHECK_EQ(a.ref, refs[i]);
        uint8_t *got; size_t n;
        CHECK_RC(read_all(s.vol, a.ref, &got, &n), 0);
        CHECK(n == sizes[i] && sha_eq(sha_of(got, n), want[i]));
        free(got);
    }
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);

    /* argument validation on the data calls */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_attr a;
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "file-1", &a, NULL), 0);
    size_t done;
    uint8_t byte = 1;
    CHECK_RC(nb_write(s.vol, a.ref, 0, NULL, 1, &done), EINVAL);
    CHECK_RC(nb_write(s.vol, a.ref, 0, &byte, 1, NULL), EINVAL);
    CHECK_RC(nb_write(s.vol, a.ref, UINT64_MAX - 4, &byte, 8, &done), EINVAL);
    CHECK_RC(nb_write(s.vol, a.ref, (uint64_t)INT64_MAX, &byte, 1, &done), EINVAL);
    CHECK_RC(nb_write(s.vol, a.ref, 0, &byte, (size_t)2 * GiB, &done), EINVAL);
    CHECK_RC(nb_read(s.vol, a.ref, 0, &byte, (size_t)2 * GiB, &done), EINVAL);
    CHECK_RC(nb_read(s.vol, a.ref, UINT64_MAX, &byte, 1, &done), EINVAL);
    CHECK_RC(nb_truncate(s.vol, a.ref, UINT64_MAX), EINVAL);
    CHECK_RC(nb_read(s.vol, nb_root(s.vol), 0, &byte, 1, &done), EISDIR);
    CHECK_RC(nb_write(s.vol, nb_root(s.vol), 0, &byte, 1, &done), EISDIR);
    CHECK_RC(nb_truncate(s.vol, nb_root(s.vol), 0), EISDIR);
    CHECK_RC(nb_write(s.vol, a.ref, 0, &byte, 0, &done), 0);
    CHECK_EQ(done, 0);
    CHECK_RC(nb_sync(s.vol), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
}

/* Overwrite / read / truncate fuzz against an in-memory model. */
static void t_fuzz(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "b-fuzz", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "FUZZ"), 0);
    enum { MAXF = 3 * 1024 * 1024 };
    uint8_t *model = calloc(1, MAXF + 70000), *got = malloc(MAXF + 70000);
    size_t msize = 0;
    uint64_t rs = 0xC0FFEE ^ S;
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_attr a;
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "fuzz", &a), 0);
    int bad = 0;
    for (int it = 0; it < 3000 && !bad; it++) {
        unsigned op = rng_next(&rs) % 100;
        if (op < 55) {
            size_t off = rng_next(&rs) % (msize + 20000 + 1);
            if (off > MAXF) off = MAXF;
            size_t len = 1 + rng_next(&rs) % ((rng_next(&rs) % 8) ? 9000 : 60000);
            if (off + len > MAXF) len = MAXF - off;
            if (!len) continue;
            uint8_t *d = malloc(len);
            fill_rand(d, len, it + 1);
            size_t done = 0, tot = 0;
            while (tot < len) {
                int e = nb_write(s.vol, a.ref, off + tot, d + tot, len - tot, &done);
                if (e || !done) { CHECK_RC(e, 0); bad = 1; break; }
                tot += done;
            }
            if (off > msize) memset(model + msize, 0, off - msize);
            memcpy(model + off, d, len);
            if (off + len > msize) msize = off + len;
            free(d);
        } else if (op < 85) {
            size_t off = rng_next(&rs) % (msize + 100);
            size_t len = 1 + rng_next(&rs) % 70000;
            size_t done = 0;
            int e = nb_read(s.vol, a.ref, off, got, len, &done);
            size_t exp = off >= msize ? 0 : (msize - off < len ? msize - off : len);
            if (e || done != exp || memcmp(got, model + off, exp)) {
                CHECK_RC(e, 0); CHECK_EQ(done, exp); CHECK(0 && "read mismatch"); bad = 1;
            }
        } else {
            size_t ns = (op < 93) ? rng_next(&rs) % (msize + 1) : rng_next(&rs) % (MAXF / 2);
            CHECK_RC(nb_truncate(s.vol, a.ref, ns), 0);
            if (ns > msize) memset(model + msize, 0, ns - msize);
            msize = ns;
        }
        if (it % 500 == 499) {
            nb_attr b;
            CHECK_RC(nb_getattr(s.vol, a.ref, &b), 0);
            CHECK_EQ(b.size, msize);
        }
    }
    CHECK(!bad);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    nb_attr b;
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "fuzz", &b, NULL), 0);
    CHECK_EQ(b.size, msize);
    uint8_t *all; size_t n;
    CHECK_RC(read_all(s.vol, b.ref, &all, &n), 0);
    CHECK(n == msize && memcmp(all, model, n) == 0);
    free(all);
    CHECK_RC(sess_unmount(&s), 0);
    free(model); free(got);
}

/* Sparse writes, truncate grow/shrink must never expose stale data. */
static void t_sparse_truncate(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "b-sparse", S);
    CHECK_RC(make_image(p, S, 1 * GiB, "SPARSE"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_attr a;
    size_t done;

    /* shrink then grow: bytes between the old and new end must read as zero */
    CHECK_RC(mk_file(v, root, "t", &a), 0);
    uint8_t *r = malloc(1 * MiB), *z = calloc(1, 1 * MiB), *g = malloc(1 * MiB);
    fill_rand(r, 1 * MiB, 5);
    CHECK_RC(nb_write(v, a.ref, 0, r, 1 * MiB, &done), 0); CHECK_EQ(done, 1 * MiB);
    CHECK_RC(nb_truncate(v, a.ref, 100), 0);
    CHECK_RC(nb_getattr(v, a.ref, &a), 0); CHECK_EQ(a.size, 100);
    CHECK_RC(nb_truncate(v, a.ref, 1 * MiB), 0);
    CHECK_RC(nb_read(v, a.ref, 0, g, 1 * MiB, &done), 0);
    CHECK_EQ(done, 1 * MiB);
    CHECK(memcmp(g, r, 100) == 0);
    CHECK(memcmp(g + 100, z, 1 * MiB - 100) == 0);
    CHECK_RC(nb_truncate(v, a.ref, 0), 0);
    CHECK_RC(nb_read(v, a.ref, 0, g, 10, &done), 0); CHECK_EQ(done, 0);
    CHECK_RC(nb_truncate(v, a.ref, 7), 0);         /* grow from empty */
    CHECK_RC(nb_read(v, a.ref, 0, g, 100, &done), 0); CHECK_EQ(done, 7);
    CHECK(memcmp(g, z, 7) == 0);

    /* write far past EOF: the gap reads as zero */
    nb_attr f;
    CHECK_RC(mk_file(v, root, "far", &f), 0);
    uint64_t far = 300 * MiB + 17;
    CHECK_RC(nb_write(v, f.ref, 5, "hello", 5, &done), 0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK_RC(nb_write(v, f.ref, far, r, 5000, &done), 0);
    CHECK_EQ(done, 5000);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("      (far write at %llu MiB took %.2fs, device wrote %llu MiB)\n",
           (unsigned long long)(far >> 20),
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9,
           (unsigned long long)(s.im.wbytes >> 20));
    CHECK_RC(nb_getattr(v, f.ref, &f), 0);
    CHECK_EQ(f.size, far + 5000);
    CHECK_RC(nb_read(v, f.ref, 0, g, 20, &done), 0);
    CHECK_EQ(done, 20);
    CHECK(memcmp(g, z, 5) == 0 && memcmp(g + 5, "hello", 5) == 0 && memcmp(g + 10, z, 10) == 0);
    uint64_t probes[] = { 10, 4096, 1 * MiB, 100 * MiB + 3, far - 1 * MiB, far - 4096, far - 1 };
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        CHECK_RC(nb_read(v, f.ref, probes[i], g, 1, &done), 0);
        CHECK(done == 1 && g[0] == 0);
    }
    CHECK_RC(nb_read(v, f.ref, far, g, 5000, &done), 0);
    CHECK(done == 5000 && memcmp(g, r, 5000) == 0);
    /* grow by truncate far, then shrink back and grow: still zeros */
    CHECK_RC(nb_truncate(v, f.ref, 600 * MiB), 0);
    CHECK_RC(nb_read(v, f.ref, 500 * MiB, g, 4096, &done), 0);
    CHECK(done == 4096 && memcmp(g, z, 4096) == 0);
    CHECK_RC(nb_truncate(v, f.ref, far + 2000), 0);
    CHECK_RC(nb_truncate(v, f.ref, far + 5000), 0);
    CHECK_RC(nb_read(v, f.ref, far, g, 5000, &done), 0);
    CHECK(done == 5000 && memcmp(g, r, 2000) == 0 && memcmp(g + 2000, z, 3000) == 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    free(r); free(z); free(g);
}

/* ======================================================================= */
/* c. file larger than 4 GiB                                                 */
/* ======================================================================= */

static void t_large(uint32_t S)
{
    if (getenv("NB_SKIP_LARGE") && !strcmp(getenv("NB_SKIP_LARGE"), "1")) {
        printf("      (skipped: NB_SKIP_LARGE=1)\n");
        g_skip = 1;
        return;
    }
    char p[600];
    path_in(p, sizeof p, "c-large", S);
    CHECK_RC(make_image(p, S, 6 * GiB, "BIG"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_attr a;
    CHECK_RC(mk_file(v, nb_root(s.vol), "big", &a), 0);
    enum { BLK = 1 << 20 };
    uint8_t *b[4];
    sha h[4];
    for (int i = 0; i < 4; i++) { b[i] = malloc(BLK); fill_rand(b[i], BLK, 40 + i); h[i] = sha_of(b[i], BLK); }
    uint64_t offs[4] = { 0, 4 * GiB - BLK / 2, 4 * GiB + 2 * MiB + 123456, 5 * GiB + 300 * MiB };
    size_t done;
    for (int i = 0; i < 4; i++) {
        CHECK_RC(nb_write(v, a.ref, offs[i], b[i], BLK, &done), 0);
        CHECK_EQ(done, BLK);
    }
    CHECK_RC(nb_getattr(v, a.ref, &a), 0);
    CHECK_EQ(a.size, offs[3] + BLK);
    CHECK(a.size > 4 * GiB);
    uint8_t *g = malloc(BLK);
    for (int i = 0; i < 4; i++) {
        CHECK_RC(nb_read(v, a.ref, offs[i], g, BLK, &done), 0);
        CHECK(done == BLK && sha_eq(sha_of(g, BLK), h[i]));
    }
    static const uint8_t zero4k[4096];
    CHECK_RC(nb_read(v, a.ref, 2 * GiB, g, 4096, &done), 0);   /* a gap reads as zeros */
    CHECK(done == 4096 && memcmp(g, zero4k, 4096) == 0);
    CHECK_RC(nb_read(v, a.ref, 5 * GiB, g, 4096, &done), 0);   /* a second gap, above 4 GiB */
    CHECK(done == 4096 && memcmp(g, zero4k, 4096) == 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    printf("      (large file: device wrote %llu MiB)\n", (unsigned long long)(s.im.wbytes >> 20));
    CHECK(fsck_ok(p));

    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume_info before = s.info;
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "big", &a, NULL), 0);
    CHECK_EQ(a.size, offs[3] + BLK);
    for (int i = 0; i < 4; i++) {
        CHECK_RC(nb_read(s.vol, a.ref, offs[i], g, BLK, &done), 0);
        CHECK(done == BLK && sha_eq(sha_of(g, BLK), h[i]));
    }
    CHECK_RC(nb_truncate(s.vol, a.ref, 4 * GiB + 1), 0);        /* shrink across 4 GiB */
    CHECK_RC(nb_getattr(s.vol, a.ref, &a), 0);
    CHECK_EQ(a.size, 4 * GiB + 1);
    CHECK_RC(nb_read(s.vol, a.ref, 4 * GiB - BLK / 2, g, BLK, &done), 0);
    CHECK_EQ(done, BLK / 2 + 1);
    CHECK(memcmp(g, b[1], BLK / 2) == 0);
    CHECK_RC(nb_remove(s.vol, nb_root(s.vol), "big", a.ref), 0);
    nb_volume_info after;
    CHECK_RC(nb_volume_get_info(s.vol, &after), 0);
    CHECK(after.free_bytes + 8 * MiB >= before.free_bytes);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
    for (int i = 0; i < 4; i++) free(b[i]);
    free(g);
    unlink(p);
}

#include "scenarios2.inc"
#include "scenarios5.inc"
#include "scenarios6.inc"
#include "scenarios7.inc"

/* ======================================================================= */

struct scenario { const char *name; void (*fn)(uint32_t); };
static const struct scenario scenarios[] = {
    { "a  probe/mount/unmount, non-NTFS rejected", t_probe_mount },
    { "b1 create/write/read sha256 at 0..64MiB", t_data },
    { "b2 random overwrite/read/truncate fuzz", t_fuzz },
    { "b3 sparse write past EOF, truncate grow/shrink", t_sparse_truncate },
    { "c  file > 4 GiB across the 4 GiB boundary", t_large },
    { "d1 unicode, long, forbidden, invalid names", t_names },
    { "d2 case-insensitive lookup/collision/case-only rename", t_case },
    { "e  directory with 20000 entries", t_bigdir },
    { "f  rename", t_rename },
    { "g  remove / stale references", t_remove },
    { "h  disk full", t_diskfull },
    { "i  unsafe states mount read-only, zero writes", t_unsafe },
    { "j  failure injection", t_failure },
    { "k  metadata files hidden", t_hidden },
    { "l  50 remount cycles", t_cycles },
    { "m  flags, times, compressed/encrypted/reparse", t_misc },
    { "n  case-variant names (a and A side by side)", t_casevariants },
    { "o  hard links, same-file rename, src_ref check", t_hardlinks },
    { "p  in-use marker (dirty flag while mounted rw)", t_inuse },
    { "q  hibernation check failure", t_hibcheck },
    { "r  rename failure injection", t_rename_fail },
    { "s1 cache/handle coherence: random interleaving vs model", t_cachemodel },
    { "s2 failure injection with caches: deferred close error", t_cachefail },
    { "t  crafted index loop terminates with EIO", t_indexloop },
    { "u  read error while seeding allocator: read-only fallback", t_seedfail },
    { "v  nb_flush_metadata", t_flushmeta },
    { "w  nb_quiesce: safe to unplug when idle", t_quiesce },
};

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_root = argc > 1 ? argv[1] : ".";
    snprintf(g_imgdir, sizeof g_imgdir, "%s/build/test-images", g_root);
    run_cmd("mkdir -p '%s'", g_imgdir);
    const char *only = getenv("NB_ONLY");
    int nscen = (int)(sizeof scenarios / sizeof scenarios[0]);
    int failed_scen = 0, run_scen = 0, skipped_scen = 0;
    static const uint32_t sizes[] = { 512, 4096 };
    for (int i = 0; i < nscen; i++) {
        if (only && !strstr(scenarios[i].name, only)) continue;
        for (int k = 0; k < 2; k++) {
            int f0 = g_fails, c0 = g_checks;
            g_skip = 0;
            struct timeval t0, t1;
            gettimeofday(&t0, NULL);
            printf("[ RUN  ] %s (sector %u)\n", scenarios[i].name, sizes[k]);
            fflush(stdout);
            scenarios[i].fn(sizes[k]);
            gettimeofday(&t1, NULL);
            if (g_skip && g_checks == c0 && g_fails == f0) {
                skipped_scen++;
                printf("[ SKIP ] %s (sector %u)\n", scenarios[i].name, sizes[k]);
                continue;
            }
            run_scen++;
            /* a scenario that ran must have checked something */
            bool ok = g_fails == f0 && g_checks > c0;
            if (!ok) failed_scen++;
            printf("[ %s ] %s (sector %u): %d checks, %d failures, %.1fs\n", ok ? "PASS" : "FAIL",
                   scenarios[i].name, sizes[k], g_checks - c0, g_fails - f0,
                   (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_usec - t0.tv_usec) / 1e6);
            fflush(stdout);
        }
    }
    printf("\nSUMMARY: %d scenario runs, %d failed, %d skipped; %d checks, %d failures\n",
           run_scen, failed_scen, skipped_scen, g_checks, g_fails);
    return g_fails || !run_scen ? 1 : 0;
}
