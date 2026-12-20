/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>

#include "ntfs-3g/types.h"
#include "ntfs-3g/layout.h"
#include "ntfs-3g/device.h"
#include "ntfs-3g/volume.h"
#include "ntfs-3g/dir.h"
#include "ntfs-3g/inode.h"
#include "ntfs-3g/attrib.h"
#include "ntfs-3g/logfile.h"
#include "ntfs-3g/unistr.h"
#include "ntfs-3g/cache.h"
#include "ntfs-3g/logging.h"
#include "unsafe_images.h"

struct fdev { int fd; };
#define FD(d) (((struct fdev *)(d)->d_private)->fd)
static int f_open(struct ntfs_device *d, int fl) { (void)fl; NDevSetOpen(d); return 0; }
static int f_close(struct ntfs_device *d) { NDevClearOpen(d); return 0; }
static s64 f_seek(struct ntfs_device *d, s64 o, int w) { return lseek(FD(d), o, w); }
static s64 f_read(struct ntfs_device *d, void *b, s64 n) { return read(FD(d), b, n); }
static s64 f_write(struct ntfs_device *d, const void *b, s64 n) { return write(FD(d), b, n); }
static s64 f_pread(struct ntfs_device *d, void *b, s64 n, s64 o) { return pread(FD(d), b, n, o); }
static s64 f_pwrite(struct ntfs_device *d, const void *b, s64 n, s64 o) { return pwrite(FD(d), b, n, o); }
static int f_sync(struct ntfs_device *d) { return fsync(FD(d)); }
static int f_stat(struct ntfs_device *d, struct stat *s) { return fstat(FD(d), s); }
static int f_ioctl(struct ntfs_device *d, unsigned long r, void *a) { (void)r; (void)a; errno = ENOTTY; return -1; }
static struct ntfs_device_operations fops = { f_open, f_close, f_seek, f_read, f_write,
                                              f_pread, f_pwrite, f_sync, f_stat, f_ioctl };

static ntfs_volume *lib_open(const char *path, struct fdev *fd, unsigned long flags)
{
    ntfs_log_set_handler(ntfs_log_handler_null);
    fd->fd = open(path, O_RDWR);
    if (fd->fd < 0) return NULL;
    struct ntfs_device *dev = ntfs_device_alloc(path, 0, &fops, fd);
    if (!dev) { close(fd->fd); return NULL; }
    ntfs_volume *v = ntfs_device_mount(dev, flags);
    if (!v) { int e = errno; ntfs_device_free(dev); close(fd->fd); errno = e; return NULL; }
    ntfs_create_lru_caches(v);
    return v;
}

int ui_set_dirty_flag(const char *path)
{
    struct fdev fd;
    ntfs_volume *v = lib_open(path, &fd, 0);
    if (!v) return errno ? errno : EIO;
    int r = ntfs_volume_write_flags(v, v->flags | VOLUME_IS_DIRTY);
    int e = r ? errno : 0;
    if (ntfs_umount(v, 0) && !e) e = errno;
    close(fd.fd);
    return e;
}

static void fixup(u8 *page, int usn)
{
    RESTART_PAGE_HEADER *h = (RESTART_PAGE_HEADER *)page;
    le16 *usa = (le16 *)(page + le16_to_cpu(h->usa_ofs));
    usa[0] = cpu_to_le16(usn);
    for (int i = 0; i < 8; i++) {
        le16 *tail = (le16 *)(page + 512 * (i + 1) - 2);
        usa[i + 1] = *tail;
        *tail = cpu_to_le16(usn);
    }
}

int ui_make_journal_unclean(const char *path, int major, int minor)
{
    struct fdev fd;
    ntfs_volume *v = lib_open(path, &fd, 0);
    if (!v) return errno ? errno : EIO;
    int err = 0;
    ntfs_inode *ni = ntfs_inode_open(v, FILE_LogFile);
    ntfs_attr *na = ni ? ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0) : NULL;
    if (!na) { err = errno ? errno : EIO; goto out; }
    s64 fsize = na->data_size;
    u8 page[4096];
    memset(page, 0, sizeof page);
    RESTART_PAGE_HEADER *h = (RESTART_PAGE_HEADER *)page;
    memcpy(&h->magic, "RSTR", 4);
    h->usa_ofs = cpu_to_le16(0x1E);
    h->usa_count = cpu_to_le16(9);
    h->system_page_size = cpu_to_le32(4096);
    h->log_page_size = cpu_to_le32(4096);
    h->restart_area_offset = cpu_to_le16(0x30);
    h->minor_ver = cpu_to_sle16(minor);
    h->major_ver = cpu_to_sle16(major);
    RESTART_AREA *ra = (RESTART_AREA *)(page + 0x30);
    ra->current_lsn = cpu_to_sle64(0x5000);
    ra->log_clients = cpu_to_le16(1);
    ra->client_free_list = LOGFILE_NO_CLIENT;
    ra->client_in_use_list = cpu_to_le16(0);
    ra->flags = cpu_to_le16(0);                 /* RESTART_VOLUME_IS_CLEAN not set */
    int bits = 0;
    for (u64 f = (u64)fsize; f; f >>= 1) bits++;
    ra->seq_number_bits = cpu_to_le32(67 - bits);
    u16 ca = (u16)((sizeof(RESTART_AREA) + 7) & ~7);
    ra->client_array_offset = cpu_to_le16(ca);
    ra->restart_area_length = cpu_to_le16(ca + sizeof(LOG_CLIENT_RECORD));
    ra->file_size = cpu_to_sle64(fsize);
    ra->log_record_header_length = cpu_to_le16(0x30);
    ra->log_page_data_offset = cpu_to_le16(0x40);
    LOG_CLIENT_RECORD *cr = (LOG_CLIENT_RECORD *)((u8 *)ra + ca);
    cr->oldest_lsn = cpu_to_sle64(0x4000);
    cr->client_restart_lsn = cpu_to_sle64(0x5000);
    cr->prev_client = LOGFILE_NO_CLIENT;
    cr->next_client = LOGFILE_NO_CLIENT;
    cr->client_name_length = cpu_to_le32(8);
    cr->client_name[0] = cpu_to_le16('N'); cr->client_name[1] = cpu_to_le16('T');
    cr->client_name[2] = cpu_to_le16('F'); cr->client_name[3] = cpu_to_le16('S');
    fixup(page, 1);
    if (ntfs_attr_pwrite(na, 0, 4096, page) != 4096 ||
        ntfs_attr_pwrite(na, 4096, 4096, page) != 4096) { err = EIO; goto out; }
    /* prove it is a *valid* restart structure that is *not clean* */
    RESTART_PAGE_HEADER *rp = NULL;
    NVolClearLogFileEmpty(v);
    if (!ntfs_check_logfile(na, &rp) || !rp) { err = EINVAL; goto out; }
    if (ntfs_is_logfile_clean(na, rp) && !(major == 2 && minor == 0)) err = EINVAL;
    free(rp);
out:
    if (na) ntfs_attr_close(na);
    if (ni && ntfs_inode_close(ni) && !err) err = errno;
    if (ntfs_umount(v, 0) && !err) err = errno;
    close(fd.fd);
    return err;
}

int ui_add_file_flags(const char *path, const char *name, uint32_t bits)
{
    struct fdev fd;
    ntfs_volume *v = lib_open(path, &fd, 0);
    if (!v) return errno ? errno : EIO;
    int err = 0;
    ntfs_inode *root = ntfs_inode_open(v, FILE_root);
    if (!root) { err = errno; goto out; }
    u64 m = ntfs_inode_lookup_by_mbsname(root, name);
    if (m == (u64)-1) { err = ENOENT; ntfs_inode_close(root); goto out; }
    ntfs_inode *ni = ntfs_inode_open(v, MREF(m));
    if (!ni) { err = errno; ntfs_inode_close(root); goto out; }
    ni->flags |= cpu_to_le32(bits);
    NInoFileNameSetDirty(ni);
    NInoSetDirty(ni);
    if (ntfs_inode_close(ni)) err = errno;
    if (ntfs_inode_close(root) && !err) err = errno;
out:
    if (ntfs_umount(v, 0) && !err) err = errno;
    close(fd.fd);
    return err;
}

int ui_file_digest(const char *path, unsigned char out[32])
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return errno;
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    static unsigned char buf[1 << 20];
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0) CC_SHA256_Update(&c, buf, (CC_LONG)r);
    int e = r < 0 ? errno : 0;
    close(fd);
    CC_SHA256_Final(out, &c);
    return e;
}

/* ---- name-level builders (case variants, hard links) --------------------- */

static int ascii_ucs(const char *s, ntfschar *u)
{
    int n = 0;
    for (; *s; s++) u[n++] = cpu_to_le16((u16)(unsigned char)*s);
    return n;
}

/* Create `name` (ASCII) in directory `dirpath` exactly as spelled, with no
 * collision check at all (the bridge itself refuses colliding creates). */
int ui_create(const char *path, const char *dirpath, const char *name, int is_dir)
{
    struct fdev fd;
    ntfs_volume *v = lib_open(path, &fd, 0);
    if (!v) return errno ? errno : EIO;
    int err = 0;
    ntfschar u[256];
    int n = ascii_ucs(name, u);
    ntfs_inode *d = ntfs_pathname_to_inode(v, NULL, dirpath);
    if (!d) { err = errno ? errno : EIO; goto out; }
    ntfs_inode *ni = ntfs_create(d, const_cpu_to_le32(0), u, (u8)n, is_dir ? S_IFDIR : S_IFREG);
    if (!ni) {
        err = errno ? errno : EIO;
    } else {
        NInoSetDirty(ni);
        if (ntfs_inode_close_in_dir(ni, d)) err = errno ? errno : EIO;
    }
    if (ntfs_inode_close(d) && !err) err = errno ? errno : EIO;
out:
    if (ntfs_umount(v, 0) && !err) err = errno;
    close(fd.fd);
    return err;
}

/* Add the hard link `newname` in `newdir` to the file at `existing` (a path). */
int ui_link(const char *path, const char *existing, const char *newdir, const char *newname)
{
    struct fdev fd;
    ntfs_volume *v = lib_open(path, &fd, 0);
    if (!v) return errno ? errno : EIO;
    int err = 0;
    ntfschar u[256];
    int n = ascii_ucs(newname, u);
    ntfs_inode *d = ntfs_pathname_to_inode(v, NULL, newdir);
    ntfs_inode *ni = ntfs_pathname_to_inode(v, NULL, existing);
    if (!d || !ni) { err = errno ? errno : EIO; goto out; }
    if (ntfs_link(ni, d, u, (u8)n)) err = errno ? errno : EIO;
out:
    /* directory first: the new FILE_NAME sync needs it indexed */
    if (d && ntfs_inode_close(d) && !err) err = errno ? errno : EIO;
    if (ni && ntfs_inode_close(ni) && !err) err = errno ? errno : EIO;
    if (ntfs_umount(v, 0) && !err) err = errno;
    close(fd.fd);
    return err;
}

/* Independent read of the on-disk volume dirty flag (read-only library mount;
 * the file may be in use by a bridge session). 1 = set, 0 = clear, <0 = -errno. */
int ui_read_dirty_flag(const char *path)
{
    struct fdev fd;
    ntfs_volume *v = lib_open(path, &fd, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    if (!v) return -(errno ? errno : EIO);
    int r = (v->flags & VOLUME_IS_DIRTY) ? 1 : 0;
    ntfs_umount(v, 0);
    close(fd.fd);
    return r;
}

/* ---- crafted index loop -------------------------------------------------- */

static void indx_fix(uint8_t *blk, int encode)
{
    uint16_t uo, uc;
    memcpy(&uo, blk + 4, 2); memcpy(&uc, blk + 6, 2);
    for (int i = 1; i < uc; i++) {
        uint8_t *tail = blk + i * 512 - 2;
        if (encode) { memcpy(blk + uo + 2 * i, tail, 2); memcpy(tail, blk + uo, 2); }
        else memcpy(tail, blk + uo + 2 * i, 2);
    }
}

/* Every 4 KiB INDX block that contains the UTF-16 spelling of `name` (an ASCII
 * string) gets its last entry rewritten into a non-leaf entry whose child VCN is
 * the block's own VCN, and the block marked as an index node (index header flag
 * 1). A lookup that sorts after all entries of that block then descends into
 * itself for ever in an unpatched libntfs-3g. Multi-sector protection is undone
 * and redone around the edit. Returns the number of blocks patched (0 = none
 * found, <0 = -errno). Deterministic: depends only on the image bytes. */
int ui_make_index_loop(const char *path, const char *name)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) return -errno;
    uint8_t needle[512]; size_t nn = 0;
    for (const char *p = name; *p; p++) { needle[nn++] = (uint8_t)*p; needle[nn++] = 0; }
    struct stat st;
    if (fstat(fd, &st)) { int e = errno; close(fd); return -e; }
    int done = 0, err = 0;
    uint8_t blk[4096], tmp[4096];
    for (off_t off = 0; off + 4096 <= st.st_size; off += 512) {
        if (pread(fd, blk, 4, off) != 4 || memcmp(blk, "INDX", 4)) continue;
        if (pread(fd, blk, 4096, off) != 4096) { err = EIO; break; }
        memcpy(tmp, blk, sizeof tmp);
        indx_fix(tmp, 0);
        if (!memmem(tmp, sizeof tmp, needle, nn)) continue;
        int64_t vcn; uint32_t eo, il, al;
        memcpy(&vcn, tmp + 0x10, 8); memcpy(&eo, tmp + 0x18, 4);
        memcpy(&il, tmp + 0x1c, 4); memcpy(&al, tmp + 0x20, 4);
        uint32_t e = 0x18 + eo;
        for (;;) {
            uint16_t ln; memcpy(&ln, tmp + e + 8, 2);
            if (ln < 16 || e + ln > 4096) { err = EINVAL; break; }
            if (tmp[e + 12] & 2) break;
            e += ln;
        }
        if (err) break;
        if (il + 8 > al || e + 0x18 > 4096) { err = ENOSPC; break; }
        uint16_t nl = 0x18;
        memcpy(tmp + e + 8, &nl, 2);
        tmp[e + 12] |= 1;
        memcpy(tmp + e + 0x10, &vcn, 8);
        il += 8; memcpy(tmp + 0x1c, &il, 4);
        tmp[0x24] = 1;
        indx_fix(tmp, 1);
        if (pwrite(fd, tmp, 4096, off) != 4096) { err = EIO; break; }
        done++;
        off += 4096 - 512;
    }
    close(fd);
    return err ? -err : done;
}

/* Data sizes recorded by every $FILE_NAME structure on the image whose name is `name`
 * (ASCII): the one in the file's MFT record and the copy in its parent's index.
 * Raw scan, independent of any library. Returns the number found (<= max), <0 = -errno. */
int ui_filename_sizes(const char *path, const char *name, uint64_t *out, int max)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    uint8_t needle[256]; size_t nn = 0, ln = strlen(name);
    for (const char *p = name; *p; p++) { needle[nn++] = (uint8_t)*p; needle[nn++] = 0; }
    struct stat st;
    if (fstat(fd, &st)) { int e = errno; close(fd); return -e; }
    size_t win = 4u << 20;
    uint8_t *buf = malloc(win + nn);
    int found = 0;
    for (off_t off = 0; off < st.st_size && buf; off += (off_t)win) {
        ssize_t r = pread(fd, buf, win + nn, off);
        if (r <= 0) break;
        for (const uint8_t *q = buf; q + nn <= buf + r; q++) {
            q = memmem(q, (size_t)(buf + r - q), needle, nn);
            if (!q) break;
            if (off + (q - buf) >= (off_t)0x42 + 0 && q - buf >= 0x42 && q[-2] == ln && found < max) {
                uint64_t sz; memcpy(&sz, q - 0x12, 8);
                out[found++] = sz;
            }
        }
    }
    free(buf); close(fd);
    return found;
}
