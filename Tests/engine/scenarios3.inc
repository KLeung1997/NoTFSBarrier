/* Scenarios i..m, included by scenarios2.inc. SPDX-License-Identifier: GPL-2.0-or-later */

/* ======================================================================= */
/* i. unsafe states                                                          */
/* ======================================================================= */

static const char KEEP_DATA[] = "this file must survive every unsafe-state session unchanged";

static void make_unsafe_base(const char *p, uint32_t S)
{
    CHECK_RC(make_image(p, S, 64 * MiB, "UNSAFE"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_ref root = nb_root(s.vol);
    put_file(s.vol, root, "keep.txt", KEEP_DATA, sizeof KEEP_DATA, NULL);
    nb_attr d;
    CHECK_RC(mk_dir(s.vol, root, "dir", &d), 0);
    put_file(s.vol, d.ref, "inner.txt", "inner", 5, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
}

/* Mount `p` asking for read/write; it must come up read-only for `want`,
 * without a single device write or sync, and refuse every modification. */
static void check_unsafe(const char *p, uint32_t S, bool want_rw, nb_ro_reason want, const char *what)
{
    printf("      (%s: expecting ro_reason %d)\n", what, (int)want);
    unsigned char d0[32], d1[32];
    CHECK_EQ(ui_file_digest(p, d0), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, want_rw), 0);
    CHECK_EQ(s.info.ro_reason, want);
    nb_volume *v = s.vol;
    if (!v) return;
    nb_ref root = nb_root(v);
    nb_attr a, b;
    nb_ref keep = must_lookup(v, root, "keep.txt");
    CHECK(file_sha_is(v, keep, KEEP_DATA, sizeof KEEP_DATA));
    struct dirlist dl;
    CHECK_RC(collect(v, root, &dl), 0);
    CHECK(dir_has(&dl, "keep.txt") && dir_has(&dl, "dir"));
    dirlist_free(&dl);
    size_t done;
    struct timespec ts = { 1000, 0 };
    CHECK_RC(mk_file(v, root, "new", &a), EROFS);
    CHECK_RC(mk_dir(v, root, "newdir", &a), EROFS);
    CHECK_RC(nb_remove(v, root, "keep.txt", keep), EROFS);
    CHECK_RC(rn(v, root, "keep.txt", root, "other", false), EROFS);
    CHECK_RC(nb_write(v, keep, 0, "zz", 2, &done), EROFS);
    CHECK_RC(nb_truncate(v, keep, 0), EROFS);
    CHECK_RC(nb_set_times(v, keep, &ts, &ts, &ts), EROFS);
    CHECK_RC(nb_lookup(v, root, "new", &b, NULL), ENOENT);
    CHECK(file_sha_is(v, keep, KEEP_DATA, sizeof KEEP_DATA));
    CHECK(!nb_has_failed(v));
    CHECK_RC(nb_sync(v), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);
    CHECK_EQ(s.im.syncs, 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK_EQ(ui_file_digest(p, d1), 0);
    CHECK(memcmp(d0, d1, 32) == 0);              /* the image is byte-for-byte unchanged */
}

static void t_unsafe(uint32_t S)
{
    char base[600], p[600];
    path_in(base, sizeof base, "i-base", S);
    make_unsafe_base(base, S);
    path_in(p, sizeof p, "i-case", S);

    /* control: the clean base mounts read/write */
    CHECK_RC(copy_image(base, p), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    CHECK_RC(sess_unmount(&s), 0);

    /* 1. volume dirty flag */
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(ui_set_dirty_flag(p), 0);
    check_unsafe(p, S, true, NB_RO_DIRTY_FLAG, "dirty flag");
    check_unsafe(p, S, false, NB_RO_REQUESTED, "dirty flag, read-only requested");

    /* 2. unclean $LogFile (restart area says: client open, volume not clean) */
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(ui_make_journal_unclean(p, 1, 1), 0);
    check_unsafe(p, S, true, NB_RO_UNCLEAN_JOURNAL, "unclean journal");

    /* 3. Windows Fast Startup / cached metadata ($LogFile restart area v2.0) */
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(ui_make_journal_unclean(p, 2, 0), 0);
    check_unsafe(p, S, true, NB_RO_HIBERNATED, "fast startup (log v2.0)");

    /* 4. hibernated: /hiberfil.sys that starts with "hibr" */
    static uint8_t hib[8192];
    memset(hib, 0, sizeof hib);
    memcpy(hib, "hibr", 4);
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    put_file(s.vol, nb_root(s.vol), "hiberfil.sys", hib, sizeof hib, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    check_unsafe(p, S, true, NB_RO_HIBERNATED, "hiberfil.sys 'hibr'");

    /* 5. same, with a spelling the library's own (case-sensitive) check misses */
    memcpy(hib, "HIBR", 4);
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    put_file(s.vol, nb_root(s.vol), "HiberFil.SYS", hib, sizeof hib, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    check_unsafe(p, S, true, NB_RO_HIBERNATED, "HiberFil.SYS 'HIBR'");

    /* 6. a hiberfil.sys that is NOT hibernation data (zero header) is fine */
    memset(hib, 0, sizeof hib);
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    put_file(s.vol, nb_root(s.vol), "hiberfil.sys", hib, sizeof hib, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
}

/* ======================================================================= */
/* j. failure injection                                                      */
/* ======================================================================= */

struct fail_stats { int runs, injected, ro_ok, fix_ok, resize_ok; };

static void fail_case(uint32_t S, const char *base, int mode, long N, struct fail_stats *st)
{
    char p[600];
    path_in(p, sizeof p, "j-case", S);
    CHECK_RC(copy_image(base, p), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_ref keep = must_lookup(v, root, "keep.txt");
    nb_ref victim = must_lookup(v, root, "victim.txt");
    s.im.writes_since_arm = 0;
    s.im.torn = mode == 1;
    s.im.fail_nth_write = mode == 2 ? 0 : N;
    s.im.dead_after_writes = mode == 2 ? N : 0;
    static uint8_t buf[300000];
    fill_rand(buf, sizeof buf, 31);
    int first = 0;
#define STEP(x) do { int _e = (x); if (_e && !first) first = _e; } while (0)
    nb_attr a, b;
    size_t done;
    STEP(mk_dir(v, root, "jd", &a));
    nb_ref dir = a.ref;
    STEP(mk_file(v, dir, "jf", &b));
    STEP(nb_write(v, b.ref, 0, buf, sizeof buf, &done));
    STEP(rn(v, dir, "jf", root, "jf2", false));
    STEP(nb_truncate(v, b.ref, 1000));
    STEP(nb_remove(v, root, "victim.txt", victim));
    STEP(nb_sync(v));
#undef STEP
    bool injected = mode == 2 ? s.im.dead : s.im.writes_since_arm >= N;
    long attempts = s.im.writes_since_arm;
    if (injected && mode != 2) {
        /* the failure must have been reported, latched, and must fence all modification */
        CHECK(first != 0 || nb_has_failed(v));
        CHECK(nb_has_failed(v));
        CHECK_RC(mk_file(v, root, "after", &a), EIO);
        CHECK_RC(mk_dir(v, root, "afterd", &a), EIO);
        CHECK_RC(nb_write(v, keep, 0, "x", 1, &done), EIO);
        CHECK_RC(nb_truncate(v, keep, 0), EIO);
        CHECK_RC(nb_remove(v, root, "keep.txt", keep), EIO);
        CHECK_RC(rn(v, root, "keep.txt", root, "k2", false), EIO);
        CHECK_RC(nb_set_times(v, keep, NULL, NULL, NULL), EIO);
        CHECK_RC(nb_sync(v), EIO);
        nb_attr ra;
        CHECK_RC(nb_getattr(v, keep, &ra), 0);          /* reads are still attempted */
        CHECK_EQ(s.im.writes_since_arm, attempts);        /* and not one more write was tried */
    }
    if (injected && mode == 2) {
        CHECK(first != 0 || nb_has_failed(v));
        CHECK(mk_file(v, root, "after", &a) != 0);
        CHECK(nb_write(v, keep, 0, "x", 1, &done) != 0);
        /* the unplug is latched whichever call noticed it first, a read included */
        CHECK(nb_has_failed(v));
        CHECK_RC(mk_file(v, root, "after2", &a), EIO);
    }
    int ue = sess_unmount(&s);
    if (injected && mode != 2) {
        CHECK_RC(ue, EIO);                                 /* unmount reports it, does not hang */
        CHECK_EQ(s.im.writes_since_arm, attempts);
    }
    if (injected && mode == 2)
        CHECK_RC(ue, EIO);              /* and unmount reports it (the in-use flag stays set) */
    if (!injected) {
        CHECK_RC(first, 0);                                 /* nothing was injected: all succeeded */
        CHECK_RC(ue, 0);
        CHECK(fsck_ok(p));
    }
    CHECK_EQ(s.im.violations, 0);
    st->runs++;
    if (!injected) return;
    st->injected++;
    /* the image must still mount read-only and show the untouched file */
    sess r;
    int me = sess_mount(&r, p, S, true, false);
    /* libntfs-3g is not crash safe: a failure between the $MFT and $MFTMirr
     * writes (or a torn sector) leaves a volume it refuses to mount even
     * read-only. That is reported (count below), not asserted away. */
    if (me) printf("      (mode %ld N=%ld: read-only remount refused: %d)\n", (long)mode, N, me);
    if (me == 0) {
        st->ro_ok++;
        nb_attr ka;
        int le = nb_lookup(r.vol, nb_root(r.vol), "keep.txt", &ka, NULL);
        if (mode != 1) {
            if (!le) CHECK(file_sha_is(r.vol, ka.ref, KEEP_DATA, sizeof KEEP_DATA));
        }
        CHECK_RC(sess_unmount(&r), 0);
        CHECK_EQ(r.im.writes, 0);
    }
    /* the session never reached a clean unmount, so the in-use marker is still
     * on disk: a read/write request must come up read-only, with zero writes */
    int fl = ui_read_dirty_flag(p);
    CHECK(fl == 1 || (fl < 0 && me != 0));     /* unreadable only where the mount is refused too */
    sess w;
    int we = sess_mount(&w, p, S, true, true);
    if (we == 0) {
        CHECK_EQ(w.info.ro_reason, NB_RO_DIRTY_FLAG);
        CHECK_RC(sess_unmount(&w), 0);
        CHECK_EQ(w.im.writes, 0);
        CHECK_EQ(w.im.syncs, 0);
    } else {
        CHECK(me != 0);                 /* refused for the same reason as the read-only mount */
    }
    int fx, rz;
    fsck_codes(p, &fx, &rz);
    st->fix_ok += fx == 0;
    st->resize_ok += rz == 0;
}

static void t_failure(uint32_t S)
{
    char base[600];
    path_in(base, sizeof base, "j-base", S);
    CHECK_RC(make_image(base, S, 64 * MiB, "FAIL"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, base, S, true, true), 0);
    put_file(s.vol, nb_root(s.vol), "keep.txt", KEEP_DATA, sizeof KEEP_DATA, NULL);
    put_file(s.vol, nb_root(s.vol), "victim.txt", "victim", 6, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(base));

    static const long Ns[] = { 1, 2, 3, 4, 5, 6, 7, 9, 11, 14, 18, 24, 32, 45, 64, 90, 130, 200, 400 };
    static const char *modes[] = { "clean write failure", "torn write failure", "device unplugged" };
    for (int mode = 0; mode < 3; mode++) {
        struct fail_stats st = { 0 };
        for (size_t i = 0; i < sizeof Ns / sizeof Ns[0]; i++)
            fail_case(S, base, mode, Ns[i], &st);
        printf("      (%s: %d runs, %d injected; read-only remount ok %d; ntfsfix -n ok %d; ntfsresize -i ok %d)\n",
               modes[mode], st.runs, st.injected, st.ro_ok, st.fix_ok, st.resize_ok);
        CHECK(st.injected > 5);
        if (mode != 1) CHECK(st.ro_ok * 2 > st.injected);   /* most failure points leave a mountable image */
    }

    /* a failing sync() at unmount is reported and latched */
    char p[600];
    path_in(p, sizeof p, "j-sync", S);
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_attr a;
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "synced", &a), 0);
    s.im.fail_sync = true;
    CHECK_RC(nb_sync(s.vol), EIO);
    CHECK(nb_has_failed(s.vol));
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "after-sync", &a), EIO);
    CHECK_RC(sess_unmount(&s), EIO);
    CHECK_EQ(s.im.violations, 0);
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    CHECK_RC(sess_unmount(&s), 0);
    /* sync failing only during unmount */
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "synced2", &a), 0);
    s.im.fail_sync = true;
    CHECK_RC(sess_unmount(&s), EIO);
}

/* ======================================================================= */
/* k. metadata files are hidden                                              */
/* ======================================================================= */

static void t_hidden(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "k-hidden", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "HIDDEN"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    CHECK_EQ(root & 0xFFFFFFFFFFFFull, NB_ROOT_RECORD);
    nb_attr a;
    const char *meta[] = { "$MFT", "$MFTMirr", "$LogFile", "$Volume", "$AttrDef", "$Bitmap", "$Boot",
                           "$BadClus", "$Secure", "$UpCase", "$Extend", "$mft", "$EXTEND" };
    struct dirlist d;
    CHECK_RC(collect(v, root, &d), 0);
    CHECK_EQ(d.n, 0);                                               /* nothing listed in an empty volume */
    dirlist_free(&d);
    nb_ref u;
    put_file(v, root, "user", "u", 1, &u);
    for (size_t i = 0; i < sizeof meta / sizeof meta[0]; i++) {
        CHECK_RC(nb_lookup(v, root, meta[i], &a, NULL), ENOENT);
        /* A ref in the metadata range is refused by the range check (EPERM);
         * a valid USER ref with a metadata NAME gets past that and must be
         * stopped by the name-based protection (the entry is hidden: ENOENT). */
        CHECK_RC(nb_remove(v, root, meta[i], root + 1), EPERM);
        CHECK_RC(nb_remove(v, root, meta[i], u), ENOENT);
        CHECK_RC(rn(v, root, meta[i], root, "stolen", false), ENOENT);
        CHECK_RC(nb_rename(v, root, meta[i], u, root, "stolen", false), ENOENT);
        CHECK_RC(mk_file(v, root, meta[i], &a), EEXIST);            /* the names are taken in the root index */
    }
    CHECK_RC(nb_lookup(v, root, "user", &a, NULL), 0);              /* the user file was not touched */
    CHECK_EQ(a.ref, u);
    CHECK_RC(collect(v, root, &d), 0);
    CHECK_EQ(d.n, 1);
    for (size_t i = 0; i < d.n; i++) CHECK(d.refs[i] > 15);
    dirlist_free(&d);
    CHECK(u > 15);

    uint8_t byte; size_t done;
    struct timespec ts = { 5, 0 };
    for (uint64_t rec = 0; rec < 16; rec++) {
        if (rec == NB_ROOT_RECORD) continue;
        nb_ref r = rec;                                             /* sequence 0 */
        nb_ref r2 = rec | ((uint64_t)rec << 48);                    /* with its genuine-looking sequence */
        nb_ref rr[2] = { r, r2 };
        for (int k = 0; k < 2; k++) {
            CHECK_RC(nb_getattr(v, rr[k], &a), EPERM);
            CHECK_RC(nb_read(v, rr[k], 0, &byte, 1, &done), EPERM);
            CHECK_RC(nb_write(v, rr[k], 0, &byte, 1, &done), EPERM);
            CHECK_RC(nb_truncate(v, rr[k], 0), EPERM);
            CHECK_RC(nb_set_times(v, rr[k], &ts, &ts, &ts), EPERM);
            CHECK_RC(nb_readdir(v, rr[k], collect_cb, &d), EPERM);
            CHECK_RC(mk_file(v, rr[k], "x", &a), EPERM);
            CHECK_RC(nb_remove(v, root, "user", rr[k]), EPERM);
            CHECK_RC(rn(v, rr[k], "x", root, "y", false), EPERM);
            CHECK_RC(rn(v, root, "user", rr[k], "y", false), EPERM);
        }
    }
    CHECK_RC(nb_getattr(v, 0, &a), EPERM);
    CHECK_RC(nb_getattr(v, root ^ (1ull << 48), &a), ESTALE);     /* root with a wrong sequence */
    CHECK_RC(nb_getattr(v, root, &a), 0);
    CHECK_EQ(a.type, NB_DIR);
    CHECK_EQ(a.ref, root);
    CHECK_RC(nb_getattr(v, 1ull << 40, &a), ENOENT);              /* far beyond the MFT */
    CHECK_RC(nb_getattr(v, 0xFFFFFFFFFFFFull, &a), ENOENT);
    CHECK_RC(nb_getattr(v, ~0ull, &a), ENOENT);
    CHECK_RC(nb_getattr(v, 17, &a), ENOENT);                       /* unused record */
    CHECK_RC(nb_remove(v, root, "user", u), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    /* the same checks on a read-only mount */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "$MFT", &a, NULL), ENOENT);
    CHECK_RC(nb_getattr(s.vol, 3, &a), EPERM);
    CHECK_RC(sess_unmount(&s), 0);
}

/* ======================================================================= */
/* l. remount cycles                                                         */
/* ======================================================================= */

static void t_cycles(uint32_t S)
{
    enum { CYC = 50 };
    char p[600];
    path_in(p, sizeof p, "l-cycles", S);
    CHECK_RC(make_image(p, S, 128 * MiB, "CYCLES"), 0);
    sha want[CYC];
    size_t sizes[CYC];
    nb_ref refs[CYC];
    for (int c = 0; c < CYC; c++) {
        sess s;
        CHECK_RC(sess_mount(&s, p, S, true, true), 0);
        CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
        nb_ref root = nb_root(s.vol);
        sizes[c] = (size_t)(1 + (c * 7919u) % 200000);
        uint8_t *b = malloc(sizes[c]);
        fill_rand(b, sizes[c], 7000 + c);
        want[c] = sha_of(b, sizes[c]);
        char nm[32];
        snprintf(nm, sizeof nm, "cycle-%02d", c);
        put_file(s.vol, root, nm, b, sizes[c], &refs[c]);
        if (c % 5 == 4) {                                           /* also modify and delete earlier ones */
            char old[32];
            snprintf(old, sizeof old, "cycle-%02d", c - 3);
            if (c - 3 >= 0 && sizes[c - 3] != 0) {
                nb_attr a;
                CHECK_RC(nb_lookup(s.vol, root, old, &a, NULL), 0);
                CHECK_RC(nb_remove(s.vol, root, old, a.ref), 0);
                sizes[c - 3] = (size_t)-1;                          /* mark deleted */
            }
        }
        free(b);
        CHECK_RC(sess_unmount(&s), 0);
        CHECK_EQ(s.im.violations, 0);
        /* verify everything that should exist, read-only (zero writes) */
        CHECK_RC(sess_mount(&s, p, S, true, false), 0);
        for (int k = 0; k <= c; k++) {
            snprintf(nm, sizeof nm, "cycle-%02d", k);
            nb_attr a;
            if (sizes[k] == (size_t)-1) { CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), nm, &a, NULL), ENOENT); continue; }
            int e = nb_lookup(s.vol, nb_root(s.vol), nm, &a, NULL);
            CHECK_RC(e, 0);
            if (e) continue;
            CHECK_EQ(a.ref, refs[k]);
            uint8_t *got; size_t n;
            CHECK_RC(read_all(s.vol, a.ref, &got, &n), 0);
            CHECK(n == sizes[k] && sha_eq(sha_of(got, n), want[k]));
            free(got);
        }
        CHECK_RC(sess_unmount(&s), 0);
        CHECK_EQ(s.im.writes, 0);
        if (c % 10 == 9) CHECK(fsck_ok(p));
    }
    CHECK(fsck_ok(p));
}

/* ======================================================================= */
/* m. attributes, times, compressed / encrypted / reparse                    */
/* ======================================================================= */

static void t_misc(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "m-misc", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "MISC"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_attr a, b, d;
    struct timespec before;
    clock_gettime(CLOCK_REALTIME, &before);
    CHECK_RC(mk_file(v, root, "t.txt", &a), 0);
    CHECK_EQ(a.nlink, 1);
    CHECK_EQ(a.parent, root);
    CHECK(a.btime.tv_sec >= before.tv_sec - 2 && a.btime.tv_sec <= before.tv_sec + 5);
    CHECK(a.mtime.tv_sec >= before.tv_sec - 2);
    CHECK_RC(nb_getattr(v, root, &d), 0);
    CHECK_EQ(d.parent, root);
    CHECK_EQ(d.size, 0);
    CHECK_RC(mk_dir(v, root, "sub", &d), 0);
    CHECK_RC(mk_file(v, d.ref, "in", &b), 0);
    CHECK_EQ(b.parent, d.ref);

    /* explicit times, 100 ns resolution, round trip */
    struct timespec bt = { 1700000000, 123456700 }, mt = { 1600000000, 5000 * 100 }, at = { 1500000000, 0 };
    CHECK_RC(nb_set_times(v, a.ref, &bt, &mt, &at), 0);
    CHECK_RC(nb_getattr(v, a.ref, &b), 0);
    CHECK(b.btime.tv_sec == bt.tv_sec && b.btime.tv_nsec == bt.tv_nsec);
    CHECK(b.mtime.tv_sec == mt.tv_sec && b.mtime.tv_nsec == mt.tv_nsec);
    CHECK(b.atime.tv_sec == at.tv_sec && b.atime.tv_nsec == at.tv_nsec);
    CHECK(b.ctime.tv_sec >= before.tv_sec - 2);                         /* ctime = now */
    struct timespec omit = { 0, UTIME_OMIT }, m2 = { 1234567890, 999999999 };
    CHECK_RC(nb_set_times(v, a.ref, NULL, &m2, &omit), 0);
    CHECK_RC(nb_getattr(v, a.ref, &b), 0);
    CHECK(b.mtime.tv_sec == 1234567890 && b.mtime.tv_nsec == 999999900);   /* truncated to 100 ns */
    CHECK(b.btime.tv_sec == bt.tv_sec && b.atime.tv_sec == at.tv_sec);
    struct timespec now_ts = { 0, UTIME_NOW };
    CHECK_RC(nb_set_times(v, a.ref, NULL, &now_ts, &now_ts), 0);
    CHECK_RC(nb_getattr(v, a.ref, &b), 0);
    CHECK(b.mtime.tv_sec >= before.tv_sec - 2 && b.atime.tv_sec >= before.tv_sec - 2);
    struct timespec old = { -12000000000LL, 0 }, far = { 250000000000LL, 1 }, badns = { 5, 1000000000 };
    CHECK_RC(nb_set_times(v, a.ref, &old, NULL, NULL), ERANGE);       /* before 1601 */
    CHECK_RC(nb_set_times(v, a.ref, NULL, &badns, NULL), EINVAL);
    CHECK_RC(nb_set_times(v, a.ref, NULL, &far, NULL), 0);            /* year ~9900 */
    CHECK_RC(nb_getattr(v, a.ref, &b), 0);
    CHECK(b.mtime.tv_sec == far.tv_sec && b.mtime.tv_nsec == 0);
    struct timespec huge = { INT64_MAX / 2, 0 };
    CHECK_RC(nb_set_times(v, a.ref, NULL, &huge, NULL), ERANGE);
    CHECK_RC(nb_set_times(v, a.ref, &mt, &mt, &mt), 0);
    /* writing updates mtime/ctime; reading does not touch the volume */
    struct timespec pre;
    clock_gettime(CLOCK_REALTIME, &pre);
    size_t done;
    CHECK_RC(nb_write(v, a.ref, 0, "x", 1, &done), 0);
    CHECK_RC(nb_getattr(v, a.ref, &b), 0);
    CHECK(b.mtime.tv_sec >= pre.tv_sec - 2 && b.ctime.tv_sec >= pre.tv_sec - 2);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));

    /* flag-only simulations (the data is plain, the standard-information bits are set) */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    v = s.vol; root = nb_root(v);
    uint8_t body[3000];
    fill_rand(body, sizeof body, 3);
    put_file(v, root, "comp", body, sizeof body, NULL);
    put_file(v, root, "enc", body, sizeof body, NULL);
    put_file(v, root, "reparse", body, sizeof body, NULL);
    put_file(v, root, "flags", body, sizeof body, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_RC(ui_add_file_flags(p, "comp", 0x800), 0);
    CHECK_RC(ui_add_file_flags(p, "enc", 0x4000), 0);
    CHECK_RC(ui_add_file_flags(p, "reparse", 0x400), 0);
    CHECK_RC(ui_add_file_flags(p, "flags", 0x1 | 0x2 | 0x4), 0);
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    v = s.vol; root = nb_root(v);
    nb_attr c, e, r, f;
    CHECK_RC(nb_lookup(v, root, "comp", &c, NULL), 0);
    CHECK_RC(nb_lookup(v, root, "enc", &e, NULL), 0);
    CHECK_RC(nb_lookup(v, root, "reparse", &r, NULL), 0);
    CHECK_RC(nb_lookup(v, root, "flags", &f, NULL), 0);
    CHECK(c.ntfs_flags & NB_FLAG_COMPRESSED);
    CHECK(e.ntfs_flags & NB_FLAG_ENCRYPTED);
    CHECK_EQ(r.type, NB_REPARSE);
    CHECK_EQ(f.type, NB_FILE);
    CHECK_EQ(f.ntfs_flags & 7, 7);
    uint8_t got[3000];
    CHECK_RC(nb_read(v, c.ref, 0, got, sizeof got, &done), 0);           /* compressed: read OK */
    CHECK(done == sizeof got && !memcmp(got, body, sizeof got));
    CHECK_RC(nb_write(v, c.ref, 0, "z", 1, &done), ENOTSUP);
    CHECK_RC(nb_truncate(v, c.ref, 10), ENOTSUP);
    CHECK_RC(nb_read(v, e.ref, 0, got, sizeof got, &done), EACCES);
    CHECK_RC(nb_write(v, e.ref, 0, "z", 1, &done), EACCES);
    CHECK_RC(nb_truncate(v, e.ref, 0), EACCES);
    CHECK_RC(nb_read(v, r.ref, 0, got, sizeof got, &done), ENOTSUP);
    CHECK_RC(nb_write(v, r.ref, 0, "z", 1, &done), ENOTSUP);
    CHECK_RC(nb_truncate(v, r.ref, 0), ENOTSUP);
    struct dirlist dl;
    CHECK_RC(collect(v, root, &dl), 0);
    for (size_t i = 0; i < dl.n; i++)
        if (!strcmp(dl.names[i], "reparse")) CHECK_EQ(dl.types[i], NB_REPARSE);
    dirlist_free(&dl);
    CHECK_RC(rn(v, root, "reparse", root, "reparse2", false), 0);   /* removing / renaming is allowed */
    CHECK_RC(nb_remove(v, root, "reparse2", r.ref), 0);
    CHECK_RC(nb_remove(v, root, "enc", e.ref), 0);
    CHECK_RC(nb_remove(v, root, "comp", c.ref), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
}

#include "scenarios4.inc"
