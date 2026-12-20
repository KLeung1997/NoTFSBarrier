/*
 * Device-bytes equivalence: runs one fixed, deterministic workload through the
 * bridge on a copy of a base image and prints the SHA-256 of the whole image
 * afterwards. scripts/test-engine.sh builds this twice (caches compiled in, and
 * -DNB_NO_CACHE), runs both under the frozen clock of fixedclock.c and requires
 * identical hashes: the caches (block cache, held inode, read-ahead, allocator
 * cursor seeding, merged unaligned writes) must not change a single byte on the
 * device. Usage: equiv_engine <root> <sector> <base-image> <work-image> <mode>
 * mode "plain": fresh image; "full": first 75% of the volume allocated and ~650 MFT
 * records used, so the allocator-cursor seeds are exercised.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "harness.h"
#include "prefill.h"
#include <sys/clonefile.h>

int g_checks, g_fails;
const char *g_root;
char g_imgdir[512];

#define MiB (1ull << 20)
#define MUST(x) do { int _e = (x); if (_e) { printf("EQUIV FATAL %s:%d %s -> %d\n", __FILE__, __LINE__, #x, _e); exit(2); } } while (0)

/*
 * SHA-256 of the image with NTFS multi-sector protection undone. Every "FILE" /
 * "INDX" record carries an update sequence number that libntfs-3g increments on
 * each write of that record; fewer record writes (the point of the held inode)
 * leave a different USN, which is only a torn-write detector with no meaning. So
 * each protected record is hashed in its de-protected form with the USN zeroed.
 * Everything else (all cluster data, bitmaps, every field of every record) is
 * compared byte for byte.
 */
static void hash_file(const char *path)
{
    int fd = open(path, O_RDONLY);
    struct stat st;
    fstat(fd, &st);
    uint8_t *img = malloc((size_t)st.st_size);
    for (size_t done = 0; done < (size_t)st.st_size;) {
        ssize_t r = pread(fd, img + done, (size_t)st.st_size - done, (off_t)done);
        if (r <= 0) { printf("EQUIV FATAL read\n"); exit(2); }
        done += (size_t)r;
    }
    close(fd);
    size_t norm = 0;
    for (size_t o = 0; o + 512 <= (size_t)st.st_size; o += 512) {
        if (memcmp(img + o, "FILE", 4) && memcmp(img + o, "INDX", 4))
            continue;
        unsigned usa = img[o + 4] | img[o + 5] << 8, cnt = img[o + 6] | img[o + 7] << 8;
        if (cnt < 2 || cnt > 17 || usa < 40 || usa + 2 * cnt > 512 || o + (size_t)(cnt - 1) * 512 > (size_t)st.st_size)
            continue;
        /* Every sector end must equal the record's update sequence number: a torn or
         * mismatched record is a failure of the run, not something to hash as if good. */
        for (unsigned i = 1; i < cnt; i++) {
            const uint8_t *sec_end = img + o + (size_t)i * 512 - 2;
            if (sec_end[0] != img[o + usa] || sec_end[1] != img[o + usa + 1]) {
                printf("EQUIV FATAL torn/mismatched protected record at byte %zu (sector %u of %u): "
                       "sector end %02x%02x, update sequence number %02x%02x\n", o, i, cnt,
                       sec_end[1], sec_end[0], img[o + usa + 1], img[o + usa]);
                exit(2);
            }
        }
        for (unsigned i = 1; i < cnt; i++) {
            uint8_t *sec_end = img + o + (size_t)i * 512 - 2;
            sec_end[0] = img[o + usa + 2 * i];
            sec_end[1] = img[o + usa + 2 * i + 1];
        }
        img[o + usa] = img[o + usa + 1] = 0;
        for (unsigned i = 1; i < cnt; i++)
            img[o + usa + 2 * i] = img[o + usa + 2 * i + 1] = 0;
        norm++;
    }
    uint8_t d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    for (size_t o = 0; o < (size_t)st.st_size; o += 1 << 20)
        CC_SHA256_Update(&c, img + o, (CC_LONG)((size_t)st.st_size - o < (1 << 20) ? (size_t)st.st_size - o : (1 << 20)));
    CC_SHA256_Final(d, &c);
    free(img);
    printf("normalized %zu protected records\n", norm);
    printf("HASH ");
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) printf("%02x", d[i]);
    printf("\n");
}

struct fent { char name[64]; nb_ref ref, dir; bool live; };

int main(int argc, char **argv)
{
    if (argc < 6) return 2;
    g_root = argv[1];
    uint32_t S = (uint32_t)atoi(argv[2]);
    const char *base = argv[3], *work = argv[4];
    bool full = !strcmp(argv[5], "full");
    snprintf(g_imgdir, sizeof g_imgdir, "%s/build/test-images", g_root);
    if (access(base, F_OK)) {                   /* the first variant creates the shared base image */
        MUST(make_image(base, S, 1024 * MiB, "EQUIV"));
        if (full) {                             /* first 75% of the clusters allocated, ~650 MFT records in use */
            prefill_bitmap(base, 0.0, 0.75, false);
            sess b;
            MUST(sess_mount(&b, base, S, true, true));
            for (int i = 0; i < 650; i++) {
                char nm[32]; nb_attr a;
                snprintf(nm, sizeof nm, "pre-%04d", i);
                MUST(mk_file(b.vol, nb_root(b.vol), nm, &a));
            }
            MUST(sess_unmount(&b));
        }
    }
    MUST(copy_image(base, work));
    sess s;
    MUST(sess_mount(&s, work, S, true, true));
    if (s.info.ro_reason != NB_RO_NONE) { printf("EQUIV FATAL not rw\n"); return 2; }
    nb_volume *v = s.vol;
    uint64_t rng = 0xC0FFEE;
    enum { NF = 24, ND = 4 };
    nb_ref dirs[ND];
    struct fent f[NF];
    memset(f, 0, sizeof f);
    for (int i = 0; i < ND; i++) {
        char nm[16]; nb_attr a;
        snprintf(nm, sizeof nm, "dir%d", i);
        MUST(mk_dir(v, nb_root(v), nm, &a));
        dirs[i] = a.ref;
    }
    static uint8_t buf[2 * MiB + 100], rd[2 * MiB + 100];
    static const size_t sizes[] = { 1, 7, 100, 511, 512, 513, 3000, 4095, 4096, 4097, 65536, 65543, 300000, 1048576, 1048579 };
    for (int step = 0; step < 1500; step++) {
        int k = (int)(rng_next(&rng) % NF);
        struct fent *e = &f[k];
        unsigned op = (unsigned)(rng_next(&rng) % 100);
        if (!e->live) {
            nb_attr a;
            e->dir = dirs[rng_next(&rng) % ND];
            snprintf(e->name, sizeof e->name, "file-%02d-%d", k, step);
            MUST(mk_file(v, e->dir, e->name, &a));
            e->ref = a.ref; e->live = true;
            continue;
        }
        size_t d = 0;
        if (op < 55) {                          /* write */
            size_t n = sizes[rng_next(&rng) % (sizeof sizes / sizeof sizes[0])];
            uint64_t off = rng_next(&rng) % 3 == 0 ? 0 : rng_next(&rng) % (3 * MiB);
            fill_rand(buf, n, (uint64_t)step);
            MUST(nb_write(v, e->ref, off, buf, n, &d));
        } else if (op < 65) {                   /* read */
            nb_attr a;
            MUST(nb_getattr(v, e->ref, &a));
            MUST(nb_read(v, e->ref, rng_next(&rng) % (a.size + 1), rd, sizes[rng_next(&rng) % 10], &d));
        } else if (op < 72) {
            MUST(nb_truncate(v, e->ref, rng_next(&rng) % (2 * MiB)));
        } else if (op < 80) {
            nb_attr a;
            MUST(nb_getattr(v, e->ref, &a));
            MUST(nb_lookup(v, e->dir, e->name, &a, NULL));
        } else if (op < 86) {                   /* rename, possibly across directories */
            char nn[64];
            nb_ref nd = dirs[rng_next(&rng) % ND];
            snprintf(nn, sizeof nn, "renamed-%02d-%d", k, step);
            MUST(nb_rename(v, e->dir, e->name, e->ref, nd, nn, false));
            e->dir = nd; snprintf(e->name, sizeof e->name, "%s", nn);
        } else if (op < 90) {
            MUST(nb_remove(v, e->dir, e->name, e->ref));
            e->live = false;
        } else if (op < 93) {
            struct timespec t = { 1600000000 + (time_t)(rng_next(&rng) % 100000), 0 };
            MUST(nb_set_times(v, e->ref, &t, &t, &t));
        } else if (op < 96) {
            struct dirlist dl = { 0 };
            MUST(nb_readdir(v, e->dir, collect_cb, &dl));
            free(dl.names); free(dl.refs); free(dl.types);
        } else {
            MUST(nb_sync(v));
        }
    }
    MUST(sess_unmount(&s));
    printf("EQUIV ok: %ld device writes, %llu bytes written\n", s.im.writes, (unsigned long long)s.im.wbytes);
    hash_file(work);
    return 0;
}
