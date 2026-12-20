/* Scenarios n..q (case variants, hard links, in-use marker, hibernation check
 * failure), included by scenarios3.inc. SPDX-License-Identifier: GPL-2.0-or-later */

static void lk_check(nb_volume *v, nb_ref dir, const char *name, nb_ref want, const char *want_stored)
{
    nb_attr a;
    char st[NB_NAME_MAX];
    memset(st, 'x', sizeof st);
    CHECK_RC(nb_lookup(v, dir, name, &a, st), 0);
    CHECK_EQ(a.ref, want);
    CHECK(strcmp(st, want_stored) == 0);
}

/* ======================================================================= */
/* n. case-variant names ("a" and "A" side by side, made by Linux / WSL)     */
/* ======================================================================= */

static void t_casevariants(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "n-casevar", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "CASEVAR"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_attr sub;
    CHECK_RC(mk_dir(s.vol, nb_root(s.vol), "sub", &sub), 0);
    CHECK_RC(sess_unmount(&s), 0);
    /* the bridge refuses colliding creates: build the pairs with libntfs-3g */
    CHECK_RC(ui_create(p, "/", "a", 0), 0);
    CHECK_RC(ui_create(p, "/", "A", 0), 0);
    CHECK_RC(ui_create(p, "/sub", "bc", 0), 0);
    CHECK_RC(ui_create(p, "/sub", "BC", 0), 0);
    CHECK_RC(ui_create(p, "/", "dd", 1), 0);
    CHECK_RC(ui_create(p, "/", "DD", 1), 0);

    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    struct dirlist d;
    CHECK_RC(collect(v, root, &d), 0);
    CHECK(dir_has(&d, "a") && dir_has(&d, "A") && dir_has(&d, "dd") && dir_has(&d, "DD") && dir_has(&d, "sub"));
    CHECK_EQ(d.n, 5);
    nb_ref ra = 0, rA = 0;
    for (size_t i = 0; i < d.n; i++) {
        if (!strcmp(d.names[i], "a")) ra = d.refs[i];
        if (!strcmp(d.names[i], "A")) rA = d.refs[i];
    }
    dirlist_free(&d);
    CHECK(ra && rA && ra != rA);
    lk_check(v, root, "a", ra, "a");
    lk_check(v, root, "A", rA, "A");

    /* distinct contents, written and read back through the right names */
    size_t done;
    CHECK_RC(nb_write(v, ra, 0, "lower-a", 7, &done), 0);
    CHECK_RC(nb_write(v, rA, 0, "UPPER-A-longer", 14, &done), 0);
    CHECK(file_sha_is(v, ra, "lower-a", 7));
    CHECK(file_sha_is(v, rA, "UPPER-A-longer", 14));

    /* creating any case variant that already exists is EEXIST */
    nb_attr x;
    CHECK_RC(mk_file(v, root, "a", &x), EEXIST);
    CHECK_RC(mk_file(v, root, "A", &x), EEXIST);
    CHECK_RC(mk_dir(v, root, "Dd", &x), EEXIST);       /* third variant of a pair */
    nb_ref rsub = sub.ref;
    CHECK_RC(mk_file(v, rsub, "Bc", &x), EEXIST);
    CHECK_RC(mk_file(v, rsub, "bC", &x), EEXIST);

    /* sub: bc / BC */
    nb_ref rbc = must_lookup(v, rsub, "bc"), rBC = must_lookup(v, rsub, "BC");
    CHECK(rbc != rBC);
    lk_check(v, rsub, "bc", rbc, "bc");
    lk_check(v, rsub, "BC", rBC, "BC");
    CHECK_RC(nb_write(v, rbc, 0, "small-bc", 8, &done), 0);
    CHECK_RC(nb_write(v, rBC, 0, "CAPS-BC", 7, &done), 0);
    /* a spelling that matches neither exactly still resolves (to one of them) */
    nb_attr y; char st[NB_NAME_MAX];
    CHECK_RC(nb_lookup(v, rsub, "Bc", &y, st), 0);
    CHECK(y.ref == rbc || y.ref == rBC);
    CHECK(!strcmp(st, "bc") || !strcmp(st, "BC"));

    /* replace onto "bc" while "BC" exists: acts on "bc", leaves "BC" alone */
    nb_ref rx;
    put_file(v, rsub, "x", "xcontent", 8, &rx);
    CHECK_RC(rn(v, rsub, "x", rsub, "bc", false), EEXIST);
    CHECK_RC(rn(v, rsub, "x", rsub, "bc", true), 0);
    lk_check(v, rsub, "bc", rx, "bc");
    lk_check(v, rsub, "BC", rBC, "BC");
    CHECK(file_sha_is(v, rx, "xcontent", 8));
    CHECK(file_sha_is(v, rBC, "CAPS-BC", 7));
    CHECK_GONE(nb_getattr(v, rbc, &x));

    /* removing "a" leaves "A" intact; a wrong ref is refused */
    CHECK_RC(nb_remove(v, root, "a", rA), ESTALE);
    CHECK_RC(nb_remove(v, root, "A", ra), ESTALE);
    CHECK_RC(nb_remove(v, root, "a", ra), 0);
    CHECK_GONE(nb_getattr(v, ra, &x));
    lk_check(v, root, "A", rA, "A");
    CHECK(file_sha_is(v, rA, "UPPER-A-longer", 14));
    /* with "a" gone, "a" resolves case-insensitively to "A" (stored spelling returned) */
    lk_check(v, root, "a", rA, "A");

    /* rename of one does not touch the other */
    nb_ref rdd = must_lookup(v, root, "dd"), rDD = must_lookup(v, root, "DD");
    CHECK(rdd != rDD);
    CHECK_RC(rn(v, root, "DD", root, "moved", false), 0);
    lk_check(v, root, "dd", rdd, "dd");
    lk_check(v, root, "moved", rDD, "moved");
    CHECK_RC(rn(v, root, "dd", root, "DD", false), 0);       /* case-only: dd -> DD (now free) */
    lk_check(v, root, "DD", rdd, "DD");
    CHECK_RC(nb_remove(v, rsub, "BC", rBC), 0);
    lk_check(v, rsub, "bc", rx, "bc");
    CHECK(file_sha_is(v, rx, "xcontent", 8));

    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    /* persisted */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    lk_check(s.vol, nb_root(s.vol), "A", rA, "A");
    CHECK(file_sha_is(s.vol, rA, "UPPER-A-longer", 14));
    CHECK_RC(sess_unmount(&s), 0);
}

/* ======================================================================= */
/* o. hard links                                                             */
/* ======================================================================= */

static void t_hardlinks(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "o-hardlink", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "HLINK"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_ref root = nb_root(s.vol);
    nb_attr dd;
    CHECK_RC(mk_dir(s.vol, root, "d", &dd), 0);
    put_file(s.vol, root, "f1", "linked-data", 11, NULL);
    put_file(s.vol, root, "h1", "other-data", 10, NULL);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_RC(ui_link(p, "/f1", "/", "f2"), 0);
    CHECK_RC(ui_link(p, "/h1", "/d", "h2"), 0);

    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    root = nb_root(v);
    nb_attr a, b;
    struct dirlist dl;
    CHECK_RC(collect(v, root, &dl), 0);
    CHECK(dir_has(&dl, "f1") && dir_has(&dl, "f2") && dir_has(&dl, "h1") && dir_has(&dl, "d"));
    dirlist_free(&dl);
    CHECK_RC(nb_lookup(v, root, "f1", &a, NULL), 0);
    CHECK_RC(nb_lookup(v, root, "f2", &b, NULL), 0);
    CHECK_EQ(a.ref, b.ref);
    CHECK_EQ(a.nlink, 2);
    nb_ref f = a.ref;
    nb_ref d = dd.ref;
    nb_ref h = must_lookup(v, root, "h1");
    CHECK_EQ(must_lookup(v, d, "h2"), h);

    /* rename between two names of the same file: no-op returning 0 (E3) */
    CHECK_RC(rn(v, root, "f1", root, "f2", false), 0);
    CHECK_RC(rn(v, root, "f1", root, "f2", true), 0);
    CHECK_RC(rn(v, root, "f1", root, "F2", true), 0);       /* not a case-only rename of f1 */
    CHECK_RC(rn(v, root, "f2", root, "f1", false), 0);
    CHECK_RC(rn(v, root, "h1", d, "h2", true), 0);          /* links in two directories */
    CHECK_RC(rn(v, d, "h2", root, "h1", false), 0);
    CHECK_RC(collect(v, root, &dl), 0);
    CHECK(dir_has(&dl, "f1") && dir_has(&dl, "f2") && !dir_has(&dl, "F2") && dir_has(&dl, "h1"));
    for (size_t i = 0; i < dl.n; i++) CHECK(strncmp(dl.names[i], ".nbtmp", 6));
    dirlist_free(&dl);
    lk_check(v, d, "h2", h, "h2");
    CHECK_RC(nb_getattr(v, f, &a), 0);
    CHECK_EQ(a.nlink, 2);
    CHECK(file_sha_is(v, f, "linked-data", 11));

    /* wrong src_ref gives ESTALE (E2) and changes nothing */
    CHECK_RC(nb_rename(v, root, "f1", h, root, "zz", false), ESTALE);          /* another file's ref */
    CHECK_RC(nb_rename(v, root, "f1", f ^ (1ull << 48), root, "zz", false), ESTALE);
    CHECK_RC(nb_rename(v, root, "f1", f, root, "zz", false), 0);               /* the right ref works */
    CHECK_RC(nb_rename(v, root, "zz", f ^ (1ull << 48), root, "f1", false), ESTALE);
    CHECK_RC(nb_rename(v, root, "zz", f, root, "f1", false), 0);

    /* removing one link keeps the data reachable through the other */
    CHECK_RC(nb_remove(v, root, "f1", f), 0);
    CHECK_RC(nb_lookup(v, root, "f1", &a, NULL), ENOENT);
    CHECK_RC(nb_lookup(v, root, "f2", &a, NULL), 0);
    CHECK_EQ(a.ref, f);
    CHECK_EQ(a.nlink, 1);
    CHECK(file_sha_is(v, f, "linked-data", 11));
    /* a case-only rename of the last link still works */
    CHECK_RC(rn(v, root, "f2", root, "F2", false), 0);
    lk_check(v, root, "f2", f, "F2");
    CHECK(file_sha_is(v, f, "linked-data", 11));
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
}

/* ======================================================================= */
/* p. in-use marker (volume dirty flag while mounted read/write)             */
/* ======================================================================= */

static void t_inuse(uint32_t S)
{
    char p[600], p2[600], p3[600];
    path_in(p, sizeof p, "p-inuse", S);
    path_in(p2, sizeof p2, "p-inuse-crash", S);
    path_in(p3, sizeof p3, "p-inuse-dead", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "INUSE"), 0);
    CHECK_EQ(ui_read_dirty_flag(p), 0);

    /* read-only mounts never set it */
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    CHECK_EQ(ui_read_dirty_flag(p), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);

    /* read/write: set on disk before any other change, reported as NONE, and clear after unmount */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    CHECK_EQ(ui_read_dirty_flag(p), 1);
    CHECK(s.im.writes > 0 && s.im.syncs > 0);               /* written and synced before mount returned */
    nb_volume_info in;
    CHECK_RC(nb_volume_get_info(s.vol, &in), 0);
    CHECK_EQ(in.ro_reason, NB_RO_NONE);
    nb_ref ref;
    put_file(s.vol, nb_root(s.vol), "data.txt", KEEP_DATA, sizeof KEEP_DATA, &ref);
    static uint8_t big[100000];
    fill_rand(big, sizeof big, 4242);
    put_file(s.vol, nb_root(s.vol), "big.bin", big, sizeof big, NULL);
    CHECK_RC(nb_sync(s.vol), 0);
    CHECK_EQ(ui_read_dirty_flag(p), 1);                     /* still in use after nb_sync */

    /* crash simulation: the image as it is while mounted */
    CHECK_RC(copy_image(p, p2), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(ui_read_dirty_flag(p), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    /* a remount after a clean unmount is read/write again, repeatedly */
    for (int i = 0; i < 3; i++) {
        CHECK_RC(sess_mount(&s, p, S, true, true), 0);
        CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
        CHECK_RC(sess_unmount(&s), 0);
        CHECK_EQ(ui_read_dirty_flag(p), 0);
    }

    /* the crashed copy: read-only, reason DIRTY_FLAG, zero writes, data readable */
    CHECK_EQ(ui_read_dirty_flag(p2), 1);
    unsigned char d0[32], d1[32];
    CHECK_EQ(ui_file_digest(p2, d0), 0);
    CHECK_RC(sess_mount(&s, p2, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_DIRTY_FLAG);
    nb_attr a, b;
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "data.txt", &a, NULL), 0);
    CHECK(file_sha_is(s.vol, a.ref, KEEP_DATA, sizeof KEEP_DATA));
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "new", &b), EROFS);
    CHECK_RC(nb_sync(s.vol), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);
    CHECK_EQ(s.im.syncs, 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK_EQ(ui_file_digest(p2, d1), 0);
    CHECK(!memcmp(d0, d1, 32));                              /* read-only: the flag is NOT cleared */
    CHECK_EQ(ui_read_dirty_flag(p2), 1);

    /* a device failure: unmount reports it and leaves the flag set */
    CHECK_RC(copy_image(p, p3), 0);
    CHECK_RC(sess_mount(&s, p3, S, true, true), 0);
    CHECK_EQ(ui_read_dirty_flag(p3), 1);
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "big.bin", &a, NULL), 0);
    s.im.dead = true;                                        /* unplugged */
    size_t done;
    CHECK_RC(nb_read(s.vol, a.ref, 50000, big, 4096, &done), EIO);   /* a READ failure ... */
    CHECK(nb_has_failed(s.vol));                             /* ... latches (E5) */
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "g", &b), EIO);
    CHECK_RC(sess_unmount(&s), EIO);
    s.im.dead = false;
    CHECK_EQ(ui_read_dirty_flag(p3), 1);
    CHECK_RC(sess_mount(&s, p3, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_DIRTY_FLAG);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);

    /* the same with a failing sync at unmount: flag stays set */
    CHECK_RC(copy_image(p, p3), 0);
    CHECK_RC(sess_mount(&s, p3, S, true, true), 0);
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "f", &a), 0);
    s.im.fail_sync = true;
    CHECK_RC(sess_unmount(&s), EIO);
    s.im.fail_sync = false;
    CHECK_EQ(ui_read_dirty_flag(p3), 1);

    /* setting the marker fails: the volume comes up read-only, nothing modified */
    CHECK_RC(copy_image(p, p3), 0);
    unsigned char e0[32], e1[32];
    CHECK_EQ(ui_file_digest(p3, e0), 0);
    CHECK_RC(img_open(&s.im, p3, S, true), 0);
    s.vol = NULL;
    s.im.fail_nth_write = 1;
    nb_device dev = img_dev(&s.im);
    CHECK_RC(nb_mount(&dev, true, &s.vol, &s.info), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_DIRTY_FLAG);
    CHECK(!nb_has_failed(s.vol));
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "new", &b), EROFS);
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "data.txt", &a, NULL), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);
    CHECK_EQ(ui_file_digest(p3, e1), 0);
    CHECK(!memcmp(e0, e1, 32));
}

/* ======================================================================= */
/* q. hibernation check that itself fails                                    */
/* ======================================================================= */

static void t_hibcheck(uint32_t S)
{
    char base[600], p[600];
    path_in(base, sizeof base, "q-base", S);
    make_unsafe_base(base, S);
    path_in(p, sizeof p, "q-case", S);
    CHECK_RC(copy_image(base, p), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_attr d;
    CHECK_RC(mk_dir(s.vol, nb_root(s.vol), "hiberfil.sys", &d), 0);   /* a directory: no data stream */
    CHECK_RC(sess_unmount(&s), 0);
    check_unsafe(p, S, true, NB_RO_HIBERNATED, "hiberfil.sys is a directory");
    check_unsafe(p, S, false, NB_RO_REQUESTED, "same, read-only requested");
}

/* ======================================================================= */
/* r. a failed rename leaves the source name resolving                       */
/* ======================================================================= */

static void t_rename_fail(uint32_t S)
{
    char base[600], p[600];
    path_in(base, sizeof base, "r-base", S);
    path_in(p, sizeof p, "r-case", S);
    CHECK_RC(make_image(base, S, 64 * MiB, "RENFAIL"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, base, S, true, true), 0);
    nb_ref root = nb_root(s.vol);
    nb_attr dd;
    CHECK_RC(mk_dir(s.vol, root, "dir", &dd), 0);
    put_file(s.vol, root, "src", "source-contents", 15, NULL);
    put_file(s.vol, root, "dst", "old-target", 10, NULL);
    CHECK_RC(sess_unmount(&s), 0);

    int failed_runs = 0, ok_runs = 0, gone_src = 0;
    for (int variant = 0; variant < 3; variant++) {
        for (long N = 1; N <= 30; N++) {
            CHECK_RC(copy_image(base, p), 0);
            CHECK_RC(sess_mount(&s, p, S, true, true), 0);
            nb_volume *v = s.vol;
            root = nb_root(v);
            nb_ref src = must_lookup(v, root, "src"), dst = must_lookup(v, root, "dst");
            nb_ref dir = must_lookup(v, root, "dir");
            s.im.writes_since_arm = 0;
            s.im.fail_nth_write = N;
            int e;
            if (variant == 0) e = nb_rename(v, root, "src", src, root, "renamed", false);
            else if (variant == 1) e = nb_rename(v, root, "src", src, dir, "moved", false);
            else e = nb_rename(v, root, "src", src, root, "dst", true);
            if (e == 0) {
                ok_runs++;
                /* only a replace may succeed with a latched failure (E4: the
                 * move completed, only the temporary name's removal failed) */
                if (variant != 2) CHECK(!nb_has_failed(v));
            } else {
                failed_runs++;
                CHECK_RC(e, EIO);
                CHECK(nb_has_failed(v));
                /* the source name still resolves to the same file with its data */
                nb_attr a;
                char st[NB_NAME_MAX];
                int le = nb_lookup(v, root, "src", &a, st);
                if (le == 0) {
                    CHECK_EQ(a.ref, src);
                    CHECK(!strcmp(st, "src"));
                } else {
                    /* The failure hit the very step that removes the source
                     * name (the new name was already linked): the file must
                     * then be reachable under the new name. Not every failure
                     * point can keep the source name (nothing can be written
                     * after the failure, so no rollback is possible). */
                    nb_attr n2;
                    int ne = variant == 1 ? nb_lookup(v, dir, "moved", &n2, NULL)
                           : nb_lookup(v, root, variant == 0 ? "renamed" : "dst", &n2, NULL);
                    CHECK_RC(le, ENOENT);
                    CHECK_RC(ne, 0);
                    CHECK(ne || n2.ref == src);
                    gone_src++;
                }
                CHECK(file_sha_is(v, src, "source-contents", 15));   /* never a lost file */
                if (variant == 2) {         /* the replaced target must still exist (maybe as a .nbtmp name) */
                    nb_attr t;
                    CHECK_RC(nb_getattr(v, dst, &t), 0);
                }
            }
            sess_unmount(&s);
            CHECK_EQ(s.im.violations, 0);
        }
    }
    printf("      (rename failure points: %d failed (%d of them past the source-name removal), %d completed)\n",
           failed_runs, gone_src, ok_runs);
    CHECK(failed_runs > 10);
}
