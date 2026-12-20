/* Scenarios d..m, included by test_engine.c. SPDX-License-Identifier: GPL-2.0-or-later */

/* A reference to a deleted/reused record must fail with ESTALE (reused) or ENOENT (free). */
#define CHECK_GONE(call) do { int _r = (call); g_checks++; \
    if (_r != ESTALE && _r != ENOENT) { g_fails++; printf("    FAIL %s:%d: %s -> %d (%s), want ESTALE/ENOENT\n", \
    __FILE__, __LINE__, #call, _r, strerror(_r)); } } while (0)

static nb_ref must_lookup(nb_volume *v, nb_ref dir, const char *name)
{
    nb_attr a;
    int e = nb_lookup(v, dir, name, &a, NULL);
    CHECK_RC(e, 0);
    return e ? 0 : a.ref;
}

static int collect(nb_volume *v, nb_ref dir, struct dirlist *d)
{
    memset(d, 0, sizeof *d);
    return nb_readdir(v, dir, collect_cb, d);
}

static void dirlist_free(struct dirlist *d)
{
    free(d->names); free(d->refs); free(d->types);
    memset(d, 0, sizeof *d);
}

static bool dir_has(struct dirlist *d, const char *name)
{
    for (size_t i = 0; i < d->n; i++)
        if (!strcmp(d->names[i], name)) return true;
    return false;
}

static int cmp_str(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* ======================================================================= */
/* d1. names                                                                 */
/* ======================================================================= */

static void t_names(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "d1-names", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "NAMES"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);

    char ascii255[256], cjk255[255 * 3 + 1], emoji255[127 * 4 + 2], ascii256[257], emoji256[128 * 4 + 1];
    memset(ascii255, 'a', 255); ascii255[255] = 0;
    memset(ascii256, 'b', 256); ascii256[256] = 0;
    for (int i = 0; i < 255; i++) memcpy(cjk255 + 3 * i, "\xE3\x81\x82", 3);
    cjk255[255 * 3] = 0;
    for (int i = 0; i < 127; i++) memcpy(emoji255 + 4 * i, "\xF0\x9F\x98\x80", 4);
    emoji255[127 * 4] = 'x'; emoji255[127 * 4 + 1] = 0;
    for (int i = 0; i < 128; i++) memcpy(emoji256 + 4 * i, "\xF0\x9F\x98\x80", 4);
    emoji256[128 * 4] = 0;

    const char *good[] = {
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E.txt", "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE4\xBB\xB6",
        "\xED\x95\x9C\xEA\xB8\x80", "emoji-\xF0\x9F\x98\x80\xF0\x9F\x8E\x89.txt",
        "caf\xC3\xA9",                       /* NFC */
        "cafe\xCC\x81",                      /* NFD: a different name */
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9",   /* ZWJ sequence */
        "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9",
        "a b", " leading", ".hidden", "name.with.dots", "~tilde", "CONSOLE", "COM0", "COMA", "lpt10",
        "\xCE\xB1 \xCE\xB2 \xCE\xB3", ascii255, cjk255, emoji255,
    };
    size_t ngood = sizeof good / sizeof good[0];
    nb_ref refs[64];
    for (size_t i = 0; i < ngood; i++) {
        nb_attr a, b;
        CHECK_RC(mk_file(v, root, good[i], &a), 0);
        refs[i] = a.ref;
        CHECK_RC(nb_lookup(v, root, good[i], &b, NULL), 0);
        CHECK_EQ(b.ref, a.ref);
        CHECK_EQ(b.type, NB_FILE);
        size_t done;
        char payload[32];
        snprintf(payload, sizeof payload, "payload-%zu", i);
        CHECK_RC(nb_write(v, a.ref, 0, payload, strlen(payload), &done), 0);
    }
    /* NFC and NFD are two distinct names and two distinct files */
    CHECK(refs[4] != refs[5]);
    nb_attr dd;
    CHECK_RC(mk_dir(v, root, "\xE6\x97\xA5\xE6\x9C\xAC-dir", &dd), 0);
    CHECK_EQ(dd.type, NB_DIR);
    nb_attr inner;
    CHECK_RC(mk_file(v, dd.ref, "\xF0\x9F\x93\x81-inner", &inner), 0);

    /* too long */
    nb_attr x;
    CHECK_RC(mk_file(v, root, ascii256, &x), ENAMETOOLONG);
    CHECK_RC(mk_file(v, root, emoji256, &x), ENAMETOOLONG);
    CHECK_RC(nb_lookup(v, root, ascii256, &x, NULL), ENAMETOOLONG);
    CHECK_RC(rn(v, root, good[8], root, ascii256, true), ENAMETOOLONG);
    char huge[5000]; memset(huge, 'h', sizeof huge - 1); huge[sizeof huge - 1] = 0;
    CHECK_RC(mk_file(v, root, huge, &x), ENAMETOOLONG);
    /* forbidden by Windows */
    const char *forbidden[] = {
        "CON", "con", "Con.txt", "PRN", "aux", "AUX.log", "NUL", "nul.x", "COM1", "com9.txt", "LPT1", "lpt9",
        "a<b", "a>b", "a:b", "a\"b", "a|b", "a?b", "a*b", "a\\b", "a/b", "abc.", "abc ", "a\x01" "b", "a\x1f" "b",
        ".", "..", "x\x7f" "y" /* DEL is allowed by NTFS; see below */,
    };
    for (size_t i = 0; i < sizeof forbidden / sizeof forbidden[0]; i++) {
        if (!strcmp(forbidden[i], "x\x7f" "y")) continue;
        CHECK_RC(mk_file(v, root, forbidden[i], &x), EINVAL);
        CHECK_RC(mk_dir(v, root, forbidden[i], &x), EINVAL);
        CHECK_RC(rn(v, root, good[8], root, forbidden[i], true), EINVAL);
    }
    CHECK_RC(mk_file(v, root, "", &x), EINVAL);
    CHECK_RC(mk_file(v, root, NULL, &x), EINVAL);
    /* invalid UTF-8 */
    const char *badutf[] = { "\xff", "a\xc0\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe3\x81", "\x80",
                             "ok\xc3", "\xf8\x88\x80\x80\x80", "\xc1\xbf", "\xe0\x80\x80", "\xf0\x80\x80\x80" };
    for (size_t i = 0; i < sizeof badutf / sizeof badutf[0]; i++) {
        CHECK_RC(mk_file(v, root, badutf[i], &x), EILSEQ);
        CHECK_RC(nb_lookup(v, root, badutf[i], &x, NULL), EILSEQ);
        CHECK_RC(nb_remove(v, root, badutf[i], refs[0]), EILSEQ);
        CHECK_RC(rn(v, root, badutf[i], root, "zzz", false), EILSEQ);
        CHECK_RC(rn(v, root, good[8], root, badutf[i], false), EILSEQ);
    }
    CHECK_RC(nb_lookup(v, root, ".", &x, NULL), ENOENT);
    CHECK_RC(nb_lookup(v, root, "..", &x, NULL), ENOENT);
    CHECK_RC(nb_lookup(v, root, "", &x, NULL), EINVAL);
    CHECK_RC(mk_file(v, root, good[0], &x), EEXIST);
    CHECK_RC(mk_file(v, refs[0], "inside-a-file", &x), ENOTDIR);
    CHECK_RC(nb_readdir(v, refs[0], collect_cb, NULL), ENOTDIR);

    /* readdir returns the names byte for byte, with the right types */
    struct dirlist d;
    CHECK_RC(collect(v, root, &d), 0);
    CHECK_EQ(d.n, ngood + 1);
    for (size_t i = 0; i < ngood; i++) CHECK(dir_has(&d, good[i]) || strlen(good[i]) > 255);
    for (size_t i = 0; i < d.n; i++) {
        CHECK(strcmp(d.names[i], ".") && strcmp(d.names[i], "..") && d.names[i][0] != '$' + 0 * 1);
        CHECK(d.types[i] == NB_FILE || d.types[i] == NB_DIR);
    }
    dirlist_free(&d);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));

    /* after a remount: exact names, exact payloads, NFC != NFD */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    root = nb_root(s.vol);
    CHECK_RC(collect(s.vol, root, &d), 0);
    CHECK_EQ(d.n, ngood + 1);
    char (*raw)[800] = d.names;
    (void)raw;
    for (size_t i = 0; i < ngood; i++) {
        bool found = false;
        for (size_t j = 0; j < d.n; j++)
            if (!memcmp(d.names[j], good[i], strlen(good[i]) + 1)) { found = true; CHECK_EQ(d.refs[j], refs[i]); }
        CHECK(found);
        uint8_t *got; size_t n;
        CHECK_RC(read_all(s.vol, refs[i], &got, &n), 0);
        char want[32];
        snprintf(want, sizeof want, "payload-%zu", i);
        CHECK(n == strlen(want) && !memcmp(got, want, n));
        free(got);
    }
    nb_attr y;
    CHECK_RC(nb_lookup(s.vol, root, "\xE6\x97\xA5\xE6\x9C\xAC-dir", &y, NULL), 0);
    CHECK_RC(nb_lookup(s.vol, y.ref, "\xF0\x9F\x93\x81-inner", &y, NULL), 0);
    dirlist_free(&d);
    CHECK_RC(sess_unmount(&s), 0);
}

/* ======================================================================= */
/* d2. case handling                                                         */
/* ======================================================================= */

static void t_case(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "d2-case", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "CASE"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_attr a, b;
    CHECK_RC(mk_file(v, root, "Hello.TXT", &a), 0);
    size_t done;
    CHECK_RC(nb_write(v, a.ref, 0, "data", 4, &done), 0);
    const char *same[] = { "hello.txt", "HELLO.TXT", "hElLo.tXt", "Hello.TXT" };
    for (size_t i = 0; i < 4; i++) {
        CHECK_RC(nb_lookup(v, root, same[i], &b, NULL), 0);
        CHECK_EQ(b.ref, a.ref);
    }
    for (size_t i = 0; i < 3; i++) CHECK_RC(mk_file(v, root, same[i], &b), EEXIST);
    CHECK_RC(mk_dir(v, root, "HELLO.txt", &b), EEXIST);
    /* non-ASCII case folding through $UpCase */
    CHECK_RC(mk_file(v, root, "\xC3\x9C" "n\xC3\xAF.txt", &a), 0);          /* Ünï.txt */
    CHECK_RC(nb_lookup(v, root, "\xC3\xBC" "N\xC3\x8F.TXT", &b, NULL), 0);          /* ÜNÏ.TXT lower/upper mix */
    CHECK_EQ(b.ref, a.ref);
    CHECK_RC(mk_file(v, root, "\xC3\xBC" "n\xC3\xAF.TXT", &b), EEXIST);
    CHECK_RC(mk_file(v, root, "\xCE\xA3" "igma", &a), 0);                    /* Σigma */
    CHECK_RC(mk_file(v, root, "\xCF\x83" "IGMA", &b), EEXIST);               /* σIGMA */
    /* readdir keeps the stored spelling */
    struct dirlist d;
    CHECK_RC(collect(v, root, &d), 0);
    CHECK(dir_has(&d, "Hello.TXT"));
    CHECK(!dir_has(&d, "hello.txt"));
    dirlist_free(&d);

    /* case-only rename: same ref, single entry, new spelling */
    nb_attr h;
    CHECK_RC(nb_lookup(v, root, "hello.txt", &h, NULL), 0);
    nb_ref href = h.ref;
    CHECK_RC(rn(v, root, "Hello.TXT", root, "hello.txt", false), 0);
    CHECK_RC(nb_lookup(v, root, "HELLO.TXT", &h, NULL), 0);
    CHECK_EQ(h.ref, href);
    CHECK_EQ(h.nlink, 1);
    CHECK_RC(collect(v, root, &d), 0);
    CHECK(dir_has(&d, "hello.txt"));
    CHECK(!dir_has(&d, "Hello.TXT"));
    size_t cnt = 0;
    for (size_t i = 0; i < d.n; i++) if (d.refs[i] == href) cnt++;
    CHECK_EQ(cnt, 1);
    dirlist_free(&d);
    CHECK_RC(rn(v, root, "hello.txt", root, "HELLO.txt", false), 0);   /* and again */
    CHECK_RC(rn(v, root, "HELLO.txt", root, "HELLO.txt", false), 0);   /* identical: no-op */
    CHECK_RC(collect(v, root, &d), 0);
    CHECK(dir_has(&d, "HELLO.txt"));
    CHECK_EQ(d.n, 3);
    dirlist_free(&d);
    uint8_t *got; size_t n;
    CHECK_RC(read_all(v, href, &got, &n), 0);
    CHECK(n == 4 && !memcmp(got, "data", 4));
    free(got);
    /* case-only rename of a directory with content */
    nb_attr dr, in;
    CHECK_RC(mk_dir(v, root, "Docs", &dr), 0);
    CHECK_RC(mk_file(v, dr.ref, "inner.txt", &in), 0);
    CHECK_RC(rn(v, root, "Docs", root, "dOCS", false), 0);
    CHECK_RC(nb_lookup(v, root, "docs", &b, NULL), 0);
    CHECK_EQ(b.ref, dr.ref);
    CHECK_RC(nb_lookup(v, dr.ref, "INNER.TXT", &b, NULL), 0);
    CHECK_EQ(b.ref, in.ref);
    /* rename onto a different file differing only by case */
    nb_attr other;
    CHECK_RC(mk_file(v, root, "other", &other), 0);
    CHECK_RC(rn(v, root, "other", root, "hello.TXT", false), EEXIST);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
}

/* ======================================================================= */
/* e. directory with 20,000 entries                                          */
/* ======================================================================= */

static void t_bigdir(uint32_t S)
{
    enum { N = 20000 };
    char p[600];
    path_in(p, sizeof p, "e-bigdir", S);
    CHECK_RC(make_image(p, S, 256 * MiB, "BIGDIR"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_attr big;
    CHECK_RC(mk_dir(v, nb_root(v), "big", &big), 0);
    nb_ref *refs = malloc(N * sizeof *refs);
    char *names = malloc((size_t)N * 64);
    nb_volume_info i0;
    CHECK_RC(nb_volume_get_info(v, &i0), 0);
    for (int i = 0; i < N; i++) {
        char *nm = names + (size_t)i * 64;
        /* mixed lengths and scripts so the B-tree holds varied keys */
        if (i % 7 == 0) snprintf(nm, 64, "\xE6\x96\x87\xE4\xBB\xB6-%05d-long-name-to-fill-index-blocks", i);
        else snprintf(nm, 64, "entry-%05d.dat", i);
        nb_attr a;
        int e = mk_file(v, big.ref, nm, &a);
        if (e) { CHECK_RC(e, 0); break; }
        refs[i] = a.ref;
    }
    nb_volume_info ipeak;
    CHECK_RC(nb_volume_get_info(v, &ipeak), 0);
    struct dirlist d;
    CHECK_RC(collect(v, big.ref, &d), 0);
    CHECK_EQ(d.n, N);
    /* set equality */
    char (*sorted_exp)[64] = malloc((size_t)N * 64);
    memcpy(sorted_exp, names, (size_t)N * 64);
    qsort(sorted_exp, N, 64, cmp_str);
    char (*sorted_got)[800] = d.names;
    qsort(sorted_got, d.n, 800, cmp_str);
    int mism = 0;
    for (int i = 0; i < N && i < (int)d.n; i++)
        if (strcmp(sorted_exp[i], sorted_got[i])) mism++;
    CHECK_EQ(mism, 0);
    for (int i = 1; i < (int)d.n; i++) if (!strcmp(sorted_got[i], sorted_got[i - 1])) mism++;
    CHECK_EQ(mism, 0);       /* every entry exactly once */
    dirlist_free(&d);
    int bad = 0;
    for (int i = 0; i < N; i++) {
        nb_attr a;
        if (nb_lookup(v, big.ref, names + (size_t)i * 64, &a, NULL) || a.ref != refs[i]) bad++;
    }
    CHECK_EQ(bad, 0);
    nb_attr miss;
    CHECK_RC(nb_lookup(v, big.ref, "entry-99999.dat", &miss, NULL), ENOENT);
    CHECK_RC(rn(v, big.ref, "entry-00001.dat", big.ref, "ENTRY-00002.dat", false), EEXIST);
    CHECK_RC(nb_remove(v, nb_root(v), "big", big.ref), ENOTEMPTY);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));

    /* read-only remount: same listing, zero writes */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    nb_attr bg;
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "BIG", &bg, NULL), 0);
    CHECK_EQ(bg.ref, big.ref);
    CHECK_RC(collect(s.vol, bg.ref, &d), 0);
    CHECK_EQ(d.n, N);
    dirlist_free(&d);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);

    /* delete everything */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    v = s.vol;
    bad = 0;
    for (int i = 0; i < N; i++)
        if (nb_remove(v, big.ref, names + (size_t)i * 64, refs[i])) bad++;
    CHECK_EQ(bad, 0);
    CHECK_RC(collect(v, big.ref, &d), 0);
    CHECK_EQ(d.n, 0);
    dirlist_free(&d);
    CHECK_RC(nb_remove(v, nb_root(v), "big", big.ref), 0);
    nb_volume_info i1;
    CHECK_RC(nb_volume_get_info(v, &i1), 0);
    /* The MFT never shrinks (20,000 records stay allocated); index blocks and
     * data do come back, so free space must at least not be below the peak. */
    CHECK(i1.free_bytes >= ipeak.free_bytes);
    CHECK_RC(collect(v, nb_root(v), &d), 0);
    CHECK_EQ(d.n, 0);
    dirlist_free(&d);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
    free(refs); free(names); free(sorted_exp);
}

/* ======================================================================= */
/* f. rename                                                                 */
/* ======================================================================= */

static void t_rename(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "f-rename", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "REN"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_attr a, b, d1, d2;
    uint8_t data[20000], data2[7000];
    fill_rand(data, sizeof data, 1);
    fill_rand(data2, sizeof data2, 2);

    /* same directory */
    nb_ref fx;
    put_file(v, root, "x", data, sizeof data, &fx);
    CHECK_RC(rn(v, root, "x", root, "y", false), 0);
    CHECK_RC(nb_lookup(v, root, "x", &a, NULL), ENOENT);
    CHECK_RC(nb_lookup(v, root, "y", &a, NULL), 0);
    CHECK_EQ(a.ref, fx);
    CHECK(file_sha_is(v, fx, data, sizeof data));
    CHECK_RC(rn(v, root, "nothing", root, "z", false), ENOENT);

    /* across directories, ref stays */
    CHECK_RC(mk_dir(v, root, "d1", &d1), 0);
    CHECK_RC(mk_dir(v, root, "d2", &d2), 0);
    CHECK_RC(rn(v, root, "y", d1.ref, "moved", false), 0);
    CHECK_RC(nb_lookup(v, d1.ref, "moved", &a, NULL), 0);
    CHECK_EQ(a.ref, fx);
    CHECK_EQ(a.parent, d1.ref);
    CHECK_RC(rn(v, d1.ref, "moved", d2.ref, "again", false), 0);
    CHECK_RC(nb_getattr(v, fx, &a), 0);
    CHECK_EQ(a.parent, d2.ref);
    CHECK(file_sha_is(v, fx, data, sizeof data));
    struct dirlist dl;
    CHECK_RC(collect(v, d1.ref, &dl), 0); CHECK_EQ(dl.n, 0); dirlist_free(&dl);
    CHECK_RC(collect(v, d2.ref, &dl), 0); CHECK_EQ(dl.n, 1); dirlist_free(&dl);

    /* replace a file */
    nb_ref fy;
    put_file(v, root, "target", data2, sizeof data2, &fy);
    CHECK_RC(rn(v, d2.ref, "again", root, "target", false), EEXIST);
    CHECK_RC(rn(v, d2.ref, "again", root, "TARGET", false), EEXIST);
    CHECK(file_sha_is(v, fy, data2, sizeof data2));
    nb_volume_info i0, i1;
    CHECK_RC(nb_volume_get_info(v, &i0), 0);
    CHECK_RC(rn(v, d2.ref, "again", root, "target", true), 0);
    CHECK_RC(nb_lookup(v, root, "target", &a, NULL), 0);
    CHECK_EQ(a.ref, fx);
    CHECK(file_sha_is(v, fx, data, sizeof data));
    CHECK_GONE(nb_getattr(v, fy, &b));                      /* the old target is gone */
    CHECK_RC(collect(v, d2.ref, &dl), 0); CHECK_EQ(dl.n, 0); dirlist_free(&dl);
    CHECK_RC(nb_volume_get_info(v, &i1), 0);
    CHECK(i1.free_bytes >= i0.free_bytes);                  /* old target's space returned */
    CHECK_RC(collect(v, root, &dl), 0);
    for (size_t i = 0; i < dl.n; i++) CHECK(strncmp(dl.names[i], ".nbtmp", 6));   /* no temp leftovers */
    dirlist_free(&dl);
    /* replace in the same directory */
    nb_ref fz;
    put_file(v, root, "same1", data2, sizeof data2, &fz);
    nb_ref fw;
    put_file(v, root, "same2", data, sizeof data, &fw);
    CHECK_RC(rn(v, root, "same1", root, "same2", true), 0);
    CHECK_RC(nb_lookup(v, root, "same2", &a, NULL), 0);
    CHECK_EQ(a.ref, fz);
    CHECK(file_sha_is(v, fz, data2, sizeof data2));
    CHECK_GONE(nb_getattr(v, fw, &b));

    /* replace an empty directory; refuse a non-empty one; type mismatches */
    nb_attr ea, eb, ne, nf;
    CHECK_RC(mk_dir(v, root, "A", &ea), 0);
    CHECK_RC(mk_dir(v, root, "B", &eb), 0);
    CHECK_RC(mk_file(v, ea.ref, "inA", &nf), 0);
    CHECK_RC(rn(v, root, "A", root, "B", false), EEXIST);
    CHECK_RC(rn(v, root, "A", root, "B", true), 0);          /* B was empty */
    CHECK_RC(nb_lookup(v, root, "B", &a, NULL), 0);
    CHECK_EQ(a.ref, ea.ref);
    CHECK_RC(nb_lookup(v, a.ref, "inA", &b, NULL), 0);
    CHECK_EQ(b.ref, nf.ref);
    CHECK_GONE(nb_getattr(v, eb.ref, &b));
    CHECK_RC(mk_dir(v, root, "C", &ne), 0);
    CHECK_RC(mk_file(v, ne.ref, "full", &nf), 0);
    nb_attr dsrc;
    CHECK_RC(mk_dir(v, root, "D", &dsrc), 0);
    CHECK_RC(rn(v, root, "D", root, "C", true), ENOTEMPTY);   /* nothing changes */
    CHECK_RC(nb_lookup(v, root, "D", &a, NULL), 0); CHECK_EQ(a.ref, dsrc.ref);
    CHECK_RC(nb_lookup(v, root, "C", &a, NULL), 0); CHECK_EQ(a.ref, ne.ref);
    CHECK_RC(nb_lookup(v, ne.ref, "full", &a, NULL), 0); CHECK_EQ(a.ref, nf.ref);
    CHECK_RC(rn(v, root, "target", root, "C", true), EISDIR);  /* file over dir */
    CHECK_RC(rn(v, root, "C", root, "target", true), ENOTDIR); /* dir over file */
    CHECK_RC(rn(v, root, "C", root, "target", false), EEXIST);

    /* a directory into its own subtree */
    nb_attr pa, pq, pr;
    CHECK_RC(mk_dir(v, root, "p", &pa), 0);
    CHECK_RC(mk_dir(v, pa.ref, "q", &pq), 0);
    CHECK_RC(mk_dir(v, pq.ref, "r", &pr), 0);
    CHECK_RC(rn(v, root, "p", pr.ref, "p2", false), EINVAL);
    CHECK_RC(rn(v, root, "p", pa.ref, "p3", false), EINVAL);
    CHECK_RC(rn(v, root, "p", pq.ref, "p4", false), EINVAL);
    CHECK_RC(rn(v, pa.ref, "q", pr.ref, "q2", false), EINVAL);
    CHECK_RC(rn(v, root, "p", pr.ref, "r", true), EINVAL);   /* even over an empty dir inside */
    CHECK_RC(nb_lookup(v, root, "p", &a, NULL), 0); CHECK_EQ(a.ref, pa.ref);
    CHECK_RC(nb_lookup(v, pq.ref, "r", &a, NULL), 0); CHECK_EQ(a.ref, pr.ref);
    /* moving a sub-directory upward and a whole tree sideways works and keeps refs */
    CHECK_RC(rn(v, pq.ref, "r", root, "r-up", false), 0);
    CHECK_RC(nb_lookup(v, root, "r-up", &a, NULL), 0); CHECK_EQ(a.ref, pr.ref); CHECK_EQ(a.parent, nb_root(v));
    nb_attr side;
    CHECK_RC(mk_dir(v, root, "side", &side), 0);
    CHECK_RC(rn(v, root, "p", side.ref, "p-moved", false), 0);
    CHECK_RC(nb_lookup(v, side.ref, "p-moved", &a, NULL), 0);
    CHECK_EQ(a.ref, pa.ref);
    CHECK_EQ(a.parent, side.ref);
    CHECK_RC(nb_lookup(v, a.ref, "q", &a, NULL), 0);
    CHECK_EQ(a.ref, pq.ref);
    CHECK_RC(nb_getattr(v, pq.ref, &a), 0);
    CHECK_EQ(a.parent, pa.ref);
    /* names: forbidden destinations and invalid refs */
    CHECK_RC(rn(v, root, "target", root, "bad:name", false), EINVAL);
    CHECK_RC(rn(v, root, "target", root, "nul", false), EINVAL);
    CHECK_RC(rn(v, root, ".", root, "dots", false), EINVAL);
    CHECK_RC(rn(v, 0, "target", root, "t", false), EPERM);
    CHECK_RC(rn(v, root, "target", fx, "t", false), ENOTDIR);
    CHECK_RC(rn(v, (root & 0xFFFFFFFFFFFFull) | (7ull << 48), "target", root, "t", false), ESTALE);
    CHECK_RC(nb_lookup(v, root, "target", &a, NULL), 0);
    CHECK_EQ(a.ref, fx);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    /* persisted */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "target", &a, NULL), 0);
    CHECK_EQ(a.ref, fx);
    CHECK(file_sha_is(s.vol, fx, data, sizeof data));
    CHECK_RC(sess_unmount(&s), 0);
}

/* ======================================================================= */
/* g. remove / stale references                                              */
/* ======================================================================= */

static void t_remove(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "g-remove", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "REM"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_attr a, b, d;
    nb_volume_info i0, i1;
    CHECK_RC(nb_volume_get_info(v, &i0), 0);
    uint8_t data[300000];
    fill_rand(data, sizeof data, 9);
    nb_ref f;
    put_file(v, root, "file", data, sizeof data, &f);
    nb_ref keep;
    put_file(v, root, "keep", data, 1000, &keep);
    nb_volume_info iw;
    CHECK_RC(nb_volume_get_info(v, &iw), 0);
    CHECK(iw.free_bytes + sizeof data <= i0.free_bytes);
    CHECK_RC(nb_remove(v, root, "file", keep), ESTALE);             /* wrong ref */
    CHECK_RC(nb_remove(v, root, "file", f ^ (1ull << 48)), ESTALE); /* right record, wrong sequence */
    CHECK_RC(nb_lookup(v, root, "file", &a, NULL), 0);
    CHECK_RC(nb_remove(v, root, "nonexistent", f), ENOENT);
    CHECK_RC(nb_remove(v, root, "FILE", f), 0);                     /* case-insensitive */
    CHECK_RC(nb_lookup(v, root, "file", &a, NULL), ENOENT);
    CHECK_GONE(nb_getattr(v, f, &a));
    CHECK_RC(nb_volume_get_info(v, &i1), 0);
    printf("      (free before %llu after %llu, cluster %u)\n", (unsigned long long)i0.free_bytes, (unsigned long long)i1.free_bytes, i0.cluster_size);
    CHECK(i1.free_bytes >= iw.free_bytes + sizeof data);             /* the data clusters came back */

    /* empty directory / non-empty directory */
    CHECK_RC(mk_dir(v, root, "e", &d), 0);
    CHECK_RC(nb_remove(v, root, "e", d.ref), 0);
    CHECK_RC(nb_lookup(v, root, "e", &a, NULL), ENOENT);
    CHECK_RC(mk_dir(v, root, "ne", &d), 0);
    CHECK_RC(mk_file(v, d.ref, "child", &a), 0);
    CHECK_RC(nb_remove(v, root, "ne", d.ref), ENOTEMPTY);
    CHECK_RC(nb_lookup(v, root, "ne", &b, NULL), 0);
    CHECK_RC(nb_lookup(v, d.ref, "child", &b, NULL), 0);
    CHECK_RC(nb_remove(v, d.ref, "child", a.ref), 0);
    CHECK_RC(nb_remove(v, root, "ne", d.ref), 0);
    CHECK_RC(nb_remove(v, root, ".", keep), EINVAL);
    CHECK_RC(nb_remove(v, root, "..", keep), EINVAL);
    CHECK_RC(nb_remove(v, root, "keep", root), EPERM);            /* metadata-range reference */

    /* stale references after delete + recreate: create a batch, delete it,
     * create another batch; freed MFT records get reused with a new sequence */
    enum { B = 200 };
    static nb_ref old[B], fresh[B];
    char nm[40];
    for (int i = 0; i < B; i++) {
        snprintf(nm, sizeof nm, "old-%03d", i);
        put_file(v, root, nm, "old-contents", 12, &old[i]);
    }
    for (int i = 0; i < B; i++) {
        snprintf(nm, sizeof nm, "old-%03d", i);
        CHECK_RC(nb_remove(v, root, nm, old[i]), 0);
    }
    int reused = 0, bad = 0;
    for (int i = 0; i < B; i++) {
        snprintf(nm, sizeof nm, "new-%03d", i);
        put_file(v, root, nm, "new-contents", 12, &fresh[i]);
    }
    for (int i = 0; i < B; i++) {
        for (int j = 0; j < B; j++) {
            if ((old[i] & 0xFFFFFFFFFFFFull) != (fresh[j] & 0xFFFFFFFFFFFFull)) continue;
            reused++;
            if (old[i] == fresh[j]) bad++;                         /* the sequence number must change */
            size_t done;
            snprintf(nm, sizeof nm, "new-%03d", j);
            CHECK_RC(nb_getattr(v, old[i], &a), ESTALE);
            CHECK_RC(nb_write(v, old[i], 0, "XXXXXXXXXXXX", 12, &done), ESTALE);
            CHECK_RC(nb_truncate(v, old[i], 0), ESTALE);
            CHECK_RC(nb_read(v, old[i], 0, data, 12, &done), ESTALE);
            CHECK_RC(nb_remove(v, root, nm, old[i]), ESTALE);       /* must not delete the new file */
            CHECK_RC(nb_set_times(v, old[i], NULL, NULL, NULL), ESTALE);
            CHECK_RC(nb_readdir(v, old[i], collect_cb, NULL), ESTALE);
            CHECK(file_sha_is(v, fresh[j], "new-contents", 12));    /* untouched */
        }
    }
    printf("      (MFT records reused after delete: %d of %d; same-sequence reuse: %d)\n", reused, B, bad);
    CHECK_EQ(bad, 0);
    CHECK(reused > 0);
    for (int i = 0; i < B; i++) {
        snprintf(nm, sizeof nm, "new-%03d", i);
        CHECK_RC(nb_remove(v, root, nm, fresh[i]), 0);
    }
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
}

/* ======================================================================= */
/* h. disk full                                                              */
/* ======================================================================= */

static void t_diskfull(uint32_t S)
{
    char p[600];
    path_in(p, sizeof p, "h-full", S);
    CHECK_RC(make_image(p, S, 32 * MiB, "FULL"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    nb_volume_info i0, i1;
    CHECK_RC(nb_volume_get_info(v, &i0), 0);
    enum { MAXF = 64, SZ = 700 * 1024 };
    nb_ref refs[MAXF];
    sha h[MAXF];
    uint64_t sizes[MAXF];
    char names[MAXF][24];
    int nfiles = 0, enospc = 0;
    uint8_t *buf = malloc(SZ);
    for (int i = 0; i < MAXF; i++) {
        snprintf(names[i], 24, "fill-%02d", i);
        nb_attr a;
        int e = mk_file(v, root, names[i], &a);
        if (e) { CHECK_RC(e, ENOSPC); enospc++; break; }
        refs[i] = a.ref;
        fill_rand(buf, SZ, 500 + i);
        size_t off = 0;
        int werr = 0;
        while (off < SZ) {
            size_t done = 0;
            werr = nb_write(v, a.ref, off, buf + off, SZ - off, &done);
            if (werr) break;
            if (!done) { CHECK(0 && "zero-length success"); break; }
            off += done;
        }
        sizes[i] = off;
        h[i] = sha_of(buf, off);
        nfiles++;
        if (werr) { CHECK_RC(werr, ENOSPC); enospc++; break; }
        CHECK_EQ(off, SZ);
    }
    CHECK(nfiles >= 20);
    CHECK(enospc == 1);
    printf("      (filled with %d files; last one holds %llu of %d bytes)\n", nfiles,
           (unsigned long long)sizes[nfiles - 1], SZ);
    /* still full: more writes and creates fail cleanly */
    nb_attr x;
    int ce = mk_dir(v, root, "more", &x);
    CHECK(ce == 0 || ce == ENOSPC);
    size_t done;
    int we = nb_write(v, refs[nfiles - 1], sizes[nfiles - 1], buf, SZ, &done);
    CHECK_RC(we, ENOSPC);
    CHECK_RC(nb_volume_get_info(v, &i1), 0);
    printf("      (free bytes at ENOSPC: %llu)\n", (unsigned long long)i1.free_bytes);
    CHECK(i1.free_bytes < 700 * 1024);
    CHECK(!nb_has_failed(v));
    /* earlier files intact, including the partially written last one */
    for (int i = 0; i < nfiles; i++) {
        nb_attr a;
        CHECK_RC(nb_getattr(v, refs[i], &a), 0);
        CHECK_EQ(a.size, sizes[i]);
        uint8_t *got; size_t n;
        CHECK_RC(read_all(v, refs[i], &got, &n), 0);
        CHECK(n == sizes[i] && sha_eq(sha_of(got, n), h[i]));
        free(got);
    }
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));                                  /* a full volume is consistent */

    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    v = s.vol;
    for (int i = 0; i < nfiles; i++) {
        uint8_t *got; size_t n;
        CHECK_RC(read_all(v, refs[i], &got, &n), 0);
        CHECK(n == sizes[i] && sha_eq(sha_of(got, n), h[i]));
        free(got);
    }
    if (ce == 0) CHECK_RC(nb_remove(v, root, "more", must_lookup(v, root, "more")), 0);
    for (int i = 0; i < nfiles; i++)
        CHECK_RC(nb_remove(v, root, names[i], refs[i]), 0);
    nb_volume_info i2;
    CHECK_RC(nb_volume_get_info(v, &i2), 0);
    CHECK(i2.free_bytes + 1 * MiB >= i0.free_bytes);        /* space returned */
    /* usable again */
    nb_ref again;
    put_file(v, root, "after-full", buf, SZ, &again);
    CHECK(file_sha_is(v, again, buf, SZ));
    CHECK_RC(nb_truncate(v, again, 0), 0);
    CHECK_RC(nb_remove(v, root, "after-full", again), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
    free(buf);
}

#include "scenarios3.inc"
