/*
 * Test harness for the NTFS bridge: a file-backed nb_device that ASSERTS every
 * callback is sector-aligned and in range, counts I/O and can inject failures.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HARNESS_H
#define HARNESS_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>

#include "ntfsbridge.h"

extern int g_checks, g_fails;
extern const char *g_root;      /* project root */
extern char g_imgdir[512];

#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; \
    printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_RC(call, want) do { int _r = (call); g_checks++; \
    if (_r != (want)) { g_fails++; printf("    FAIL %s:%d: %s -> %d (%s), want %d (%s)\n", \
    __FILE__, __LINE__, #call, _r, strerror(_r), (int)(want), strerror((int)(want))); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_fails++; printf("    FAIL %s:%d: %s == %s (%lld vs %lld)\n", \
    __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

typedef struct img {
    int fd;
    uint32_t S;
    uint64_t size;
    bool writable;
    /* counters */
    long reads, writes, syncs;
    uint64_t wbytes;
    int violations;             /* alignment / range / forbidden-write violations */
    /* failure injection */
    long fail_nth_write;        /* fail the Nth write from now (1-based); 0 = off */
    long writes_since_arm;
    long dead_after_writes;     /* after this many more successful writes the device "unplugs"; 0 = off */
    bool dead;                  /* every callback fails with EIO */
    bool fail_sync;
    long fail_read_nth;         /* fail exactly the Nth read since open (1-based); 0 = off */
    long first_write_read;      /* value of `reads` when the first pwrite arrived; 0 = none yet */
    long last_big_read;         /* index of the most recent read > 16 KiB before the first write */
    bool torn;                  /* a failing write first lets half of its sectors through */
    /* latency model (bench-engine): accumulates simulated time, never sleeps.
     * Each pread/pwrite costs seek_s unless it starts exactly where the previous
     * I/O ended, plus bytes / xfer_bps; a sync costs sync_s. Off when seek_s == 0
     * and xfer_bps == 0 (all existing tests). */
    double seek_s, sync_s, xfer_bps, sim_s;
    uint64_t rbytes, last_end;
    long seeks;
    FILE *trace;                /* optional: one line per device call */
    /* event log of write/sync attempts (kind 'W'/'S', offset) for ordering asserts, an
     * optional hook called BEFORE each attempt is performed (snapshots), and sync injection */
    struct { char k; uint64_t off; } ev[512];
    int nev;
    long evn;                   /* attempts since open (writes + syncs) */
    void (*hook)(void *ctx, long evn, char kind);
    void *hook_ctx;
    long fail_nth_sync;         /* fail the Nth sync since syncs_since_arm was zeroed; 0 = off */
    long syncs_since_arm;
} img;

static inline void img_event(img *m, char kind, uint64_t off)
{
    m->evn++;
    if (m->nev < (int)(sizeof m->ev / sizeof m->ev[0])) { m->ev[m->nev].k = kind; m->ev[m->nev].off = off; m->nev++; }
    if (m->hook) m->hook(m->hook_ctx, m->evn, kind);
}

static inline void img_model(img *m, uint64_t off, size_t len)
{
    if (m->seek_s == 0 && m->xfer_bps == 0)
        return;
    if (off != m->last_end) { m->sim_s += m->seek_s; m->seeks++; }
    if (m->xfer_bps > 0) m->sim_s += (double)len / m->xfer_bps;
    m->last_end = off + len;
}

static inline int h_pread(void *ctx, void *buf, uint64_t off, size_t len)
{
    img *m = ctx;
    m->reads++;
    if (len == 0 || off % m->S || len % m->S || off > m->size || len > m->size - off) {
        m->violations++;
        printf("    VIOLATION: pread off=%llu len=%zu S=%u size=%llu\n",
               (unsigned long long)off, len, m->S, (unsigned long long)m->size);
        return EIO;
    }
    if (m->fail_read_nth && m->reads == m->fail_read_nth)
        return EIO;
    if (!m->first_write_read && len > 16384)
        m->last_big_read = m->reads;
    if (m->dead)
        return EIO;
    m->rbytes += len;
    img_model(m, off, len);
    if (m->trace) fprintf(m->trace, "R %llu %zu\n", (unsigned long long)off, len);
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(m->fd, (char *)buf + done, len - done, (off_t)(off + done));
        if (r < 0) return errno;
        if (r == 0) { memset((char *)buf + done, 0, len - done); break; }   /* sparse tail */
        done += (size_t)r;
    }
    return 0;
}

static inline int h_pwrite(void *ctx, const void *buf, uint64_t off, size_t len)
{
    img *m = ctx;
    if (!m->writable) {
        m->violations++;
        printf("    VIOLATION: pwrite on a non-writable device\n");
        return EROFS;
    }
    if (len == 0 || off % m->S || len % m->S || off > m->size || len > m->size - off) {
        m->violations++;
        printf("    VIOLATION: pwrite off=%llu len=%zu S=%u size=%llu\n",
               (unsigned long long)off, len, m->S, (unsigned long long)m->size);
        return EIO;
    }
    if (!m->first_write_read)
        m->first_write_read = m->reads ? m->reads : 1;
    if (m->dead)
        return EIO;
    img_event(m, 'W', off);
    m->writes_since_arm++;
    img_model(m, off, len);
    if (m->trace) fprintf(m->trace, "W %llu %zu\n", (unsigned long long)off, len);
    if (m->fail_nth_write && m->writes_since_arm == m->fail_nth_write) {
        /* optionally a torn write: half of the sectors reach the medium, then failure */
        size_t half = (len / m->S / 2) * m->S;
        if (m->torn && half) (void)pwrite(m->fd, buf, half, (off_t)off);
        return EIO;
    }
    size_t done = 0;
    while (done < len) {
        ssize_t r = pwrite(m->fd, (const char *)buf + done, len - done, (off_t)(off + done));
        if (r <= 0) return errno ? errno : EIO;
        done += (size_t)r;
    }
    m->writes++;
    m->wbytes += len;
    if (m->dead_after_writes && m->writes_since_arm >= m->dead_after_writes)
        m->dead = true;
    return 0;
}

static inline int h_sync(void *ctx)
{
    img *m = ctx;
    m->syncs++;
    m->sim_s += m->sync_s;
    if (m->trace) fprintf(m->trace, "S\n");
    img_event(m, 'S', 0);
    m->syncs_since_arm++;
    if (m->dead || m->fail_sync)
        return EIO;
    if (m->fail_nth_sync && m->syncs_since_arm == m->fail_nth_sync)
        return EIO;
    return fsync(m->fd) ? errno : 0;
}

static inline nb_device img_dev(img *m)
{
    nb_device d = { m, h_pread, h_pwrite, h_sync, m->size, m->S, m->writable };
    return d;
}

/* Open an image file as a device. */
static inline int img_open(img *m, const char *path, uint32_t S, bool writable)
{
    memset(m, 0, sizeof *m);
    m->fd = open(path, writable ? O_RDWR : O_RDONLY);
    if (m->fd < 0) return errno;
    struct stat st;
    if (fstat(m->fd, &st)) return errno;
    m->size = (uint64_t)st.st_size;
    m->S = S;
    m->writable = writable;
    return 0;
}

static inline void img_close(img *m)
{
    if (m->fd >= 0) close(m->fd);
    m->fd = -1;
}

/* A mounted volume plus its device. */
typedef struct sess {
    img im;
    nb_volume *vol;
    nb_volume_info info;
    char path[600];
} sess;

static inline int sess_mount(sess *s, const char *path, uint32_t S, bool dev_writable, bool want_rw)
{
    memset(s, 0, sizeof *s);
    snprintf(s->path, sizeof s->path, "%s", path);
    int e = img_open(&s->im, path, S, dev_writable);
    if (e) return e;
    nb_device d = img_dev(&s->im);
    e = nb_mount(&d, want_rw, &s->vol, &s->info);
    if (e) { img_close(&s->im); s->vol = NULL; }
    return e;
}

static inline int sess_unmount(sess *s)
{
    int e = s->vol ? nb_unmount(s->vol) : 0;
    s->vol = NULL;
    img_close(&s->im);
    return e;
}

/* ---- helpers ---------------------------------------------------------- */

static inline uint64_t rng_next(uint64_t *st)
{
    uint64_t x = *st ? *st : 0x9E3779B97F4A7C15ULL;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *st = x;
    return x;
}

static inline void fill_rand(void *buf, size_t n, uint64_t seed)
{
    uint64_t st = seed * 0x2545F4914F6CDD1DULL + 1;
    uint8_t *p = buf;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t r = rng_next(&st); memcpy(p + i, &r, 8); }
    if (i < n) { uint64_t r = rng_next(&st); memcpy(p + i, &r, n - i); }
}

typedef struct { uint8_t d[CC_SHA256_DIGEST_LENGTH]; } sha;
static inline sha sha_of(const void *buf, size_t n)
{
    sha h;
    CC_SHA256(buf, (CC_LONG)n, h.d);
    return h;
}
static inline bool sha_eq(sha a, sha b) { return memcmp(a.d, b.d, sizeof a.d) == 0; }

/* Run a shell command, return its exit status (-1 on failure to run). */
static inline int run_cmd(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static inline int run_cmd(const char *fmt, ...)
{
    char cmd[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    int r = system(cmd);
    return r == -1 ? -1 : (WIFEXITED(r) ? WEXITSTATUS(r) : 128);
}

/* Create a sparse image and format it with mkntfs. */
static inline int make_image(const char *path, uint32_t S, uint64_t bytes, const char *label)
{
    unlink(path);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) return errno;
    if (ftruncate(fd, (off_t)bytes)) { close(fd); return errno; }
    close(fd);
    return run_cmd("'%s/build/engine/bin/mkntfs' -F -Q -s %u -L '%s' '%s' >'%s/mkntfs.log' 2>&1",
                   g_root, S, label ? label : "TESTVOL", path, g_imgdir);
}

static inline int copy_image(const char *src, const char *dst)
{
    unlink(dst);
    return run_cmd("cp -c '%s' '%s' 2>/dev/null || cp '%s' '%s'", src, dst, src, dst);
}

/* Consistency checks with the vendored tools. ntfsfix -n never writes;
 * ntfsresize -i -f is the strict one (walks the MFT, checks the cluster
 * bitmap against the runlists of every file). Returns true when both pass. */
static inline bool fsck_ok(const char *path)
{
    int a = run_cmd("'%s/build/engine/bin/ntfsfix' -n '%s' >'%s/fsck-fix.log' 2>&1", g_root, path, g_imgdir);
    int b = run_cmd("'%s/build/engine/bin/ntfsresize' -i -f '%s' >'%s/fsck-resize.log' 2>&1", g_root, path, g_imgdir);
    if (a != 0 || b != 0) {
        printf("    fsck failed: ntfsfix -n rc=%d, ntfsresize -i rc=%d for %s\n", a, b, path);
        run_cmd("tail -5 '%s/fsck-fix.log' '%s/fsck-resize.log'", g_imgdir, g_imgdir);
    }
    return a == 0 && b == 0;
}

/* Same checks, reporting both exit codes without printing (used where an
 * inconsistency after an injected failure is legitimate and only reported). */
static inline void fsck_codes(const char *path, int *fix, int *resize)
{
    *fix = run_cmd("'%s/build/engine/bin/ntfsfix' -n '%s' >/dev/null 2>&1", g_root, path);
    *resize = run_cmd("'%s/build/engine/bin/ntfsresize' -i -f '%s' >/dev/null 2>&1", g_root, path);
}

/* Path helper in the image directory. */
static inline void ipath(char *out, size_t n, const char *name, uint32_t S)
{
    snprintf(out, n, "%s/%s-%u.img", g_imgdir, name, S);
}

/* Convenience wrappers around the bridge. */
static inline int mk_file(nb_volume *v, nb_ref dir, const char *name, nb_attr *a)
{
    return nb_create(v, dir, name, false, a);
}
static inline int mk_dir(nb_volume *v, nb_ref dir, const char *name, nb_attr *a)
{
    return nb_create(v, dir, name, true, a);
}

/* nb_rename with the source ref looked up first (0 if the lookup fails, so
 * the bridge reports its own error for a missing source). */
static inline int rn(nb_volume *v, nb_ref sd, const char *sn, nb_ref dd, const char *dn, bool replace)
{
    nb_attr a;
    nb_ref r = 0;
    if (nb_lookup(v, sd, sn, &a, NULL) == 0)
        r = a.ref;
    return nb_rename(v, sd, sn, r, dd, dn, replace);
}

/* Read the whole file into a malloc'd buffer. */
static inline int read_all(nb_volume *v, nb_ref ref, uint8_t **buf, size_t *len)
{
    nb_attr a;
    int e = nb_getattr(v, ref, &a);
    if (e) return e;
    *buf = malloc(a.size ? a.size : 1);
    if (!*buf) return ENOMEM;
    size_t done = 0, total = 0;
    while (total < a.size) {
        e = nb_read(v, ref, total, *buf + total, a.size - total, &done);
        if (e || done == 0) { if (!e) e = EIO; free(*buf); *buf = NULL; return e; }
        total += done;
    }
    *len = total;
    return 0;
}

struct dirlist {
    char (*names)[800];
    nb_ref *refs;
    nb_type *types;
    size_t n, cap;
};
static inline int collect_cb(void *ctx, const char *name, nb_ref ref, nb_type type)
{
    struct dirlist *d = ctx;
    if (d->n == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 64;
        d->names = realloc(d->names, d->cap * 800);
        d->refs = realloc(d->refs, d->cap * sizeof(nb_ref));
        d->types = realloc(d->types, d->cap * sizeof(nb_type));
    }
    if (strlen(name) > 799) return EOVERFLOW;
    snprintf(d->names[d->n], 800, "%.799s", name);
    d->refs[d->n] = ref;
    d->types[d->n] = type;
    d->n++;
    return 0;
}

#endif
