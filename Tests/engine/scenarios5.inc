/* SPDX-License-Identifier: GPL-2.0-or-later */
/* scenarios5.inc - cache coherence and held-inode safety (included by test_engine.c) */

int nb_selfcheck_cache(nb_volume *v);       /* compiled in with -DNB_SELFCHECK (see scripts/test-engine.sh) */

/* ======================================================================= */
/* s1. random interleaving against an in-memory model                         */
/* ======================================================================= */

#define MF 12
#define MD 3                            /* root + 2 subdirectories */
struct mfile {
    char name[48];
    int dir;
    nb_ref ref;
    bool live;
    uint8_t *data;
    size_t len, cap;
    int gen;
};

static void mf_resize(struct mfile *f, size_t n)
{
    if (n > f->cap) {
        size_t nc = n + n / 2 + 4096;
        f->data = realloc(f->data, nc);
        memset(f->data + f->cap, 0, nc - f->cap);
        f->cap = nc;
    }
    if (n > f->len) memset(f->data + f->len, 0, n - f->len);
    f->len = n;
}

static bool mf_matches(nb_volume *v, struct mfile *f)
{
    nb_attr a;
    if (nb_getattr(v, f->ref, &a) || a.size != f->len) return false;
    uint8_t *got = NULL;
    size_t n = 0;
    if (read_all(v, f->ref, &got, &n)) return false;
    bool ok = n == f->len && (n == 0 || memcmp(got, f->data, n) == 0);
    free(got);
    return ok;
}

static int names_cb(void *c, const char *name, nb_ref ref, nb_type t)
{
    struct dirlist *d = c;
    return collect_cb(d, name, ref, t);
}

static bool dir_matches(nb_volume *v, nb_ref dref, struct mfile *f, int dir, nb_ref *subs, int nsub)
{
    struct dirlist dl = { 0 };
    bool ok = nb_readdir(v, dref, names_cb, &dl) == 0;
    size_t want = 0;
    for (int i = 0; i < MF; i++) if (f[i].live && f[i].dir == dir) want++;
    if (dir == 0) want += (size_t)nsub;
    ok = ok && dl.n == want;
    for (size_t i = 0; ok && i < dl.n; i++) {
        bool found = false;
        for (int k = 0; k < MF; k++)
            if (f[k].live && f[k].dir == dir && !strcmp(f[k].name, dl.names[i]) && f[k].ref == dl.refs[i]) found = true;
        for (int k = 0; dir == 0 && k < nsub; k++) if (subs[k] == dl.refs[i]) found = true;
        ok = found;
    }
    free(dl.names); free(dl.refs); free(dl.types);
    return ok;
}

/* Independent read-only session over the same image file: sees only what reached the device. */
static void verify_via_second_session(const char *p, uint32_t S, struct mfile *f, nb_ref *dirs)
{
    sess r;
    int e = sess_mount(&r, p, S, false, false);
    CHECK_RC(e, 0);
    if (e) return;
    for (int i = 0; i < MF; i++) {
        if (!f[i].live) continue;
        nb_attr a;
        int le = nb_lookup(r.vol, dirs[f[i].dir], f[i].name, &a, NULL);
        CHECK_RC(le, 0);
        if (le) continue;
        CHECK_EQ(a.ref, f[i].ref);
        CHECK_EQ(a.size, f[i].len);
        uint8_t *got = NULL; size_t n = 0;
        CHECK_RC(read_all(r.vol, a.ref, &got, &n), 0);
        CHECK(n == f[i].len && (n == 0 || memcmp(got, f[i].data, n) == 0));
        free(got);
    }
    sess_unmount(&r);
}

static void t_cachemodel(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "s1-model", S);
    CHECK_RC(make_image(p, S, 256 * MiB, "MODEL"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref dirs[MD], subs[MD - 1];
    dirs[0] = nb_root(v);
    for (int i = 1; i < MD; i++) {
        char nm[16]; nb_attr a;
        snprintf(nm, sizeof nm, "sub%d", i);
        CHECK_RC(mk_dir(v, dirs[0], nm, &a), 0);
        dirs[i] = subs[i - 1] = a.ref;
    }
    struct mfile f[MF];
    memset(f, 0, sizeof f);
    uint64_t rng = 0x5EED0000ull + S;
    static const size_t lens[] = { 1, 5, 100, 511, 512, 513, 700, 1000, 3000, 4095, 4096, 4097, 9000, 65535, 65536, 70000, 300000, 1048577 };
    int maxvalid = 0, steps = 3000, remounts = 0;
    uint8_t *buf = malloc(3 * MiB), *rd = malloc(3 * MiB);
    for (int step = 0; step < steps; step++) {
        int k = (int)(rng_next(&rng) % MF);
        struct mfile *e = &f[k];
        unsigned op = (unsigned)(rng_next(&rng) % 100);
        nb_attr a;
        size_t d = 0;
        if (!e->live) {
            e->dir = (int)(rng_next(&rng) % MD);
            snprintf(e->name, sizeof e->name, "m%02d-g%d", k, ++e->gen);
            if (nb_create(v, dirs[e->dir], e->name, false, &a)) { CHECK(false); break; }
            e->ref = a.ref; e->live = true; e->len = 0;
            continue;
        }
        if (rng_next(&rng) % 50 == 0) {                 /* quiesce: marker clear, next mutation re-marks */
            CHECK_RC(nb_quiesce(v), 0);
            CHECK_EQ(nb_is_quiescent(v), 1);
            CHECK_EQ(ui_read_dirty_flag(p), 0);
            continue;
        }
        if (op < 40) {                                  /* write */
            size_t n = lens[rng_next(&rng) % (sizeof lens / sizeof lens[0])];
            if (rng_next(&rng) % 40 == 0) n = 3 * MiB;
            uint64_t off = rng_next(&rng) % 4 == 0 ? e->len : rng_next(&rng) % (e->len + 100000);
            fill_rand(buf, n, (uint64_t)step * 7 + 1);
            CHECK_RC(nb_write(v, e->ref, off, buf, n, &d), 0);
            CHECK_EQ(d, n);
            if (off + n > e->len) mf_resize(e, off + n);
            memcpy(e->data + off, buf, n);
        } else if (op < 55) {                           /* read a random range */
            uint64_t off = rng_next(&rng) % (e->len + 10);
            size_t n = lens[rng_next(&rng) % (sizeof lens / sizeof lens[0])];
            CHECK_RC(nb_read(v, e->ref, off, rd, n, &d), 0);
            size_t want = off >= e->len ? 0 : (e->len - off < n ? e->len - off : n);
            CHECK_EQ(d, want);
            CHECK(d == 0 || memcmp(rd, e->data + off, d) == 0);
        } else if (op < 62) {                           /* truncate (shrink or grow) */
            size_t n = rng_next(&rng) % (e->len + 50000);
            CHECK_RC(nb_truncate(v, e->ref, n), 0);
            mf_resize(e, n);
        } else if (op < 72) {                           /* getattr / lookup agree with the model */
            CHECK_RC(nb_getattr(v, e->ref, &a), 0);
            CHECK_EQ(a.size, e->len);
            nb_attr b;
            char st[NB_NAME_MAX];
            CHECK_RC(nb_lookup(v, dirs[e->dir], e->name, &b, st), 0);
            CHECK_EQ(b.ref, e->ref);
            CHECK_EQ(b.size, e->len);
            CHECK(!strcmp(st, e->name));
        } else if (op < 80) {                           /* rename, maybe replacing another file */
            int j = (int)(rng_next(&rng) % MF);
            bool repl = j != k && f[j].live && rng_next(&rng) % 2;
            char nn[48];
            int nd = repl ? f[j].dir : (int)(rng_next(&rng) % MD);
            if (repl) snprintf(nn, sizeof nn, "%s", f[j].name);
            else snprintf(nn, sizeof nn, "m%02d-r%d", k, ++e->gen);
            CHECK_RC(nb_rename(v, dirs[e->dir], e->name, e->ref, dirs[nd], nn, repl), 0);
            if (repl) f[j].live = false;
            e->dir = nd;
            snprintf(e->name, sizeof e->name, "%s", nn);
        } else if (op < 85) {                           /* remove */
            CHECK_RC(nb_remove(v, dirs[e->dir], e->name, e->ref), 0);
            CHECK_RC(nb_lookup(v, dirs[e->dir], e->name, &a, NULL), ENOENT);
            CHECK_RC(nb_getattr(v, e->ref, &a), ENOENT);
            e->live = false;
        } else if (op < 90) {                           /* readdir shows every live file */
            int dd = (int)(rng_next(&rng) % MD);
            CHECK(dir_matches(v, dirs[dd], f, dd, subs, MD - 1));
        } else if (op < 94) {
            struct timespec t = { 1500000000 + (time_t)(rng_next(&rng) % 1000000), 123456700 };
            CHECK_RC(nb_set_times(v, e->ref, NULL, &t, NULL), 0);
            CHECK_RC(nb_getattr(v, e->ref, &a), 0);
            CHECK(a.mtime.tv_sec == t.tv_sec && a.mtime.tv_nsec == t.tv_nsec);
            CHECK_EQ(a.size, e->len);
        } else if (op < 97) {
            CHECK_RC(nb_sync(v), 0);
        } else {                                        /* a read of ANOTHER file between writes to this one */
            int j = (int)(rng_next(&rng) % MF);
            if (f[j].live) CHECK(mf_matches(v, &f[j]));
        }
        if (step % 25 == 0) {
            int n = nb_selfcheck_cache(v);
            CHECK(n >= 0);
            if (n > maxvalid) maxvalid = n;
        }
        if (step % 600 == 599) {                        /* durability + full remount verification */
            CHECK_RC(nb_sync(v), 0);
            verify_via_second_session(p, S, f, dirs);   /* everything is on the device after nb_sync */
            CHECK_RC(sess_unmount(&s), 0);
            CHECK_EQ(s.im.violations, 0);
            CHECK(fsck_ok(p));
            CHECK_RC(sess_mount(&s, p, S, true, true), 0);
            CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
            v = s.vol;
            remounts++;
            for (int i = 0; i < MF; i++) if (f[i].live) CHECK(mf_matches(v, &f[i]));
            for (int dd = 0; dd < MD; dd++) CHECK(dir_matches(v, dirs[dd], f, dd, subs, MD - 1));
        }
    }
    for (int i = 0; i < MF; i++) if (f[i].live) CHECK(mf_matches(v, &f[i]));
    CHECK(nb_selfcheck_cache(v) >= 0);
    CHECK(!nb_has_failed(v));
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    /* final remount: every file exactly as modelled */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    for (int i = 0; i < MF; i++) {
        if (!f[i].live) continue;
        nb_attr a;
        CHECK_RC(nb_lookup(s.vol, dirs[f[i].dir], f[i].name, &a, NULL), 0);
        CHECK(mf_matches(s.vol, &f[i]));
    }
    CHECK_RC(sess_unmount(&s), 0);
    printf("      (%d steps, %d remounts, up to %d cached blocks in use)\n", steps, remounts, maxvalid);
    CHECK(maxvalid > 50);                               /* the cache really was exercised */
    for (int i = 0; i < MF; i++) free(f[i].data);
    free(buf); free(rd);
    unlink(p);
}

/* ======================================================================= */
/* s2. failure injection with the caches active                               */
/* ======================================================================= */

static void s2_populate(const char *base, uint32_t S)
{
    CHECK_RC(make_image(base, S, 64 * MiB, "CACHEFAIL"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, base, S, true, true), 0);
    nb_ref root = nb_root(s.vol);
    nb_attr d;
    CHECK_RC(mk_dir(s.vol, root, "dir", &d), 0);
    uint8_t *big = malloc(MiB);
    fill_rand(big, MiB, 99);
    put_file(s.vol, root, "A", big, 100000, NULL);
    put_file(s.vol, root, "B", "bee", 3, NULL);
    put_file(s.vol, d.ref, "C", big, 6000, NULL);
    free(big);
    CHECK_RC(sess_unmount(&s), 0);
}

/* The deferred close error: nb_write succeeded, the inode close happens in a later call. */
static void t_cachefail(uint32_t S)
{
    char base[600], p[600];
    path_in(base, sizeof base, "s2-base", S);
    path_in(p, sizeof p, "s2-case", S);
    s2_populate(base, S);
    enum { V_SYNC, V_LOOKUP, V_READDIR, V_CREATE, V_REMOVE, V_RENAME, V_TRUNC, V_TIMES, V_WRITE_OTHER,
           V_UNMOUNT, V_GETATTR_SAME, V_GETATTR_OTHER, V_READ_SAME, V_FLUSH, V_COUNT };
    static const char *vn[] = { "sync", "lookup", "readdir", "create", "remove", "rename", "truncate",
                                "set_times", "write-other", "unmount", "getattr-same", "getattr-other", "read-same", "flush-metadata" };
    uint8_t chunk[5000];
    fill_rand(chunk, sizeof chunk, 4);
    for (int var = 0; var < V_COUNT; var++) {
        CHECK_RC(copy_image(base, p), 0);
        sess s;
        CHECK_RC(sess_mount(&s, p, S, true, true), 0);
        nb_volume *v = s.vol;
        nb_ref root = nb_root(v);
        nb_attr a, ab;
        CHECK_RC(nb_lookup(v, root, "A", &a, NULL), 0);
        CHECK_RC(nb_lookup(v, root, "B", &ab, NULL), 0);
        size_t d;
        /* warm the cache, then write A: succeeds; its inode close is deferred */
        CHECK(file_sha_is(v, ab.ref, "bee", 3));
        CHECK_RC(nb_write(v, a.ref, 90000, chunk, sizeof chunk, &d), 0);
        CHECK_EQ(d, sizeof chunk);
        CHECK(!nb_has_failed(v));
        CHECK(nb_selfcheck_cache(v) >= 0);
        s.im.writes_since_arm = 0;
        s.im.fail_nth_write = 1;                    /* the very next device write fails */
        int e = 0;
        bool reports = true;                        /* does this call have to report the deferred failure? */
        nb_attr t;
        switch (var) {
        case V_SYNC: e = nb_sync(v); break;
        case V_LOOKUP: e = nb_lookup(v, root, "A", &t, NULL); break;
        case V_READDIR: { struct dirlist dl = { 0 }; e = nb_readdir(v, root, collect_cb, &dl);
                          free(dl.names); free(dl.refs); free(dl.types); break; }
        case V_CREATE: e = nb_create(v, root, "new", false, &t); break;
        case V_REMOVE: e = nb_remove(v, root, "B", ab.ref); break;
        case V_RENAME: e = rn(v, root, "B", root, "B2", false); break;
        case V_TRUNC: e = nb_truncate(v, ab.ref, 1); break;
        case V_TIMES: e = nb_set_times(v, ab.ref, NULL, NULL, NULL); break;
        case V_WRITE_OTHER: e = nb_write(v, ab.ref, 0, "x", 1, &d); break;
        case V_UNMOUNT: e = nb_unmount(v); s.vol = NULL; break;
        case V_FLUSH: e = nb_flush_metadata(v); break;
        case V_GETATTR_SAME: e = nb_getattr(v, a.ref, &t); reports = false; break;
        case V_GETATTR_OTHER: e = nb_getattr(v, ab.ref, &t); reports = false; break;
        case V_READ_SAME: { uint8_t g[64]; e = nb_read(v, a.ref, 90000, g, sizeof g, &d); reports = false;
                            CHECK(e || (d == 64 && !memcmp(g, chunk, 64))); break; }
        }
        printf("      variant %-14s -> %d (%s)\n", vn[var], e, e ? strerror(e) : "ok");
        if (reports) {
            CHECK_RC(e, EIO);                       /* never silently dropped */
            if (var != V_UNMOUNT) CHECK(nb_has_failed(v));
        } else {
            CHECK_RC(e, 0);                         /* served from the held inode: no device write, no error */
            CHECK(!nb_has_failed(v));
            CHECK_EQ(s.im.writes_since_arm, 0);
            /* the error must still surface: at the next call that needs the inode closed */
            CHECK_RC(nb_sync(v), EIO);
            CHECK(nb_has_failed(v));
        }
        if (s.vol) {
            /* latched: the cache is gone, nothing can be modified, reads still work */
            CHECK_EQ(nb_selfcheck_cache(v), 0);
            CHECK_RC(nb_write(v, ab.ref, 0, "y", 1, &d), EIO);
            CHECK_RC(nb_create(v, root, "after", false, &t), EIO);
            CHECK_RC(nb_sync(v), EIO);
            CHECK_RC(nb_truncate(v, ab.ref, 0), EIO);
            CHECK(nb_unmount(v) != 0);
            s.vol = NULL;
        }
        img_close(&s.im);
        /* the in-use flag stayed set: the next mount is read-only because of it */
        sess r;
        CHECK_RC(sess_mount(&r, p, S, true, true), 0);
        CHECK_EQ(r.info.ro_reason, NB_RO_DIRTY_FLAG);
        CHECK_EQ(r.im.writes, 0);
        CHECK_RC(sess_unmount(&r), 0);
    }

    /* Sweep: fail the Nth device write of a mixed sequence on a warm cache; the cache
     * must never hold anything the device does not (oracle: nb_selfcheck_cache), a
     * failure drops it, and the latch behaves as before. */
    int failed_runs = 0, ok_runs = 0;
    for (int mode = 0; mode < 2; mode++) {          /* clean failure / torn write */
        for (long N = 1; N <= 60; N++) {
            CHECK_RC(copy_image(base, p), 0);
            sess s;
            CHECK_RC(sess_mount(&s, p, S, true, true), 0);
            nb_volume *v = s.vol;
            nb_ref root = nb_root(v);
            nb_attr a, b, c, dd, t;
            CHECK_RC(nb_lookup(v, root, "A", &a, NULL), 0);
            CHECK_RC(nb_lookup(v, root, "B", &b, NULL), 0);
            CHECK_RC(nb_lookup(v, root, "dir", &dd, NULL), 0);
            CHECK_RC(nb_lookup(v, dd.ref, "C", &c, NULL), 0);
            uint8_t g[8192];
            size_t d;
            CHECK_RC(nb_read(v, a.ref, 0, g, sizeof g, &d), 0);       /* warm */
            s.im.writes_since_arm = 0;
            s.im.torn = mode == 1;
            s.im.fail_nth_write = N;
            int es[12];
            int i = 0;
            es[i++] = nb_write(v, a.ref, 4000, chunk, sizeof chunk, &d);
            es[i++] = nb_create(v, root, "E", false, &t);
            if (!es[i - 1]) es[i++] = nb_write(v, t.ref, 0, chunk, 3000, &d);
            es[i++] = nb_write(v, a.ref, 120000, chunk, sizeof chunk, &d);
            es[i++] = nb_truncate(v, c.ref, 100);
            es[i++] = rn(v, root, "B", dd.ref, "B2", false);
            es[i++] = nb_sync(v);
            es[i++] = nb_remove(v, dd.ref, "C", c.ref);
            es[i++] = nb_write(v, a.ref, 10, chunk, 100, &d);
            bool any = false;
            for (int k = 0; k < i; k++) any |= es[k] != 0;
            bool failed = nb_has_failed(v);
            if (!failed) CHECK(nb_selfcheck_cache(v) >= 0);
            else CHECK_EQ(nb_selfcheck_cache(v), 0);
            if (any) {
                CHECK(failed);                                  /* an error implies the latch */
                for (int k = 0; k < i; k++) CHECK(es[k] == 0 || es[k] == EIO);
                failed_runs++;
            } else {
                ok_runs++;
            }
            if (failed) {                                       /* after the latch nothing may modify */
                CHECK_RC(nb_write(v, a.ref, 0, "z", 1, &d), EIO);
                CHECK_RC(nb_sync(v), EIO);
            }
            int ue = nb_unmount(v);
            s.vol = NULL;
            CHECK_EQ(s.im.violations, 0);
            if (failed) CHECK(ue != 0);
            img_close(&s.im);
            if (!failed && ue) {                                /* the Nth write fell inside nb_unmount itself */
                CHECK_RC(ue, EIO);
                failed_runs++; ok_runs--;
            }
            if (!failed && !ue) {
                CHECK(fsck_ok(p));
                sess r;                                         /* what is on disk is what was written */
                CHECK_RC(sess_mount(&r, p, S, true, true), 0);
                nb_attr ra;
                CHECK_RC(nb_lookup(r.vol, root, "A", &ra, NULL), 0);
                uint8_t *got = NULL; size_t n = 0;
                CHECK_RC(read_all(r.vol, ra.ref, &got, &n), 0);
                CHECK(n == 120000 + sizeof chunk && !memcmp(got + 120000, chunk, sizeof chunk) &&
                      !memcmp(got + 10, chunk, 100));
                free(got);
                CHECK_RC(sess_unmount(&r), 0);
            }
        }
    }
    printf("      (sweep: %d runs hit a failure, %d completed)\n", failed_runs, ok_runs);
    CHECK(failed_runs > 20 && ok_runs > 0);
    unlink(p);
}
