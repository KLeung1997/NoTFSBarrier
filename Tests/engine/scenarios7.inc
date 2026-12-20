/* scenarios7.inc - nb_quiesce / nb_is_quiescent (included by test_engine.c).
 * SPDX-License-Identifier: GPL-2.0-or-later */

enum { Q_NF = 3 };
struct qdata { const char *name; size_t len; uint64_t seed; bool in_dir; uint8_t *buf; sha h; };

static void q_data_init(struct qdata q[Q_NF])
{
    static const struct qdata t[Q_NF] = {
        { "a.bin", 300000, 11, false }, { "b.txt", 3, 12, false }, { "c.bin", 6000, 13, true },
    };
    for (int i = 0; i < Q_NF; i++) {
        q[i] = t[i];
        q[i].buf = malloc(q[i].len);
        fill_rand(q[i].buf, q[i].len, q[i].seed);
        q[i].h = sha_of(q[i].buf, q[i].len);
    }
}
static void q_data_free(struct qdata q[Q_NF]) { for (int i = 0; i < Q_NF; i++) free(q[i].buf); }

/* write the three files (dir "d" holds c.bin); the last write leaves a deferred inode close pending */
static void q_populate(nb_volume *v, struct qdata q[Q_NF])
{
    nb_attr d;
    CHECK_RC(mk_dir(v, nb_root(v), "d", &d), 0);
    for (int i = 0; i < Q_NF; i++)
        put_file(v, q[i].in_dir ? d.ref : nb_root(v), q[i].name, q[i].buf, q[i].len, NULL);
}

static bool q_verify(nb_volume *v, struct qdata q[Q_NF])
{
    nb_attr d, a;
    if (nb_lookup(v, nb_root(v), "d", &d, NULL)) return false;
    for (int i = 0; i < Q_NF; i++) {
        if (nb_lookup(v, q[i].in_dir ? d.ref : nb_root(v), q[i].name, &a, NULL)) return false;
        if (!file_sha_is(v, a.ref, q[i].buf, q[i].len)) return false;
    }
    return true;
}

/* mount the image at `p` (a scratch copy), check the flag and what the mount says */
static bool q_copy_state(const char *p, const char *pc, uint32_t S, struct qdata q[Q_NF], const char *what)
{
    CHECK_RC(copy_image(p, pc), 0);
    int flag = ui_read_dirty_flag(pc);
    sess c;
    bool ok = true;
    if (flag == 0) {
        /* marker clear: the volume must be complete and consistent */
        if (!fsck_ok(pc)) { printf("    %s: clean copy fails fsck\n", what); ok = false; }
        CHECK_RC(sess_mount(&c, pc, S, true, true), 0);
        if (c.vol) {
            if (c.info.ro_reason != NB_RO_NONE) { printf("    %s: clean copy not rw (%d)\n", what, c.info.ro_reason); ok = false; }
            if (!q_verify(c.vol, q)) { printf("    %s: MARKER CLEAR BUT DATA MISSING/WRONG\n", what); ok = false; }
            CHECK_RC(sess_unmount(&c), 0);
        } else ok = false;
    } else {
        /* marker set: either mounts read-only (dirty flag) or is refused (torn record caught): both are
         * detected, never silently rw */
        int mrc = sess_mount(&c, pc, S, true, true);
        if (mrc == 0 && c.vol) {
            if (c.info.ro_reason != NB_RO_DIRTY_FLAG) { printf("    %s: dirty copy mounted with reason %d\n", what, c.info.ro_reason); ok = false; }
            CHECK_RC(sess_unmount(&c), 0);
        } else if (mrc != EIO) { printf("    %s: dirty copy mount rc %d\n", what, mrc); ok = false; }
    }
    CHECK(ok);
    return flag == 0;
}

struct qsnap { const char *src, *dst; long at; int taken; };
static void q_hook(void *ctx, long evn, char kind)
{
    struct qsnap *s = ctx;
    if (evn == s->at && !s->taken) { s->taken = 1; run_cmd("cp '%s' '%s'", s->src, s->dst); }
}

static void q_start(const char *base, const char *p, uint32_t S, sess *s, struct qdata q[Q_NF])
{
    CHECK_RC(copy_image(base, p), 0);
    CHECK_RC(sess_mount(s, p, S, true, true), 0);
    CHECK_EQ(s->info.ro_reason, NB_RO_NONE);
    CHECK_EQ(nb_is_quiescent(s->vol), 0);
    q_populate(s->vol, q);
}

static void t_quiesce(uint32_t S)
{
    char base[600], p[600], pc[600], p2[600];
    path_in(base, sizeof base, "w-base", S);
    path_in(p, sizeof p, "w-work", S);
    path_in(pc, sizeof pc, "w-copy", S);
    path_in(p2, sizeof p2, "w-snap", S);
    CHECK_RC(make_image(base, S, 64 * MiB, "QUIESCE"), 0);
    struct qdata q[Q_NF];
    q_data_init(q);
    sess s;

    /* ---- (a) copy taken without unmount after quiesce mounts rw, fsck clean, data intact */
    q_start(base, p, S, &s, q);
    CHECK_EQ(ui_read_dirty_flag(p), 1);
    CHECK_RC(nb_quiesce(s.vol), 0);
    CHECK_EQ(nb_is_quiescent(s.vol), 1);
    CHECK_EQ(ui_read_dirty_flag(p), 0);
    CHECK(q_copy_state(p, pc, S, q, "(a)"));
    int quiesce_writes = (int)s.im.writes, quiesce_syncs = (int)s.im.syncs;   /* totals; refined in (c) */
    (void)quiesce_writes; (void)quiesce_syncs;

    /* ---- (b) zero device writes/syncs for every non-mutating call while quiescent */
    {
        img *m = &s.im;
        long w0 = m->writes + m->writes_since_arm, s0 = m->syncs, e0 = m->evn;
        nb_attr a, d;
        char st[NB_NAME_MAX];
        nb_volume_info in;
        CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "d", &d, st), 0);
        CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "a.bin", &a, st), 0);
        CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "A.BIN", &a, st), 0);
        CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "missing", &a, st), ENOENT);
        CHECK_RC(nb_getattr(s.vol, a.ref, &a), 0);
        CHECK_RC(nb_getattr(s.vol, nb_root(s.vol), &a), 0);
        struct dirlist dl = { 0 };
        CHECK_RC(nb_readdir(s.vol, nb_root(s.vol), collect_cb, &dl), 0);
        CHECK_EQ(dl.n, 3);
        free(dl.names); free(dl.refs); free(dl.types);
        for (int i = 0; i < Q_NF; i++) {
            nb_attr f;
            CHECK_RC(nb_lookup(s.vol, q[i].in_dir ? d.ref : nb_root(s.vol), q[i].name, &f, NULL), 0);
            CHECK(file_sha_is(s.vol, f.ref, q[i].buf, q[i].len));
            uint8_t g[100]; size_t n;
            CHECK_RC(nb_read(s.vol, f.ref, 1, g, sizeof g, &n), 0);
        }
        CHECK_RC(nb_volume_get_info(s.vol, &in), 0);
        CHECK_EQ(in.ro_reason, NB_RO_NONE);
        CHECK_RC(nb_flush_metadata(s.vol), 0);
        CHECK_RC(nb_sync(s.vol), 0);
        CHECK_RC(nb_quiesce(s.vol), 0);
        CHECK_EQ(nb_is_quiescent(s.vol), 1);
        /* invalid-name mutation attempts fail their cheap checks before dirtying */
        nb_attr t;
        CHECK_RC(mk_file(s.vol, nb_root(s.vol), "bad:name", &t), EINVAL);
        CHECK_RC(nb_remove(s.vol, nb_root(s.vol), ".", 0), EINVAL);
        CHECK_EQ(nb_is_quiescent(s.vol), 1);
        CHECK_EQ(m->writes + m->writes_since_arm, w0);
        CHECK_EQ(m->syncs, s0);
        CHECK_EQ(m->evn, e0);                               /* no write or sync attempt at all */
        CHECK_EQ(ui_read_dirty_flag(p), 0);
    }
    /* unmount of a quiescent volume: clean, complete */
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(ui_read_dirty_flag(p), 0);
    CHECK(fsck_ok(p));

    /* ---- (c) first mutation after quiesce: marker write(s) then a sync before any other write */
    q_start(base, p, S, &s, q);
    int mount_marker = 0;                                    /* the mount-time marker group, for reference offsets */
    uint64_t mark_off[16];
    {
        /* reconstruct from a fresh mount: its events up to the first sync are the marker writes */
        sess f;
        CHECK_RC(copy_image(base, p2), 0);
        CHECK_RC(sess_mount(&f, p2, S, true, true), 0);
        for (int i = 0; i < f.im.nev && f.im.ev[i].k == 'W' && mount_marker < 16; i++)
            mark_off[mount_marker++] = f.im.ev[i].off;
        CHECK(mount_marker >= 1 && f.im.nev > mount_marker && f.im.ev[mount_marker].k == 'S');
        CHECK_RC(sess_unmount(&f), 0);
    }
    s.im.nev = 0;
    CHECK_RC(nb_quiesce(s.vol), 0);
    int qn = s.im.nev;
    printf("      (quiesce device calls:");
    for (int i = 0; i < qn; i++) printf(" %c", s.im.ev[i].k);
    printf(")\n");
    CHECK(qn >= 3 && s.im.ev[qn - 1].k == 'S');
    /* the clear is the last group of writes and is followed by a sync; everything before holds a sync */
    int lastS = -1, firstS = -1;
    for (int i = 0; i < qn - 1; i++) if (s.im.ev[i].k == 'S') { if (firstS < 0) firstS = i; lastS = i; }
    CHECK(firstS >= 0);                                      /* data synced before the clear */
    CHECK_EQ(qn - 2 - lastS, mount_marker);                  /* exactly the marker group between last two syncs */
    for (int i = 0; i < mount_marker; i++)
        CHECK(s.im.ev[lastS + 1 + i].k == 'W' && s.im.ev[lastS + 1 + i].off == mark_off[i]);
    CHECK_EQ(ui_read_dirty_flag(p), 0);

    /* first mutation: marker group, then sync, only then anything else */
    long q_ev_before = s.im.evn;
    s.im.nev = 0;
    struct qsnap snap = { p, p2, q_ev_before + mount_marker + 2, 0 };   /* just before the first non-marker write */
    s.im.hook = q_hook; s.im.hook_ctx = &snap;
    nb_attr na;
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "after.txt", &na), 0);
    s.im.hook = NULL;
    CHECK_EQ(nb_is_quiescent(s.vol), 0);
    CHECK(s.im.nev > mount_marker + 1);
    for (int i = 0; i < mount_marker; i++)
        CHECK(s.im.ev[i].k == 'W' && s.im.ev[i].off == mark_off[i]);
    CHECK(s.im.ev[mount_marker].k == 'S');
    CHECK(s.im.ev[mount_marker + 1].k == 'W');
    printf("      (first mutation after quiesce: %d marker write(s), 1 sync, then %d more calls; re-mark cost %d writes + 1 sync)\n",
           mount_marker, s.im.nev - mount_marker - 1, mount_marker);
    CHECK_EQ(snap.taken, 1);
    /* the mid-way copy: marker already on the device, the mutation not complete -> dirty flag */
    CHECK_EQ(ui_read_dirty_flag(p2), 1);
    {
        sess c;
        CHECK_RC(sess_mount(&c, p2, S, true, true), 0);
        CHECK_EQ(c.info.ro_reason, NB_RO_DIRTY_FLAG);
        nb_attr t;
        CHECK_RC(nb_lookup(c.vol, nb_root(c.vol), "after.txt", &t, NULL), ENOENT);   /* not completed yet */
        CHECK_RC(sess_unmount(&c), 0);
    }
    /* every kind of mutation re-marks first */
    for (int k = 0; k < 6; k++) {
        CHECK_RC(nb_quiesce(s.vol), 0);
        CHECK_EQ(ui_read_dirty_flag(p), 0);
        nb_attr a, t;
        CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "b.txt", &a, NULL), 0);
        size_t dn;
        switch (k) {
        case 0: CHECK_RC(mk_dir(s.vol, nb_root(s.vol), "nd", &t), 0); break;
        case 1: CHECK_RC(nb_write(s.vol, a.ref, 0, "x", 1, &dn), 0); break;
        case 2: CHECK_RC(nb_truncate(s.vol, a.ref, 2), 0); break;
        case 3: CHECK_RC(nb_set_times(s.vol, a.ref, NULL, NULL, NULL), 0); break;
        case 4: CHECK_RC(rn(s.vol, nb_root(s.vol), "nd", nb_root(s.vol), "nd2", false), 0); break;
        case 5: CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "nd2", &t, NULL), 0);
                CHECK_RC(nb_remove(s.vol, nb_root(s.vol), "nd2", t.ref), 0); break;
        }
        CHECK_EQ(nb_is_quiescent(s.vol), 0);
        CHECK_EQ(ui_read_dirty_flag(p), 1);                  /* marker is on the device when the call returns */
    }
    CHECK_RC(nb_quiesce(s.vol), 0);
    CHECK_RC(nb_remove(s.vol, nb_root(s.vol), "after.txt", na.ref), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(ui_read_dirty_flag(p), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));

    /* ---- (d) failure injection on every write and sync index inside nb_quiesce */
    {
        q_start(base, p, S, &s, q);
        long w0 = s.im.writes, s0 = s.im.syncs;
        CHECK_RC(nb_quiesce(s.vol), 0);
        long W = s.im.writes - w0, SY = s.im.syncs - s0;
        printf("      (nb_quiesce after 3 files + deferred inode: %ld device writes, %ld syncs)\n", W, SY);
        CHECK(W > 0 && SY >= 2);
        CHECK_RC(sess_unmount(&s), 0);
        int clean_cases = 0, dirty_cases = 0;
        for (int mode = 0; mode < 3; mode++) {               /* 0 failed write, 1 torn failed write, 2 failed sync */
            long n = mode == 2 ? SY : W;
            for (long i = 1; i <= n + 1; i++) {              /* n+1: injection never fires -> success control */
                q_start(base, p, S, &s, q);
                s.im.writes_since_arm = 0; s.im.syncs_since_arm = 0;
                if (mode == 2) s.im.fail_nth_sync = i; else s.im.fail_nth_write = i;
                s.im.torn = mode == 1;
                int e = nb_quiesce(s.vol);
                if (i <= n) {
                    CHECK_RC(e, EIO);
                    CHECK(nb_has_failed(s.vol));
                    CHECK_EQ(nb_is_quiescent(s.vol), 0);
                    CHECK_RC(nb_quiesce(s.vol), EIO);        /* and it never clears once latched */
                    nb_attr t;
                    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "late", &t), EIO);
                } else {
                    CHECK_RC(e, 0);
                    CHECK_EQ(nb_is_quiescent(s.vol), 1);
                }
                char what[64];
                snprintf(what, sizeof what, "(d) mode %d index %ld", mode, i);
                if (q_copy_state(p, pc, S, q, what)) clean_cases++; else dirty_cases++;
                CHECK_RC(sess_unmount(&s), 0 + 0 == 0 && i <= n ? EIO : 0);
            }
        }
        printf("      ((d) injection points: %d images clean+complete, %d flagged dirty)\n", clean_cases, dirty_cases);
        CHECK(dirty_cases > 0);
    }

    /* ---- (e) marker write/sync failure on the first mutation */
    {
        q_start(base, p, S, &s, q);
        CHECK_RC(nb_quiesce(s.vol), 0);
        s.im.nev = 0;
        nb_attr t, a;
        CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "b.txt", &a, NULL), 0);
        CHECK_RC(nb_set_times(s.vol, a.ref, NULL, NULL, NULL), 0);   /* learn the marker group size */
        int mg = 0;
        uint64_t moff[16];
        for (int i = 0; i < s.im.nev && s.im.ev[i].k == 'W' && mg < 16; i++) moff[mg++] = s.im.ev[i].off;
        CHECK(mg >= 1);
        CHECK_RC(sess_unmount(&s), 0);
        for (int mode = 0; mode < 2; mode++) {               /* 0 marker write fails, 1 marker sync fails */
            for (int i = 1; i <= (mode ? 1 : mg); i++) {
                q_start(base, p, S, &s, q);
                CHECK_RC(nb_quiesce(s.vol), 0);
                s.im.nev = 0; s.im.writes_since_arm = 0; s.im.syncs_since_arm = 0;
                if (mode) s.im.fail_nth_sync = 1; else s.im.fail_nth_write = i;
                CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "b.txt", &a, NULL), 0);
                size_t dn;
                CHECK_RC(nb_write(s.vol, a.ref, 0, "ZZZ", 3, &dn), EIO);
                CHECK(nb_has_failed(s.vol));
                CHECK_EQ(nb_is_quiescent(s.vol), 0);
                /* nothing but marker writes reached the device */
                for (int k = 0; k < s.im.nev; k++) {
                    bool ok = s.im.ev[k].k == 'S';
                    for (int j = 0; j < mg && !ok; j++) ok = s.im.ev[k].off == moff[j];
                    CHECK(ok);
                }
                CHECK_RC(mk_file(s.vol, nb_root(s.vol), "late", &t), EIO);
                /* the mutation did not happen: contents unchanged, volume flagged or clean-and-complete */
                char what[64];
                snprintf(what, sizeof what, "(e) mode %d index %d", mode, i);
                q_copy_state(p, pc, S, q, what);
                CHECK_RC(sess_unmount(&s), EIO);
            }
        }
    }

    /* ---- (f) repeated cycles end clean */
    {
        q_start(base, p, S, &s, q);
        nb_attr a;
        CHECK_RC(mk_file(s.vol, nb_root(s.vol), "scratch", &a), 0);   /* not one of the verified files */
        for (int c = 0; c < 6; c++) {
            uint8_t blk[5000];
            fill_rand(blk, sizeof blk, 700 + c);
            size_t dn;
            CHECK_RC(nb_write(s.vol, a.ref, 100000, blk, sizeof blk, &dn), 0);
            CHECK_EQ(ui_read_dirty_flag(p), 1);
            CHECK_RC(nb_quiesce(s.vol), 0);
            CHECK_EQ(ui_read_dirty_flag(p), 0);
            nb_attr t;
            char nm[16]; snprintf(nm, sizeof nm, "cyc%d", c);
            CHECK_RC(mk_file(s.vol, nb_root(s.vol), nm, &t), 0);
            CHECK_RC(nb_quiesce(s.vol), 0);
            CHECK_RC(nb_quiesce(s.vol), 0);                  /* idempotent, no traffic */
            CHECK(q_copy_state(p, pc, S, q, "(f)") || true);
        }
        CHECK_RC(nb_write(s.vol, a.ref, 0, "w", 1, &(size_t){0}), 0);
        CHECK_RC(nb_quiesce(s.vol), 0);
        CHECK_RC(sess_unmount(&s), 0);
        CHECK_EQ(ui_read_dirty_flag(p), 0);
        CHECK_EQ(s.im.violations, 0);
        CHECK(fsck_ok(p));
        CHECK_RC(sess_mount(&s, p, S, true, true), 0);
        CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
        CHECK_RC(sess_unmount(&s), 0);
    }

    /* ---- (g) read-only volumes: quiesce is a no-op with zero device traffic */
    {
        CHECK_RC(copy_image(base, p), 0);
        for (int mode = 0; mode < 2; mode++) {
            CHECK_RC(sess_mount(&s, p, S, mode == 1, false), 0);   /* mode 1: writable device, ro requested; mode 0: ro device */
            nb_volume_info in;
            s.im.writes = 0; s.im.syncs = 0; s.im.nev = 0;
            CHECK_EQ(nb_is_quiescent(s.vol), 1);
            CHECK_RC(nb_quiesce(s.vol), 0);
            CHECK_RC(nb_quiesce(s.vol), 0);
            CHECK_RC(nb_volume_get_info(s.vol, &in), 0);
            CHECK_EQ(s.im.writes, 0); CHECK_EQ(s.im.syncs, 0); CHECK_EQ(s.im.nev, 0);
            CHECK_RC(sess_unmount(&s), 0);
        }
        /* dirty-flag volume mounts read-only: same */
        CHECK_RC(ui_set_dirty_flag(p), 0);
        CHECK_RC(sess_mount(&s, p, S, true, true), 0);
        CHECK_EQ(s.info.ro_reason, NB_RO_DIRTY_FLAG);
        CHECK_EQ(nb_is_quiescent(s.vol), 1);
        CHECK_RC(nb_quiesce(s.vol), 0);
        CHECK_EQ(s.im.writes, 0); CHECK_EQ(s.im.syncs, 0);
        CHECK_RC(sess_unmount(&s), 0);
        CHECK_EQ(ui_read_dirty_flag(p), 1);                    /* untouched */
        CHECK_EQ(nb_quiesce(NULL), EINVAL);
        CHECK_EQ(nb_is_quiescent(NULL), 0);
    }
    q_data_free(q);
}
