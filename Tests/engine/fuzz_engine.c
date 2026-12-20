/*
 * Deterministic, seeded mutation fuzzer for the NTFS bridge (not part of
 * scripts/test-engine.sh). Usage: fuzz_engine <project-root> [iterations] [base-seed]
 *
 * Per iteration (own child process, alarm() timeout): copy a small populated
 * image, corrupt random bytes (concentrated in the boot sectors, $MFT records
 * and INDX blocks, some fully random), then drive the bridge: probe, read-only
 * mount + full tree walk + file reads + unmount, then a read/write mount doing
 * a few creates/writes/renames/removes. Clean errors are fine. A crash (any
 * signal), a hang, a sanitizer report or a misaligned / out-of-range device
 * callback is a failure and is reported with its seed (a hang is a FAILURE too:
 * the per-iteration alarm, FUZZ_ALARM seconds, default 20). A quarter of the
 * seeds corrupt random bytes only; the others apply 1-3 STRUCTURED mutations
 * (see the op table below: cyclic/self-referencing INDX child VCNs, node/leaf
 * flags, index entry lengths, index header and $INDEX_ROOT fields, attribute
 * fields, attribute-list entries, runlists, MFT record self references, index
 * entries naming ancestors). FUZZ_OP=<name> forces one structured op for every
 * seed (negative controls). Rerun one seed:
 *   fuzz_engine <root> 1 <seed>        (FUZZ_NOFORK=1 runs it in-process, for lldb)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "harness.h"
#include "unsafe_images.h"
#include <signal.h>
#include <sys/wait.h>
#include <sys/clonefile.h>

int g_checks, g_fails;
const char *g_root;
char g_imgdir[512];

#define MiB (1ull << 20)
#define MAX_WALK 4000

static char g_fuzzdir[600];
static char g_base[2][600];
static uint32_t g_sectors[2] = { 512, 4096 };
static uint64_t g_mft_off[2], g_mft_len[2];
static uint32_t g_recsz[2], g_clus[2];            /* MFT record size */
static unsigned g_opcount[16];         /* structured mutations applied, per op */
static char g_desc[256];               /* mutations applied to the current seed */
static uint32_t *g_indx[2];            /* offsets of INDX blocks in the base image */
static size_t g_nindx[2];
static uint64_t g_imgsize[2];

/* ---- base images ---------------------------------------------------------- */

static void populate(const char *p, uint32_t S)
{
    sess s;
    if (sess_mount(&s, p, S, true, true) || !s.vol || s.info.ro_reason != NB_RO_NONE) {
        fprintf(stderr, "fuzz: cannot populate %s\n", p); exit(2);
    }
    nb_volume *v = s.vol;
    nb_ref root = nb_root(v);
    static const size_t sizes[] = { 0, 1, 100, 1000, 5000, 70000, 300000 };
    nb_attr a;
    for (int i = 0; i < 7; i++) {
        char nm[32]; snprintf(nm, sizeof nm, "file%d.dat", i);
        uint8_t *b = malloc(sizes[i] + 1); fill_rand(b, sizes[i], 90 + i);
        size_t done;
        if (mk_file(v, root, nm, &a) || (sizes[i] && nb_write(v, a.ref, 0, b, sizes[i], &done))) exit(2);
        free(b);
    }
    nb_attr d1, d2, sub;
    if (mk_dir(v, root, "d1", &d1) || mk_dir(v, root, "d2", &d2) || mk_dir(v, d1.ref, "sub", &sub)) exit(2);
    for (int i = 0; i < 150; i++) {       /* enough entries for INDX blocks */
        char nm[96]; snprintf(nm, sizeof nm, "entry-with-a-rather-long-name-%03d-\xE6\x96\x87.txt", i);
        if (mk_file(v, d1.ref, nm, &a)) exit(2);
        if (i % 10 == 0) { size_t done; nb_write(v, a.ref, 0, "contents", 8, &done); }
    }
    if (mk_file(v, sub.ref, "deep.txt", &a)) exit(2);
    size_t done;
    nb_write(v, a.ref, 0, "deep", 4, &done);
    if (mk_file(v, d2.ref, "HELLO.TXT", &a)) exit(2);
    if (sess_unmount(&s)) exit(2);
    /* Many hard links to one file: its MFT record overflows into an attribute list
     * plus an extent record (the structures the attribute-list mutations need). */
    for (int i = 0; i < (S == 512 ? 14 : 44); i++) {
        char nm[32]; snprintf(nm, sizeof nm, "link-%02d-with-a-longer-name", i);
        if (ui_link(p, "/d2/HELLO.TXT", "/d2", nm)) { fprintf(stderr, "fuzz: cannot link\n"); exit(2); }
    }
}

struct fctx { int fd, k; uint64_t *rs; };
static int rec_pick(struct fctx *c, uint8_t *rec, bool dir_only, bool want_attrlist);

static void make_bases(void)
{
    for (int k = 0; k < 2; k++) {
        snprintf(g_base[k], sizeof g_base[k], "%s/base-%u.img", g_fuzzdir, g_sectors[k]);
        if (make_image(g_base[k], g_sectors[k], 32 * MiB, "FUZZ")) { fprintf(stderr, "fuzz: mkntfs failed\n"); exit(2); }
        populate(g_base[k], g_sectors[k]);
        int fd = open(g_base[k], O_RDONLY);
        struct stat st; fstat(fd, &st);
        g_imgsize[k] = (uint64_t)st.st_size;
        uint8_t bs[512];
        if (pread(fd, bs, 512, 0) != 512) exit(2);
        uint32_t bps = bs[11] | (bs[12] << 8), spc = bs[13];
        uint64_t lcn; memcpy(&lcn, bs + 0x30, 8);
        int8_t cpr = (int8_t)bs[0x40];
        uint64_t clus = (uint64_t)bps * spc, rec = cpr < 0 ? 1ull << -cpr : (uint64_t)cpr * clus;
        g_mft_off[k] = lcn * clus;
        g_recsz[k] = (uint32_t)rec; g_clus[k] = (uint32_t)clus;
        g_mft_len[k] = 256 * rec;
        if (g_mft_off[k] + g_mft_len[k] > g_imgsize[k]) g_mft_len[k] = g_imgsize[k] - g_mft_off[k];
        uint8_t *buf = malloc(g_imgsize[k]);
        size_t got = 0;
        while (got < g_imgsize[k]) { ssize_t r = pread(fd, buf + got, g_imgsize[k] - got, (off_t)got); if (r <= 0) break; got += (size_t)r; }
        g_indx[k] = malloc(sizeof(uint32_t) * 4096);
        for (uint64_t o = 0; o + 4 <= got && g_nindx[k] < 4096; o += 512)
            if (!memcmp(buf + o, "INDX", 4)) g_indx[k][g_nindx[k]++] = (uint32_t)o;
        free(buf);
        { uint8_t *r = malloc(g_recsz[k]); struct fctx c = { fd, k, &(uint64_t){1} }; int nr = rec_pick(&c, r, false, true);
          printf("fuzz base %u: MFT record size %u, record with an attribute list: %d\n", g_sectors[k], g_recsz[k], nr); free(r); }
        close(fd);
        printf("fuzz base %u: %llu bytes, MFT at %llu, %zu INDX blocks\n", g_sectors[k],
               (unsigned long long)g_imgsize[k], (unsigned long long)g_mft_off[k], g_nindx[k]);
    }
}


/* ---- structured mutations ------------------------------------------------- */

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* Undo (encode=0) / redo (encode=1) the multi-sector protection of a FILE record or INDX block. */
static void usa_fix(uint8_t *blk, size_t len, int encode)
{
    unsigned uo = rd16(blk + 4), uc = rd16(blk + 6);
    if (uo < 8 || uc < 2 || uo + 2 * uc > len) return;
    for (unsigned i = 1; i < uc && i * 512 <= len; i++) {
        uint8_t *tail = blk + i * 512 - 2;
        if (encode) { memcpy(blk + uo + 2 * i, tail, 2); memcpy(tail, blk + uo, 2); }
        else memcpy(tail, blk + uo + 2 * i, 2);
    }
}

static const uint64_t k_odd64[] = { 0, 1, 2, 7, 8, 0x10, 0x18, 0x40, 0x41, 0x42, 0xFF, 0xFFF, 0x1000, 0xFFF8, 0xFFFF,
    0x10000, 0x7FFFFFFF, 0x80000000ull, 0xFFFFFFFFull, 0x100000000ull, 0x7FFFFFFFFFFFFFFFull,
    0x8000000000000000ull, 0xFFFFFFFFFFFFFFFFull };
#define NODD ((unsigned)(sizeof k_odd64 / sizeof k_odd64[0]))

static unsigned rnd(struct fctx *c, unsigned n) { return (unsigned)(rng_next(c->rs) % n); }
static uint64_t odd(struct fctx *c) { return k_odd64[rnd(c, NODD)]; }

/* An in-use MFT record among the first 256: loads it unprotected. Returns its number or -1. */
static int rec_pick(struct fctx *c, uint8_t *rec, bool dir_only, bool want_attrlist)
{
    uint32_t rs = g_recsz[c->k];
    unsigned nrec = (unsigned)(g_mft_len[c->k] / rs);
    unsigned start = rnd(c, nrec ? nrec : 1);
    for (unsigned t = 0; t < nrec; t++) {
        unsigned n = (start + t) % nrec;
        if (n < 5 && n != 0 && !dir_only) { /* system records are fair game too */ }
        if (pread(c->fd, rec, rs, (off_t)(g_mft_off[c->k] + (uint64_t)n * rs)) != (ssize_t)rs) continue;
        if (memcmp(rec, "FILE", 4)) continue;
        usa_fix(rec, rs, 0);
        uint16_t fl = rd16(rec + 0x16);
        if (!(fl & 1)) continue;
        if (dir_only && !(fl & 2)) continue;
        if (want_attrlist) {
            bool has = false;
            for (uint32_t o = rd16(rec + 0x14); o + 24 <= rs; ) {
                uint32_t ty = rd32(rec + o), ln = rd32(rec + o + 4);
                if (ty == 0xFFFFFFFFu || ln < 24 || ln & 7 || o + ln > rs) break;
                if (ty == 0x20) { has = true; break; }
                o += ln;
            }
            if (!has) continue;
        }
        return (int)n;
    }
    return -1;
}

static int rec_store(struct fctx *c, int n, uint8_t *rec)
{
    uint32_t rs = g_recsz[c->k];
    usa_fix(rec, rs, 1);
    return pwrite(c->fd, rec, rs, (off_t)(g_mft_off[c->k] + (uint64_t)n * rs)) == (ssize_t)rs ? 0 : -1;
}

/* Offsets of the attributes of a (validly laid out) record; returns the count. */
static int attrs_of(const uint8_t *rec, uint32_t rs, uint32_t *offs, int max)
{
    int n = 0;
    for (uint32_t o = rd16(rec + 0x14); o + 24 <= rs && n < max; ) {
        uint32_t ty = rd32(rec + o), ln = rd32(rec + o + 4);
        if (ty == 0xFFFFFFFFu || ln < 24 || ln & 7 || o + ln > rs) break;
        offs[n++] = o;
        o += ln;
    }
    return n;
}

/* a random INDX block (offset) of the base image, loaded unprotected */
static int indx_pick(struct fctx *c, uint8_t *blk, uint64_t *off)
{
    if (!g_nindx[c->k]) return -1;
    for (int t = 0; t < 8; t++) {
        *off = g_indx[c->k][rnd(c, (unsigned)g_nindx[c->k])];
        if (pread(c->fd, blk, 4096, (off_t)*off) != 4096 || memcmp(blk, "INDX", 4)) continue;
        usa_fix(blk, 4096, 0);
        return 0;
    }
    return -1;
}
static int indx_store(struct fctx *c, uint8_t *blk, uint64_t off)
{
    usa_fix(blk, 4096, 1);
    return pwrite(c->fd, blk, 4096, (off_t)off) == 4096 ? 0 : -1;
}
/* offsets (in blk) of the entries of an INDX block; the last one is the end entry */
static int indx_entries(const uint8_t *blk, uint32_t *eoff, int max)
{
    uint32_t e = 0x18 + rd32(blk + 0x18), il = 0x18 + rd32(blk + 0x1c);
    int n = 0;
    while (n < max && e + 16 <= 4096 && e < il) {
        uint16_t ln = rd16(blk + e + 8);
        eoff[n++] = e;
        if ((blk[e + 12] & 2) || ln < 16) break;
        e += ln;
    }
    return n;
}

/* 1. an INDX block whose end entry names a child: itself, a sibling (cycle of two), a random VCN, a negative one */
static int op_indx_loop(struct fctx *c, char *d)
{
    uint8_t b[4096], b2[4096]; uint64_t off, off2; uint32_t eo[600];
    if (indx_pick(c, b, &off)) return 0;
    int n = indx_entries(b, eo, 600);
    if (n < 1 || !(b[eo[n - 1] + 12] & 2)) return 0;
    uint32_t e = eo[n - 1];
    uint32_t il = rd32(b + 0x1c), al = rd32(b + 0x20);
    if (il + 8 > al || e + 0x18 > 4096) return 0;
    int64_t vcn = (int64_t)rd64(b + 0x10), child = vcn;
    unsigned kind = rnd(c, 4);
    if (kind == 1) {                        /* A -> B -> A */
        if (indx_pick(c, b2, &off2) || off2 == off) return 0;
        child = (int64_t)rd64(b2 + 0x10);
        int n2 = indx_entries(b2, eo + 300, 300);
        uint32_t il2 = rd32(b2 + 0x1c), al2 = rd32(b2 + 0x20);
        uint32_t e2 = eo[300 + n2 - 1];
        if (n2 < 1 || !(b2[e2 + 12] & 2) || il2 + 8 > al2 || e2 + 0x18 > 4096) return 0;
        wr16(b2 + e2 + 8, 0x18); b2[e2 + 12] |= 1; wr64(b2 + e2 + 0x10, (uint64_t)vcn);
        wr32(b2 + 0x1c, il2 + 8); b2[0x24] = 1;
        if (indx_store(c, b2, off2)) return 0;
    } else if (kind == 2) child = (int64_t)(rng_next(c->rs) % 64);
    else if (kind == 3) child = -1 - (int64_t)rnd(c, 5);
    wr16(b + e + 8, 0x18); b[e + 12] |= 1; wr64(b + e + 0x10, (uint64_t)child);
    wr32(b + 0x1c, il + 8); b[0x24] = 1;
    snprintf(d + strlen(d), 64, "indx-loop(%d) ", (int)kind);
    return indx_store(c, b, off) == 0;
}

/* 2. node/leaf flag of the index header flipped or set */
static int op_indx_flags(struct fctx *c, char *d)
{
    uint8_t b[4096]; uint64_t off;
    if (indx_pick(c, b, &off)) return 0;
    unsigned k = rnd(c, 3);
    b[0x24] = k == 0 ? (uint8_t)(b[0x24] ^ 1) : k == 1 ? 0 : (uint8_t)rnd(c, 256);
    snprintf(d + strlen(d), 64, "indx-flags ");
    return indx_store(c, b, off) == 0;
}

/* 3. one index entry's length / key length / flags set to an odd value */
static int op_indx_entry(struct fctx *c, char *d)
{
    uint8_t b[4096]; uint64_t off; uint32_t eo[600];
    if (indx_pick(c, b, &off)) return 0;
    int n = indx_entries(b, eo, 600);
    if (n < 1) return 0;
    uint32_t e = eo[rnd(c, (unsigned)n)];
    switch (rnd(c, 4)) {
    case 0: wr16(b + e + 8, (uint16_t)odd(c)); break;                    /* length */
    case 1: wr16(b + e + 10, (uint16_t)odd(c)); break;                   /* key length */
    case 2: b[e + 12] = (uint8_t)rnd(c, 8); break;                       /* flags */
    default: b[e + 0x50] = (uint8_t)odd(c); break;                       /* name length (inside the key) */
    }
    snprintf(d + strlen(d), 64, "indx-entry ");
    return indx_store(c, b, off) == 0;
}

/* 4. INDX header fields */
static int op_indx_hdr(struct fctx *c, char *d)
{
    uint8_t b[4096]; uint64_t off;
    if (indx_pick(c, b, &off)) return 0;
    static const unsigned f[] = { 0x18, 0x1c, 0x20, 0x10 };
    unsigned o = f[rnd(c, 4)];
    if (o == 0x10) wr64(b + o, odd(c)); else wr32(b + o, (uint32_t)odd(c));
    snprintf(d + strlen(d), 64, "indx-hdr ");
    return indx_store(c, b, off) == 0;
}

/* 5. $INDEX_ROOT of a directory: header fields, flags, a node-flagged last entry with an odd child */
static int op_ir(struct fctx *c, char *d)
{
    uint8_t rec[4096]; uint32_t at[64];
    int n = rec_pick(c, rec, true, false);
    if (n < 0) return 0;
    int na = attrs_of(rec, g_recsz[c->k], at, 64);
    for (int i = 0; i < na; i++) {
        if (rd32(rec + at[i]) != 0x90 || rec[at[i] + 8]) continue;
        uint8_t *ir = rec + at[i] + rd16(rec + at[i] + 20);
        uint32_t vl = rd32(rec + at[i] + 16);
        if (vl < 0x20) return 0;
        switch (rnd(c, 7)) {
        case 0: wr32(ir + 8, (uint32_t)odd(c)); break;                   /* index_block_size */
        case 1: ir[12] = (uint8_t)odd(c); break;                         /* clusters per block */
        case 2: wr32(ir + 0x10, (uint32_t)odd(c)); break;                /* entries_offset */
        case 3: wr32(ir + 0x14, (uint32_t)odd(c)); break;                /* index_length */
        case 4: wr32(ir + 0x18, (uint32_t)odd(c)); break;                /* allocated_size */
        case 5: ir[0x1c] ^= 1; break;                                    /* leaf <-> node */
        default: {                                                       /* last entry: node with child */
            uint32_t e = 0x10 + rd32(ir + 0x10), il = 0x10 + rd32(ir + 0x14);
            while (e + 16 <= il && e + 16 <= vl && !(ir[e + 12] & 2) && rd16(ir + e + 8) >= 16) e += rd16(ir + e + 8);
            if (e + 0x18 > vl || (ir[e + 12] & 2) == 0) return 0;
            ir[e + 12] |= 1; wr16(ir + e + 8, 0x18);
            wr64(ir + e + 0x10, (uint64_t)(rnd(c, 4) == 0 ? -1 : (int64_t)rnd(c, 8)));
            wr32(ir + 0x14, rd32(ir + 0x14) + 8); ir[0x1c] = 1;
        }}
        snprintf(d + strlen(d), 64, "index-root(%d) ", n);
        return rec_store(c, n, rec) == 0;
    }
    return 0;
}

/* 6. a field of a random attribute header of a random record */
static int op_attr(struct fctx *c, char *d)
{
    uint8_t rec[4096]; uint32_t at[64];
    int n = rec_pick(c, rec, false, false);
    if (n < 0) return 0;
    int na = attrs_of(rec, g_recsz[c->k], at, 64);
    if (na < 1) return 0;
    uint8_t *a = rec + at[rnd(c, (unsigned)na)];
    bool nr = a[8];
    static const struct { uint8_t off, w; } fr[] = { {4,4},{9,1},{10,2},{12,2},{16,4},{20,2},{22,1} };
    static const struct { uint8_t off, w; } fn[] = { {4,4},{9,1},{10,2},{16,8},{24,8},{32,2},{40,8},{48,8},{56,8} };
    unsigned i = rnd(c, nr ? 9 : 7);
    unsigned off = nr ? fn[i].off : fr[i].off, w = nr ? fn[i].w : fr[i].w;
    uint64_t v = odd(c);
    if (w == 1) a[off] = (uint8_t)v; else if (w == 2) wr16(a + off, (uint16_t)v);
    else if (w == 4) wr32(a + off, (uint32_t)v); else wr64(a + off, v);
    snprintf(d + strlen(d), 64, "attr(rec %d, type %x, +%u) ", n, rd32(a), off);
    return rec_store(c, n, rec) == 0;
}

/* 7. the mapping pairs of a non-resident attribute: zero-length, overlapping, huge, self-covering runs */
static int op_runlist(struct fctx *c, char *d)
{
    uint8_t rec[4096]; uint32_t at[64];
    for (int t = 0; t < 8; t++) {
        int n = rec_pick(c, rec, false, false);
        if (n < 0) return 0;
        int na = attrs_of(rec, g_recsz[c->k], at, 64);
        for (int i = 0; i < na; i++) {
            uint8_t *a = rec + at[(i + (int)rnd(c, (unsigned)na)) % na];
            uint32_t ln = rd32(a + 4);
            if (!a[8] || ln < 0x48) continue;
            uint32_t mp = rd16(a + 32);
            if (mp < 0x40 || mp + 4 >= ln) continue;
            uint8_t *m = a + mp;
            uint8_t pat[24]; unsigned pn = 0;
            unsigned kind = rnd(c, 6);
            uint8_t first[8]; memcpy(first, m, 8);
            switch (kind) {
            case 0: pat[pn++] = 0x11; pat[pn++] = 0x00; pat[pn++] = 0x10; break;             /* zero-length data run */
            case 1: memcpy(pat, first, 8); pn = 4; memcpy(pat + pn, first, 4); pn += 4;      /* the first run twice: overlap */
                    if ((first[0] & 0xf) + ((first[0] >> 4) & 0xf) + 1 > 4) pn = 0; break;
            case 2: pat[pn++] = 0x18; memset(pat + pn, 0xFF, 7); pat[pn + 7] = 0x7F; pn += 8; pat[pn++] = 0x11; pat[pn++] = 0x01; pat[pn++] = 0x20; break; /* huge length */
            case 3: pat[pn++] = 0x11; pat[pn++] = 0x04; pat[pn++] = 0x00; pat[pn++] = 0x11; pat[pn++] = 0x04; pat[pn++] = 0x00; break; /* two runs on LCN +0 (overlap) */
            case 4: pat[pn++] = 0x01; pat[pn++] = 0x00; pat[pn++] = 0x01; pat[pn++] = 0x00; break; /* zero-length holes */
            default: pat[pn++] = 0x21; pat[pn++] = 0x10; pat[pn++] = 0x00; pat[pn++] = 0x00; pat[pn++] = 0x21; pat[pn++] = 0x10; pat[pn++] = 0x00; pat[pn++] = 0x80; break; /* lcn delta back past 0 */
            }
            if (!pn || mp + pn + 1 >= ln) continue;
            memcpy(m, pat, pn); m[pn] = 0;
            if (rnd(c, 3) == 0) wr64(a + 24, odd(c));      /* highest_vcn */
            snprintf(d + strlen(d), 64, "runlist(rec %d, type %x, kind %u) ", n, rd32(a), kind);
            return rec_store(c, n, rec) == 0;
        }
    }
    return 0;
}

/* 8. an attribute-list entry: mft reference to the base record itself / $MFT / garbage, odd length, vcn, type.
 * The list is resident or (as built by libntfs-3g for the many-links file) in the first cluster of its run. */
static int op_attrlist(struct fctx *c, char *d)
{
    uint8_t rec[4096], cl[65536]; uint32_t at[64];
    int n = rec_pick(c, rec, false, true);
    if (n < 0) return 0;
    int na = attrs_of(rec, g_recsz[c->k], at, 64);
    for (int i = 0; i < na; i++) {
        uint8_t *a = rec + at[i];
        if (rd32(a) != 0x20) continue;
        uint8_t *al; uint32_t vl; off_t clpos = -1;
        if (!a[8]) { vl = rd32(a + 16); al = a + rd16(a + 20); }
        else {
            uint8_t *m = a + rd16(a + 32);
            unsigned lb = m[0] & 0xf, ob = m[0] >> 4;
            if (!ob || lb > 4 || ob > 4 || g_clus[c->k] > sizeof cl) return 0;
            int64_t lcn = (int8_t)m[lb + ob];
            for (unsigned j = ob - 1; j > 0; j--) lcn = (lcn << 8) | m[lb + j];
            clpos = (off_t)((uint64_t)lcn * g_clus[c->k]);
            if (pread(c->fd, cl, g_clus[c->k], clpos) != (ssize_t)g_clus[c->k]) return 0;
            al = cl; vl = (uint32_t)rd64(a + 48);
            if (vl > g_clus[c->k]) vl = g_clus[c->k];
        }
        uint32_t ents[256], ne = 0;
        for (uint32_t e = 0; e + 26 <= vl && ne < 256; ) {
            uint16_t ln = rd16(al + e + 4);
            ents[ne++] = e;
            if (ln < 26) break;
            e += ln;
        }
        if (!ne) return 0;
        uint8_t *x = al + ents[rnd(c, ne)];
        switch (rnd(c, 7)) {
        case 0: wr64(x + 16, (uint64_t)n | ((uint64_t)rd16(rec + 0x10) << 48)); break;   /* the base record itself */
        case 1: wr64(x + 16, 0 | (1ull << 48)); break;                                   /* $MFT */
        case 2: wr64(x + 16, rng_next(c->rs) & 0xFFFFFFFFFFFFull); break;                /* garbage */
        case 3: wr16(x + 4, (uint16_t)odd(c)); break;                                    /* length */
        case 4: wr64(x + 8, odd(c)); break;                                              /* lowest_vcn */
        case 5: wr32(x, (uint32_t)odd(c)); break;                                        /* type */
        default: wr64(x + 16, (uint64_t)(n ^ 1) | ((uint64_t)rd16(rec + 0x10) << 48)); break;
        }
        snprintf(d + strlen(d), 64, "attrlist(rec %d) ", n);
        if (clpos >= 0) return pwrite(c->fd, cl, g_clus[c->k], clpos) == (ssize_t)g_clus[c->k];
        return rec_store(c, n, rec) == 0;
    }
    return 0;
}

/* 9. MFT record header: base record reference, flags, sequence, in-use size */
static int op_mftrec(struct fctx *c, char *d)
{
    uint8_t rec[4096];
    int n = rec_pick(c, rec, false, false);
    if (n < 0) return 0;
    switch (rnd(c, 6)) {
    case 0: wr64(rec + 0x20, (uint64_t)n | ((uint64_t)rd16(rec + 0x10) << 48)); break;   /* its own base */
    case 1: wr64(rec + 0x20, 0 | (1ull << 48)); break;
    case 2: wr64(rec + 0x20, (uint64_t)rnd(c, 64) | ((uint64_t)rnd(c, 3) << 48)); break;
    case 3: wr16(rec + 0x16, (uint16_t)rnd(c, 8)); break;
    case 4: wr16(rec + 0x10, (uint16_t)odd(c)); break;
    default: wr32(rec + 0x18, (uint32_t)odd(c)); break;
    }
    snprintf(d + strlen(d), 64, "mftrec(%d) ", n);
    return rec_store(c, n, rec) == 0;
}

/* 10. an index entry that names a directory (itself, an ancestor, the root): the tree becomes a graph */
static int op_indx_ref(struct fctx *c, char *d)
{
    uint8_t b[4096], rec[4096]; uint64_t off; uint32_t eo[600];
    if (indx_pick(c, b, &off)) return 0;
    int n = indx_entries(b, eo, 600);
    if (n < 2) return 0;
    int dn = rec_pick(c, rec, true, false);
    if (dn < 0) return 0;
    uint32_t e = eo[rnd(c, (unsigned)n - 1)];
    wr64(b + e, (uint64_t)dn | ((uint64_t)rd16(rec + 0x10) << 48));
    snprintf(d + strlen(d), 64, "indx-ref(->%d) ", dn);
    return indx_store(c, b, off) == 0;
}

static const struct fop { const char *name; int (*fn)(struct fctx *, char *); } g_ops[] = {
    { "indx-loop", op_indx_loop }, { "indx-flags", op_indx_flags }, { "indx-entry", op_indx_entry },
    { "indx-hdr", op_indx_hdr }, { "index-root", op_ir }, { "attr", op_attr }, { "runlist", op_runlist },
    { "attrlist", op_attrlist }, { "mftrec", op_mftrec }, { "indx-ref", op_indx_ref },
};
#define NOPS ((unsigned)(sizeof g_ops / sizeof g_ops[0]))

/* ---- mutation ------------------------------------------------------------- */

static void mutate(const char *path, int k, uint64_t seed)
{
    uint64_t rs = seed * 0x9E3779B97F4A7C15ULL + 12345;
    for (int i = 0; i < 4; i++) rng_next(&rs);
    int fd = open(path, O_RDWR);
    if (fd < 0) _exit(2);
    g_desc[0] = 0;
    const char *force = getenv("FUZZ_OP");
    unsigned mode = (unsigned)(rng_next(&rs) % 4);
    if (mode != 0 || force) {
        struct fctx c = { fd, k, &rs };
        unsigned want = force ? 1 : 1 + (unsigned)(rng_next(&rs) % 3), done = 0;
        for (unsigned tries = 0; done < want && tries < 40; tries++) {
            unsigned oi = (unsigned)(rng_next(&rs) % NOPS);
            if (force) { for (oi = 0; oi < NOPS && strcmp(g_ops[oi].name, force); oi++) { } if (oi == NOPS) { fprintf(stderr, "FUZZ_OP unknown\n"); _exit(2); } }
            if (g_ops[oi].fn(&c, g_desc)) { done++; g_opcount[oi]++; }
        }
        if (force || rng_next(&rs) % 3) { close(fd); return; }
        snprintf(g_desc + strlen(g_desc), 16, "+bytes ");
    } else snprintf(g_desc, 16, "bytes ");
    unsigned n = 1 + (unsigned)(rng_next(&rs) % 48);
    for (unsigned i = 0; i < n; i++) {
        unsigned r = (unsigned)(rng_next(&rs) % 100);
        uint64_t off;
        if (r < 25) {
            /* boot sector, or the backup boot sector in the last sector */
            off = (rng_next(&rs) % 5 == 0) ? g_imgsize[k] - 512 + rng_next(&rs) % 512 : rng_next(&rs) % 512;
        } else if (r < 60) {
            off = g_mft_off[k] + rng_next(&rs) % g_mft_len[k];
        } else if (r < 85 && g_nindx[k]) {
            off = g_indx[k][rng_next(&rs) % g_nindx[k]] + rng_next(&rs) % 4096;
        } else {
            off = rng_next(&rs) % g_imgsize[k];
        }
        uint8_t b[8];
        unsigned t = (unsigned)(rng_next(&rs) % 100), len = 1;
        uint64_t v = rng_next(&rs);
        if (t < 45) { b[0] = (uint8_t)v; }
        else if (t < 65) { uint8_t cur = 0; if (pread(fd, &cur, 1, (off_t)off) != 1) cur = 0; b[0] = cur ^ (uint8_t)(1u << (v & 7)); }
        else if (t < 80) { len = 4; memset(b, (v & 1) ? 0xFF : 0x00, 4); }
        else { len = 8; memcpy(b, &v, 8); if (v & 2) b[7] = 0x7F; if (v & 4) b[6] = 0xFF; }
        if (off + len > g_imgsize[k]) off = g_imgsize[k] - len;
        if (pwrite(fd, b, len, (off_t)off) != (ssize_t)len) _exit(2);
    }
    close(fd);
}

/* ---- the exercise --------------------------------------------------------- */

struct walk { nb_ref dir; char name[800]; nb_ref ref; nb_type type; };
struct wlist { struct walk *e; size_t n, cap; };

static int walk_cb(void *ctx, const char *name, nb_ref ref, nb_type type)
{
    struct wlist *l = ctx;
    if (l->n >= MAX_WALK) return 0;
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 64; l->e = realloc(l->e, l->cap * sizeof *l->e); }
    snprintf(l->e[l->n].name, sizeof l->e[l->n].name, "%.799s", name);
    l->e[l->n].ref = ref; l->e[l->n].type = type;
    l->n++;
    return 0;
}

static void read_some(nb_volume *v, nb_ref ref, uint64_t size)
{
    static uint8_t buf[70000];
    size_t done;
    (void)nb_read(v, ref, 0, buf, sizeof buf, &done);
    if (size > 100000) (void)nb_read(v, ref, size / 2, buf, 4096, &done);
    (void)nb_read(v, ref, size > 10 ? size - 10 : 0, buf, 64, &done);
}

/* Breadth-first walk with readdir + lookup + getattr + reads; at most MAX_WALK entries. */
static size_t walk_tree(nb_volume *v, bool modify, uint64_t *rs)
{
    nb_ref *queue = malloc(sizeof(nb_ref) * 512);
    size_t qh = 0, qt = 0, total = 0;
    queue[qt++] = nb_root(v);
    nb_attr a;
    (void)nb_getattr(v, nb_root(v), &a);
    while (qh < qt && total < MAX_WALK) {
        nb_ref dir = queue[qh++];
        struct wlist l = { 0 };
        int e = nb_readdir(v, dir, walk_cb, &l);
        (void)e;
        {   /* names that are not there and sort after their neighbours: these descend to (and past)
             * the last entry of an index block, the case a looping child pointer hangs on */
            nb_attr pb;
            (void)nb_lookup(v, dir, "zzz-fuzz-probe", &pb, NULL);
            for (size_t i = 0; i < l.n; i += 5) {
                char pn[820]; snprintf(pn, sizeof pn, "%.790s~", l.e[i].name);
                (void)nb_lookup(v, dir, pn, &pb, NULL);
            }
        }
        for (size_t i = 0; i < l.n && total < MAX_WALK; i++, total++) {
            nb_attr b; char st[NB_NAME_MAX];
            if (nb_lookup(v, dir, l.e[i].name, &b, st) == 0 && b.ref != l.e[i].ref) { /* index/inode disagreement: fine */ }
            if (nb_getattr(v, l.e[i].ref, &b)) continue;
            if (b.type == NB_DIR) { if (qt < 512) queue[qt++] = l.e[i].ref; }
            else if (b.type == NB_FILE) read_some(v, l.e[i].ref, b.size);
            if (modify && rng_next(rs) % 12 == 0) {
                switch (rng_next(rs) % 4) {
                case 0: { size_t done; (void)nb_write(v, l.e[i].ref, rng_next(rs) % 9000, "fuzz-write", 10, &done); break; }
                case 1: (void)nb_truncate(v, l.e[i].ref, rng_next(rs) % 20000); break;
                case 2: (void)nb_rename(v, dir, l.e[i].name, l.e[i].ref, dir, "fuzz-renamed", true); break;
                case 3: (void)nb_remove(v, dir, l.e[i].name, l.e[i].ref); break;
                }
            }
        }
        free(l.e);
    }
    free(queue);
    return total;
}

static int exercise(const char *work, uint32_t S, uint64_t seed)
{
    uint64_t rs = seed * 0x2545F4914F6CDD1DULL + 7;
    int bad = 0, stat = 0;
    img m;
    nb_volume_info info;
    nb_volume *v;
    nb_attr a;

    /* probe */
    if (img_open(&m, work, S, true)) return 2;
    nb_device d = img_dev(&m);
    if (nb_probe(&d, &info) == 0) stat |= 1;
    long w = m.writes; img_close(&m);
    if (w) { printf("    probe wrote %ld times\n", w); bad = 1; }

    /* read-only mount, walk, read, unmount */
    if (img_open(&m, work, S, true)) return 2;
    d = img_dev(&m);
    if (nb_mount(&d, false, &v, &info) == 0) {
        stat |= 2;
        walk_tree(v, false, &rs);
        (void)nb_unmount(v);
    }
    if (m.writes) { printf("    read-only session wrote %ld times\n", m.writes); bad = 1; }
    if (m.violations) bad = 1;
    img_close(&m);

    /* read/write mount attempt with a few modifications */
    if (img_open(&m, work, S, true)) return 2;
    d = img_dev(&m);
    if (nb_mount(&d, true, &v, &info) == 0) {
        nb_ref root = nb_root(v);
        if (info.ro_reason == NB_RO_NONE) {
            stat |= 4;
            nb_attr nf, nd;
            if (nb_create(v, root, "fuzz-new", false, &nf) == 0) {
                static uint8_t big[20000];
                fill_rand(big, sizeof big, seed);
                size_t done;
                (void)nb_write(v, nf.ref, 0, big, sizeof big, &done);
                (void)nb_write(v, nf.ref, 100000, big, 5000, &done);
                (void)nb_truncate(v, nf.ref, 500);
            }
            if (nb_create(v, root, "fuzz-dir", true, &nd) == 0) {
                nb_attr in;
                (void)nb_create(v, nd.ref, "inner", false, &in);
                if (nb_lookup(v, root, "fuzz-new", &a, NULL) == 0)
                    (void)nb_rename(v, root, "fuzz-new", a.ref, nd.ref, "moved", false);
                if (nb_lookup(v, nd.ref, "inner", &in, NULL) == 0)
                    (void)nb_remove(v, nd.ref, "inner", in.ref);
            }
            walk_tree(v, true, &rs);
            (void)nb_sync(v);
        } else {
            walk_tree(v, false, &rs);
        }
        (void)nb_unmount(v);
    }
    if (m.violations) bad = 1;
    img_close(&m);
    return bad ? 3 : 100 + stat;      /* >= 100: clean, low bits say how far it got */
}

/* ---- driver --------------------------------------------------------------- */

static int run_one(uint64_t seed, bool fork_it, char *why, size_t whylen)
{
    int k = (int)(seed & 1);
    uint32_t S = g_sectors[k];
    char work[700], logp[700];
    snprintf(work, sizeof work, "%s/work-%llu.img", g_fuzzdir, (unsigned long long)seed);
    snprintf(logp, sizeof logp, "%s/log-%llu.txt", g_fuzzdir, (unsigned long long)seed);
    unlink(work);
    if (clonefile(g_base[k], work, 0) && run_cmd("cp '%s' '%s'", g_base[k], work)) return -1;
    mutate(work, k, seed);
    int rc = 0;
    if (!fork_it) {
        rc = exercise(work, S, seed);
        snprintf(why, whylen, rc >= 100 ? "ok %d" : "exit %d", rc >= 100 ? rc - 100 : rc);
        return rc >= 100 ? 0 : rc;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        alarm((unsigned)(getenv("FUZZ_ALARM") ? atoi(getenv("FUZZ_ALARM")) : 20));
        freopen(logp, "w", stderr);
        freopen(logp, "a", stdout);
        _exit(exercise(work, S, seed));
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) {
        int sg = WTERMSIG(st);
        snprintf(why, whylen, sg == SIGALRM ? "HANG (alarm expired: the library or bridge is looping)" : "CRASH signal %d (%s)", sg, strsignal(sg));
        return 1;
    }
    rc = WEXITSTATUS(st);
    if (rc >= 100) { snprintf(why, whylen, "ok %d", rc - 100); return 0 + (rc - 100 ? 0 : 0); }
    if (rc) snprintf(why, whylen, "exit status %d (%s)", rc, rc == 3 ? "device-callback violation or write in a read-only session" : "harness error");
    return rc;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_root = argc > 1 ? argv[1] : ".";
    int iters = argc > 2 ? atoi(argv[2]) : 300;
    uint64_t base = argc > 3 ? strtoull(argv[3], NULL, 10) : 1;
    bool fork_it = !(getenv("FUZZ_NOFORK") && !strcmp(getenv("FUZZ_NOFORK"), "1"));
    snprintf(g_imgdir, sizeof g_imgdir, "%s/build/test-images", g_root);
    snprintf(g_fuzzdir, sizeof g_fuzzdir, "%s/build/fuzz", g_root);
    run_cmd("mkdir -p '%s' '%s'", g_imgdir, g_fuzzdir);
    make_bases();
    int fails = 0, harness_err = 0, st_probe = 0, st_ro = 0, st_rw = 0;
    for (int i = 0; i < iters; i++) {
        uint64_t seed = base + (uint64_t)i;
        char why[200] = "";
        int rc = run_one(seed, fork_it, why, sizeof why);
        char work[700], logp[700];
        snprintf(work, sizeof work, "%s/work-%llu.img", g_fuzzdir, (unsigned long long)seed);
        snprintf(logp, sizeof logp, "%s/log-%llu.txt", g_fuzzdir, (unsigned long long)seed);
        if (rc == 0) {
            int bits = atoi(why + 3);
            st_probe += bits & 1; st_ro += (bits >> 1) & 1; st_rw += (bits >> 2) & 1;
            unlink(work); unlink(logp);
        }
        else if (rc < 0) { harness_err++; }
        else {
            fails++;
            printf("FAIL seed=%llu sector=%u: %s\n      mutations: %s\n      image kept: %s  log: %s\n",
                   (unsigned long long)seed, g_sectors[seed & 1], why, g_desc, work, logp);
        }
        if ((i + 1) % 50 == 0) printf("  ... %d/%d iterations, %d failures\n", i + 1, iters, fails);
    }
    printf("reached: probe ok %d, read-only mount ok %d, read/write mount ok %d (of %d)\n", st_probe, st_ro, st_rw, iters);
    printf("structured mutations applied:");
    for (unsigned i = 0; i < NOPS; i++) printf(" %s=%u", g_ops[i].name, g_opcount[i]);
    printf("\n");
    printf("FUZZ SUMMARY: %d iterations, %d failures, %d harness errors (base seed %llu)\n", iters, fails,
           harness_err, (unsigned long long)base);
    return fails || harness_err ? 1 : 0;
}
