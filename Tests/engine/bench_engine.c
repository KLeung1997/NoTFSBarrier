/*
 * Device round-trip benchmark for the NTFS bridge. Usage:
 *   bench_engine <project-root> [workload-substring]
 * Uses the file-backed harness device with its LATENCY MODEL (simulated time,
 * nothing sleeps): seek 8 ms unless the I/O starts where the previous one ended,
 * 150 MB/s transfer, 20 ms per sync. Environment: NB_BENCH_SECTOR (default 512),
 * NB_BENCH_SEEK_MS, NB_BENCH_BIG_GIB (size of the large sparse volume, default 256),
 * NB_BENCH_TRACE=<file> (device call trace of the small-file workloads).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "harness.h"
#include <inttypes.h>
#include "prefill.h"
#include "ntfs-3g/logging.h"

int g_checks, g_fails;
const char *g_root;
char g_imgdir[512];

#define MiB (1ull << 20)
#define GiB (1ull << 30)

static uint32_t g_S = 512;
static double g_seek_ms = 8.0;

static void model_on(img *m)
{
    m->seek_s = g_seek_ms / 1000.0;
    m->sync_s = 0.020;
    m->xfer_bps = 150e6;
}

struct snap { long r, w, s, seeks; uint64_t rb, wb; double t; };
static struct snap snap_of(const img *m)
{
    struct snap p = { m->reads, m->writes, m->syncs, m->seeks, m->rbytes, m->wbytes, m->sim_s };
    return p;
}

static void report(const char *name, const img *m, struct snap a)
{
    printf("| %-52s | %7ld | %7ld | %5ld | %7ld | %9.2f | %9.2f | %10.2f |\n", name,
           m->reads - a.r, m->writes - a.w, m->syncs - a.s, m->seeks - a.seeks,
           (double)(m->rbytes - a.rb) / MiB, (double)(m->wbytes - a.wb) / MiB, m->sim_s - a.t);
    fflush(stdout);
}

static const char *g_only;
static bool want(const char *name)
{
    if (!g_only) return true;
    size_t a = strlen(g_only), b = strlen(name), n = a < b ? a : b;
    return strncmp(g_only, name, n) == 0;       /* workload keys: "a1", "d", "g" ... */
}

/* ---- images ----------------------------------------------------------------- */

static char g_base[600], g_work[600];

static void make_base(uint64_t size)
{
    snprintf(g_base, sizeof g_base, "%s/build/bench/base-%u-%llu.img", g_root, g_S,
             (unsigned long long)(size >> 20));
    snprintf(g_work, sizeof g_work, "%s/build/bench/work-%u.img", g_root, g_S);
    struct stat st;
    if (stat(g_base, &st) == 0 && (uint64_t)st.st_size == size) return;
    if (make_image(g_base, g_S, size, "BENCH")) { printf("mkntfs failed\n"); exit(2); }
}

static void fresh(void) { if (copy_image(g_base, g_work)) { printf("copy failed\n"); exit(2); } }

static sess S_;
/* sess_mount with the latency model on from the first device call (mount cost counts) */
static int mount_model(void)
{
    memset(&S_, 0, sizeof S_);
    snprintf(S_.path, sizeof S_.path, "%s", g_work);
    int e = img_open(&S_.im, g_work, g_S, true);
    if (e) return e;
    model_on(&S_.im);
    if (getenv("NB_BENCH_TRACE_ALL")) S_.im.trace = fopen(getenv("NB_BENCH_TRACE_ALL"), "a");
    nb_device d = img_dev(&S_.im);
    e = nb_mount(&d, true, &S_.vol, &S_.info);
    if (e) img_close(&S_.im);
    return e;
}
static void mount_rw(void)
{
    int e = mount_model();
    if (e || S_.info.ro_reason != NB_RO_NONE) { printf("mount failed %d ro=%d\n", e, S_.info.ro_reason); exit(2); }
}
static void unmount_(void)
{
    int e = sess_unmount(&S_);
    if (e) { printf("unmount failed %d\n", e); exit(2); }
}
#define MUST(x) do { int _e = (x); if (_e) { printf("FATAL %s:%d %s -> %d (%s)\n", __FILE__, __LINE__, #x, _e, strerror(_e)); exit(2); } } while (0)

/* write `total` bytes in `chunk` calls (setup: not measured by the caller) */
static void write_seq(nb_ref f, uint64_t from, uint64_t total, size_t chunk, const uint8_t *buf)
{
    for (uint64_t o = 0; o < total;) {
        size_t n = (size_t)(total - o < chunk ? total - o : chunk), d = 0;
        MUST(nb_write(S_.vol, f, from + o, buf, n, &d));
        if (d != n) { printf("short write\n"); exit(2); }
        o += n;
    }
}
static void read_seq(nb_ref f, uint64_t total, size_t chunk, uint8_t *buf)
{
    for (uint64_t o = 0; o < total;) {
        size_t n = (size_t)(total - o < chunk ? total - o : chunk), d = 0;
        MUST(nb_read(S_.vol, f, o, buf, n, &d));
        if (d != n) { printf("short read\n"); exit(2); }
        o += n;
    }
}

static nb_ref mkf(nb_ref dir, const char *name)
{
    nb_attr a;
    MUST(mk_file(S_.vol, dir, name, &a));
    return a.ref;
}

#define FILE_MIB 512

static void wl_big(void)
{
    uint8_t *buf = malloc(MiB);
    fill_rand(buf, MiB, 5);
    static const struct { const char *w, *r; size_t chunk; } cfg[] = {
        { "a1 sequential write 512 MiB, 1 MiB calls", "b1 sequential read 512 MiB, 1 MiB calls", MiB },
        { "a2 sequential write 512 MiB, 64 KiB calls", "b2 sequential read 512 MiB, 64 KiB calls", 64 << 10 },
    };
    for (int k = 0; k < 2; k++) {
        if (!want(cfg[k].w) && !want(cfg[k].r)) continue;
        fresh();
        mount_rw();
        nb_ref f = mkf(nb_root(S_.vol), "big");
        struct snap a = snap_of(&S_.im);
        write_seq(f, 0, (uint64_t)FILE_MIB * MiB, cfg[k].chunk, buf);
        MUST(nb_sync(S_.vol));      /* so the file is fully on the device at the end of the measurement */
        report(cfg[k].w, &S_.im, a);
        unmount_();
        mount_rw();
        nb_attr at;
        MUST(nb_lookup(S_.vol, nb_root(S_.vol), "big", &at, NULL));
        a = snap_of(&S_.im);
        read_seq(at.ref, (uint64_t)FILE_MIB * MiB, cfg[k].chunk, buf);
        report(cfg[k].r, &S_.im, a);
        if (k == 0 && want("f ")) {
            /* f: overwrite the middle 64 MiB in place, 64 KiB calls (same file, cold session) */
            unmount_();
            mount_rw();
            MUST(nb_lookup(S_.vol, nb_root(S_.vol), "big", &at, NULL));
            a = snap_of(&S_.im);
            write_seq(at.ref, 224 * MiB, 64 * MiB, 64 << 10, buf);
            MUST(nb_sync(S_.vol));
            report("f overwrite middle 64 MiB of 512 MiB, 64 KiB calls", &S_.im, a);
        }
        unmount_();
    }
    free(buf);
}

static void wl_files(void)
{
    if (!want("c ")) return;
    fresh();
    mount_rw();
    uint8_t buf[4096];
    fill_rand(buf, sizeof buf, 9);
    struct snap a = snap_of(&S_.im);
    for (int i = 0; i < 2000; i++) {
        char nm[64];
        snprintf(nm, sizeof nm, "file-%05d.dat", i);
        nb_ref f = mkf(nb_root(S_.vol), nm);
        size_t d;
        MUST(nb_write(S_.vol, f, 0, buf, sizeof buf, &d));
    }
    MUST(nb_sync(S_.vol));
    report("c create 2000 files of 4 KiB (create+write each)", &S_.im, a);
    unmount_();
}

struct cnt { size_t n; nb_ref *refs; };
static int cnt_cb(void *c, const char *name, nb_ref ref, nb_type t)
{
    struct cnt *k = c;
    k->refs[k->n++] = ref;
    (void)name; (void)t;
    return 0;
}

static void wl_dir(void)
{
    if (!want("d") && !want("e ")) return;
    fresh();
    mount_rw();
    enum { N = 5000 };
    nb_ref dir;
    {
        nb_attr a;
        MUST(mk_dir(S_.vol, nb_root(S_.vol), "many", &a));
        dir = a.ref;
    }
    for (int i = 0; i < N; i++) {
        char nm[64];
        snprintf(nm, sizeof nm, "entry-with-a-longer-name-%05d.txt", i);
        mkf(dir, nm);
    }
    unmount_();
    nb_ref *refs = malloc(N * sizeof(nb_ref));
    mount_rw();                      /* cold */
    struct cnt k = { 0, refs };
    struct snap a = snap_of(&S_.im);
    MUST(nb_readdir(S_.vol, dir, cnt_cb, &k));
    report("d1 nb_readdir of 5000 entries", &S_.im, a);
    a = snap_of(&S_.im);
    for (size_t i = 0; i < k.n; i++) { nb_attr at; MUST(nb_getattr(S_.vol, refs[i], &at)); }
    report("d2 nb_getattr of each of the 5000 entries", &S_.im, a);
    unmount_();
    mount_rw();                      /* cold again */
    a = snap_of(&S_.im);
    for (int i = 0; i < N; i++) {
        char nm[64];
        nb_attr at;
        snprintf(nm, sizeof nm, "entry-with-a-longer-name-%05d.txt", i);
        MUST(nb_lookup(S_.vol, dir, nm, &at, NULL));
    }
    report("d3 nb_lookup of each of the 5000 names", &S_.im, a);
    unmount_();
    mount_rw();
    k.n = 0;
    MUST(nb_readdir(S_.vol, dir, cnt_cb, &k));
    a = snap_of(&S_.im);
    for (int rep = 0; rep < 20; rep++)
        for (int i = 0; i < 50; i++) { nb_attr at; MUST(nb_getattr(S_.vol, refs[i * 97 % N], &at)); }
    report("e  nb_getattr of the same 50 items x 20", &S_.im, a);
    unmount_();
    free(refs);
}

/* ---- large, partly full volume ------------------------------------------------ */

static void sf_mark(const char *label) { if (S_.im.trace) fprintf(S_.im.trace, "# %s\n", label); }

/* The sequence a WebDAV copy of one small file produces, twice (name and "._name"). */
static void webdav_copy(nb_ref dir, const char *name, size_t size, const uint8_t *buf)
{
    nb_attr a;
    int e;
    sf_mark("lookup x3 (ENOENT)");
    for (int i = 0; i < 3; i++) { e = nb_lookup(S_.vol, dir, name, &a, NULL); if (e != ENOENT) { printf("unexpected %d\n", e); exit(2); } }
    sf_mark("create");
    MUST(mk_file(S_.vol, dir, name, &a));
    nb_ref f = a.ref;
    sf_mark("write");
    size_t d;
    MUST(nb_write(S_.vol, f, 0, buf, size, &d));
    sf_mark("getattr x3");
    for (int i = 0; i < 3; i++) MUST(nb_getattr(S_.vol, f, &a));
    if (getenv("NB_BENCH_VERBOSE")) printf("   %s: size %llu alloc %llu\n", name, (unsigned long long)a.size, (unsigned long long)a.alloc_size);
    sf_mark("set_times");
    struct timespec ts = { 1700000000, 0 };
    MUST(nb_set_times(S_.vol, f, &ts, &ts, &ts));
    sf_mark("lookup x2, getattr");
    for (int i = 0; i < 2; i++) MUST(nb_lookup(S_.vol, dir, name, &a, NULL));
    MUST(nb_getattr(S_.vol, f, &a));
}

static void wl_small(const char *tag, uint64_t size, double fill_from, double fill_to, bool holes)
{
    if (!want("g")) return;
    make_base(size);
    fresh();
    if (fill_to > 0) prefill_bitmap(g_work, fill_from, fill_to, holes);
    struct snap a = { 0 };
    mount_rw();
    nb_volume_info vi;
    nb_volume_get_info(S_.vol, &vi);
    char m[200];
    snprintf(m, sizeof m, "g0 %s: mount only (%.0f GiB volume, %.0f%% free)", tag,
             (double)vi.total_bytes / GiB, 100.0 * (double)vi.free_bytes / (double)vi.total_bytes);
    report(m, &S_.im, a);
    /* 3 KiB goes non-resident only with 1 KiB MFT records (512 B sectors); 4 KiB records need more */
    size_t fsz = g_S >= 4096 ? 8192 : 3072;
    uint8_t buf[8192];
    fill_rand(buf, sizeof buf, 3);
    nb_ref dir = nb_root(S_.vol);
    const char *tr = getenv("NB_BENCH_TRACE");
    if (tr) S_.im.trace = fopen(tr, "a");
    a = snap_of(&S_.im);
    webdav_copy(dir, "photo-0001.jpg", fsz, buf);
    struct snap a2 = snap_of(&S_.im);
    webdav_copy(dir, "._photo-0001.jpg", fsz, buf);
    char m1[200], m2[200];
    snprintf(m1, sizeof m1, "g1 %s: copy 1st file (lookups,create,write 3 KiB,...)", tag);
    snprintf(m2, sizeof m2, "g2 %s: copy 2nd file (._ name)", tag);
    /* totals */
    struct snap end = snap_of(&S_.im);
    printf("| %-52s | %7ld | %7ld | %5ld | %7ld | %9.2f | %9.2f | %10.2f |\n", m1,
           a2.r - a.r, a2.w - a.w, a2.s - a.s, a2.seeks - a.seeks,
           (double)(a2.rb - a.rb) / MiB, (double)(a2.wb - a.wb) / MiB, a2.t - a.t);
    printf("| %-52s | %7ld | %7ld | %5ld | %7ld | %9.2f | %9.2f | %10.2f |\n", m2,
           end.r - a2.r, end.w - a2.w, end.s - a2.s, end.seeks - a2.seeks,
           (double)(end.rb - a2.rb) / MiB, (double)(end.wb - a2.wb) / MiB, end.t - a2.t);
    struct snap b = snap_of(&S_.im);
    int e = nb_unmount(S_.vol);
    S_.vol = NULL;
    snprintf(m, sizeof m, "g3 %s: unmount (flush + clear in-use flag)", tag);
    report(m, &S_.im, b);
    if (S_.im.trace) fclose(S_.im.trace);
    img_close(&S_.im);
    if (e) { printf("unmount failed %d\n", e); exit(2); }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_root = argc > 1 ? argv[1] : ".";
    g_only = argc > 2 ? argv[2] : NULL;
    if (getenv("NB_BENCH_SECTOR")) g_S = (uint32_t)atoi(getenv("NB_BENCH_SECTOR"));
    if (getenv("NB_BENCH_SEEK_MS")) g_seek_ms = atof(getenv("NB_BENCH_SEEK_MS"));
    uint64_t big = (uint64_t)(getenv("NB_BENCH_BIG_GIB") ? atoi(getenv("NB_BENCH_BIG_GIB")) : 256) * GiB;
    snprintf(g_imgdir, sizeof g_imgdir, "%s/build/bench", g_root);
    run_cmd("mkdir -p '%s'", g_imgdir);
    if (getenv("NTFSBRIDGE_LOG")) { ntfs_log_set_handler(ntfs_log_handler_stderr); ntfs_log_set_levels(NTFS_LOG_LEVEL_ERROR | NTFS_LOG_LEVEL_PERROR | NTFS_LOG_LEVEL_CRITICAL); }
    else ntfs_log_set_handler(ntfs_log_handler_null);
    printf("| %-52s | %7s | %7s | %5s | %7s | %9s | %9s | %10s |\n", "workload (sector %u)", "preads", "pwrites",
           "syncs", "seeks", "read MiB", "write MiB", "simulated s");
    printf("|%s|\n", "---------------------------------------------------------------------------------------------------------------------------");
    make_base(1 * GiB);
    wl_big();
    wl_files();
    wl_dir();
    wl_small("empty 1 GiB", 1 * GiB, 0, 0, false);
    wl_small("big vol, 50% full no holes (first free far)", big, 0.0, 0.50, false);
    wl_small("big vol, 90% full, fragmented", big, 0.0, 0.90, true);
    return 0;
}
