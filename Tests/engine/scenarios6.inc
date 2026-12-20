/* scenarios6.inc - crafted-volume index loop, allocator seeding failure, deferred
 * metadata flush (included by test_engine.c). SPDX-License-Identifier: GPL-2.0-or-later */
#include <signal.h>
#include <sys/wait.h>

/* ======================================================================= */
/* t. crafted index loop: INDX block whose last entry names itself as child   */
/* ======================================================================= */

/* Build, deterministically: 300 files f0000..f0299 in "loopdir" (or a0000..a0299
 * in the root), then patch the INDX block that holds the largest name (the
 * rightmost leaf, reached by every lookup of a name sorting after it) with
 * ui_make_index_loop. Base images are kept per sector size. */
static void loop_base(const char *p, uint32_t S, bool in_root, const char *last)
{
    CHECK_RC(make_image(p, S, 64 * MiB, "LOOP"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_attr d;
    nb_ref dir = nb_root(s.vol);
    if (!in_root) {
        CHECK_RC(mk_dir(s.vol, dir, "loopdir", &d), 0);
        dir = d.ref;
    }
    for (int i = 0; i < 300; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "%c%04d", in_root ? 'a' : 'f', i);
        nb_attr a;
        CHECK_RC(mk_file(s.vol, dir, nm, &a), 0);
    }
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
    CHECK_EQ(ui_make_index_loop(p, last), 1);
}

/* Runs in a forked child with an alarm. Exit status: 0 = all as expected,
 * otherwise a bit mask of what was wrong (1 unexpected rc, 2 device write
 * where none is allowed, 4 mount failed). */
static int loop_child(const char *p, uint32_t S, bool in_root, bool want_rw)
{
    int bad = 0;
    sess s;
    if (sess_mount(&s, p, S, true, want_rw)) return 4;
    nb_attr a;
    if (in_root) {
        /* the hibernation check inside nb_mount looked up "hiberfil.sys" in the
         * looping root index: it cannot prove the volume is not hibernated, so the
         * mount comes up read-only (never read/write) */
        if (s.info.ro_reason != (want_rw ? NB_RO_HIBERNATED : NB_RO_REQUESTED)) bad |= 1;
        if (nb_lookup(s.vol, nb_root(s.vol), "zzz", &a, NULL) != EIO) bad |= 1;
        if (nb_lookup(s.vol, nb_root(s.vol), "a0001", &a, NULL) != 0) bad |= 1;
    } else {
        nb_ref dir = 0;
        if (nb_lookup(s.vol, nb_root(s.vol), "loopdir", &a, NULL)) bad |= 1;
        dir = a.ref;
        if (nb_lookup(s.vol, dir, "zzz", &a, NULL) != EIO) bad |= 1;
        if (nb_lookup(s.vol, dir, "f0001", &a, NULL) != 0) bad |= 1;
        nb_ref f1 = a.ref;
        if (want_rw) {
            if (s.info.ro_reason != NB_RO_NONE) bad |= 1;
            long w0 = s.im.writes;
            if (nb_create(s.vol, dir, "zzz", false, &a) != EIO) bad |= 1;
            if (nb_remove(s.vol, dir, "zzz", f1) != EIO) bad |= 1;
            if (nb_lookup(s.vol, dir, "zzzz", &a, NULL) != EIO) bad |= 1;
            if (s.im.writes != w0) bad |= 2;
        }
    }
    if (!want_rw && s.im.writes) bad |= 2;
    if (s.im.violations) bad |= 2;
    nb_unmount(s.vol); s.vol = NULL;
    if (!want_rw && s.im.writes) bad |= 2;
    img_close(&s.im);
    return bad;
}

static void loop_run(const char *p, uint32_t S, bool in_root, bool want_rw, const char *what)
{
    unsigned char d0[32], d1[32];
    CHECK_EQ(ui_file_digest(p, d0), 0);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(20);
        _exit(loop_child(p, S, in_root, want_rw));
    }
    int st = 0;
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid);
    bool hung = WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM;
    if (hung) printf("    FAIL %s: still looping after 20 s (killed by SIGALRM)\n", what);
    CHECK(!hung);
    if (!hung) {
        if (WIFSIGNALED(st)) printf("    FAIL %s: child died with signal %d\n", what, WTERMSIG(st));
        CHECK(WIFEXITED(st));
        if (WIFEXITED(st) && WEXITSTATUS(st))
            printf("    FAIL %s: child status mask %d (1 rc, 2 write, 4 mount)\n", what, WEXITSTATUS(st));
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    if (!want_rw) {                 /* a read-only session leaves every byte alone */
        CHECK_EQ(ui_file_digest(p, d1), 0);
        CHECK(memcmp(d0, d1, 32) == 0);
    }
}

static void t_indexloop(uint32_t S)
{
    char sub[600], root[600], p[600];
    path_in(sub, sizeof sub, "t-sub", S);
    path_in(root, sizeof root, "t-root", S);
    loop_base(sub, S, false, "f0299");
    loop_base(root, S, true, "a0299");
    path_in(p, sizeof p, "t-case", S);
    for (int rw = 0; rw < 2; rw++) {
        CHECK_RC(copy_image(sub, p), 0);
        loop_run(p, S, false, rw, rw ? "subdir loop, read/write" : "subdir loop, read-only");
        CHECK_RC(copy_image(root, p), 0);
        loop_run(p, S, true, rw, rw ? "root loop (mount), read/write" : "root loop (mount), read-only");
    }
    unlink(p);
}

/* ======================================================================= */
/* u. a read error during allocator seeding: read-only fallback, flag never set */
/* ======================================================================= */

static void t_seedfail(uint32_t S)
{
    char p[600], q[600];
    path_in(p, sizeof p, "u-case", S);
    path_in(q, sizeof q, "u-ref", S);
    CHECK_RC(make_image(q, S, 2 * GiB, "SEEDFAIL"), 0);

    /* calibrate: a healthy read/write mount; the last big read before its first write is the
     * allocator seeding (bitmap read; the in-use marker is written right after it) */
    CHECK_RC(copy_image(q, p), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    long idx = s.im.last_big_read, first_w = s.im.first_write_read;
    CHECK(idx > 0 && first_w >= idx);
    CHECK_RC(sess_unmount(&s), 0);

    /* the same mount, that one read failing */
    CHECK_RC(copy_image(q, p), 0);
    unsigned char d0[32], d1[32];
    CHECK_EQ(ui_file_digest(p, d0), 0);
    memset(&s, 0, sizeof s);
    CHECK_RC(img_open(&s.im, p, S, true), 0);
    s.im.fail_read_nth = idx;
    nb_device d = img_dev(&s.im);
    CHECK_RC(nb_mount(&d, true, &s.vol, &s.info), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_DIRTY_FLAG);     /* the existing read-only fallback */
    CHECK(s.vol && !nb_has_failed(s.vol));            /* latch reset, not a failed "read/write" mount */
    nb_attr a;
    CHECK_RC(mk_file(s.vol, nb_root(s.vol), "x", &a), EROFS);
    CHECK_RC(nb_lookup(s.vol, nb_root(s.vol), "x", &a, NULL), ENOENT);   /* reads work */
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);                         /* the in-use flag was never set ... */
    CHECK_EQ(s.im.syncs, 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK_EQ(ui_file_digest(p, d1), 0);
    CHECK(memcmp(d0, d1, 32) == 0);                   /* ... so the image is byte for byte unchanged */
    CHECK_EQ(ui_read_dirty_flag(p), 0);
    /* and the next healthy mount is read/write again */
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    CHECK_EQ(s.info.ro_reason, NB_RO_NONE);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK(fsck_ok(p));
    unlink(p); unlink(q);
}

/* ======================================================================= */
/* v. nb_flush_metadata                                                       */
/* ======================================================================= */

static void t_flushmeta(uint32_t S)
{
    char p[600], c2[600];
    path_in(p, sizeof p, "v-case", S);
    path_in(c2, sizeof c2, "v-copy2", S);
    CHECK_RC(make_image(p, S, 64 * MiB, "FLUSHMETA"), 0);
    sess s;
    CHECK_RC(sess_mount(&s, p, S, true, true), 0);
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    CHECK_RC(nb_flush_metadata(NULL), EINVAL);
    /* nothing held: no device traffic at all, no error */
    long w0 = s.im.writes, r0 = s.im.reads, y0 = s.im.syncs;
    CHECK_RC(nb_flush_metadata(v), 0);
    CHECK_EQ(s.im.writes, w0); CHECK_EQ(s.im.reads, r0); CHECK_EQ(s.im.syncs, y0);

    uint8_t *data = malloc(70000);
    fill_rand(data, 70000, 5);
    nb_attr f;
    nb_ref ref;
    put_file(v, root, "big.bin", data, 70000, &ref);
    CHECK_RC(nb_getattr(v, ref, &f), 0);
    CHECK_EQ(f.size, 70000);
    /* Before the flush the deferred part (the $FILE_NAME copies in the MFT record and in the parent's
     * index: size, times) is not on the device; after it, with NO nb_sync, every copy says 70000. */
    uint64_t sz[8];
    int nsz = ui_filename_sizes(p, "big.bin", sz, 8);
    printf("      (before the flush the on-device $FILE_NAME sizes are:");
    for (int i = 0; i < nsz; i++) printf(" %llu", (unsigned long long)sz[i]);
    printf(")\n");
    CHECK(nsz >= 1);
    bool stale = false;
    for (int i = 0; i < nsz; i++) if (sz[i] != 70000) stale = true;
    CHECK(stale);
    long w1 = s.im.writes, y1 = s.im.syncs;
    CHECK_RC(nb_flush_metadata(v), 0);
    CHECK(s.im.writes > w1);                          /* the deferred write happened ... */
    CHECK_EQ(s.im.syncs, y1);                         /* ... without a device sync */
    CHECK(!nb_has_failed(v));
    nsz = ui_filename_sizes(p, "big.bin", sz, 8);
    printf("      (after the flush:");
    for (int i = 0; i < nsz; i++) printf(" %llu", (unsigned long long)sz[i]);
    printf(")\n");
    /* libntfs-3g keeps the $FILE_NAME copy inside the file's own MFT record as created; the one that
     * carries the size is the directory index entry: at least one copy says 70000, none says more. */
    int full = 0;
    for (int i = 0; i < nsz; i++) { if (sz[i] == 70000) full++; CHECK(sz[i] <= 70000); }
    CHECK(full >= 1);
    /* an independent read-only session over a copy of the image: full size, entry, data */
    CHECK_RC(copy_image(p, c2), 0);
    sess r;
    nb_attr g;
    CHECK_RC(sess_mount(&r, c2, S, false, false), 0);
    CHECK_RC(nb_lookup(r.vol, nb_root(r.vol), "big.bin", &g, NULL), 0);
    CHECK_EQ(g.size, 70000);
    CHECK_EQ(g.ref, ref);
    CHECK(file_sha_is(r.vol, g.ref, data, 70000));
    sess_unmount(&r);
    /* again: nothing is held any more */
    w1 = s.im.writes;
    CHECK_RC(nb_flush_metadata(v), 0);
    CHECK_EQ(s.im.writes, w1);
    /* the file is still writable and readable afterwards (the next write reopens it) */
    size_t done;
    CHECK_RC(nb_write(v, ref, 70000, "tail", 4, &done), 0);
    CHECK_RC(nb_flush_metadata(v), 0);
    CHECK_RC(nb_getattr(v, ref, &f), 0);
    CHECK_EQ(f.size, 70004);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.violations, 0);
    CHECK(fsck_ok(p));
    free(data);

    /* read-only volume: a no-op that touches nothing */
    CHECK_RC(sess_mount(&s, p, S, true, false), 0);
    CHECK_RC(nb_flush_metadata(s.vol), 0);
    CHECK_RC(sess_unmount(&s), 0);
    CHECK_EQ(s.im.writes, 0);
    unlink(c2);
}
