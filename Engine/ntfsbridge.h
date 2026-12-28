/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ntfsbridge.h — C contract between the FSKit extension (Swift) and libntfs-3g.
 *
 * This file is part of NoTFSBarrier and is licensed GPL-2.0-or-later, because it
 * is linked with libntfs-3g (GPL-2.0-or-later).
 *
 * Rules of the contract:
 *  - Every function returns 0 on success or a positive errno value. Nothing is
 *    reported as success unless libntfs-3g completed it (one documented
 *    exception: the deferred metadata of nb_write, see there).
 *  - NOT thread safe. libntfs-3g has no locking; the caller must serialize ALL
 *    calls for a given nb_volume (and nb_probe/nb_mount globally).
 *  - Names are NUL-terminated UTF-8, passed through unchanged (no Unicode
 *    normalization here; the caller decides). Invalid UTF-8 -> EILSEQ.
 *  - The bridge never repairs, replays or resets anything on the volume and
 *    never passes NTFS_MNT_RECOVER or NTFS_MNT_IGNORE_HIBERFILE.
 *  - All volume contents are untrusted input.
 */
#ifndef NTFSBRIDGE_H
#define NTFSBRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Block device supplied by the caller -------------------------------- */

/*
 * The bridge only ever calls pread/pwrite with offset and len that are
 * multiples of sector_size and lie inside [0, size_bytes). It does the
 * bounce-buffering for libntfs-3g's unaligned requests itself. Callbacks
 * return 0 after transferring exactly len bytes, or a positive errno.
 * The bridge never opens a path or a file descriptor on its own.
 */
typedef struct nb_device {
    void    *ctx;
    int    (*pread)(void *ctx, void *buf, uint64_t offset, size_t len);
    int    (*pwrite)(void *ctx, const void *buf, uint64_t offset, size_t len);
    int    (*sync)(void *ctx);          /* flush device caches; may be a no-op */
    uint64_t size_bytes;
    uint32_t sector_size;               /* power of two, >= 512 */
    bool     writable;                  /* false: bridge never calls pwrite */
} nb_device;

/* ---- Mounting ------------------------------------------------------------ */

typedef struct nb_volume nb_volume;

/* Why a volume is read-only. NB_RO_NONE means it is mounted read/write. */
typedef enum nb_ro_reason {
    NB_RO_NONE = 0,
    NB_RO_REQUESTED,        /* caller asked for read-only */
    NB_RO_DEVICE,           /* device is not writable */
    NB_RO_DIRTY_FLAG,       /* volume dirty flag set (needs chkdsk on Windows) */
    NB_RO_UNCLEAN_JOURNAL,  /* $LogFile not clean (unsafe removal) */
    NB_RO_HIBERNATED        /* hibernated, or Windows Fast Startup metadata */
} nb_ro_reason;

typedef struct nb_volume_info {
    char     label[256];    /* UTF-8, may be empty */
    uint64_t serial;        /* NTFS volume serial number */
    uint32_t cluster_size;
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint8_t  ntfs_major, ntfs_minor;
    nb_ro_reason ro_reason;
} nb_volume_info;

/*
 * Identify an NTFS volume without modifying it (read-only, no-modification
 * mount, then unmount). ENOTSUP/EINVAL-class errors mean "not NTFS";
 * EIO means it looks like NTFS but is corrupt. Performs zero writes.
 */
int nb_probe(const nb_device *dev, nb_volume_info *info);

/*
 * Mount. Always inspects the volume read-only first. Read/write is granted
 * only if want_rw, the device is writable, the dirty flag is clear, the
 * journal is clean and the volume is not hibernated; otherwise the volume is
 * mounted read-only and info->ro_reason says why (a hibernation check that
 * itself fails also means read-only, NB_RO_HIBERNATED). Corrupt or
 * unrecognized volumes fail (no mount at all). *dev is copied.
 *
 * In-use marker: after a successful read/write mount the bridge sets the NTFS
 * volume dirty flag on disk, and a clean nb_unmount clears it again. If the
 * drive is unplugged or the process dies mid-session the flag stays set, so
 * the next mount here is read-only (NB_RO_DIRTY_FLAG) and Windows offers
 * chkdsk. If setting the flag fails the volume is mounted read-only instead.
 * nb_unmount leaves the flag set when nb_has_failed() or the final flush fails.
 */
int nb_mount(const nb_device *dev, bool want_rw, nb_volume **out, nb_volume_info *info);

/* Flush everything and unmount. The handle is invalid afterwards even on error. */
int nb_unmount(nb_volume *vol);

/* Flush dirty metadata and data to the device, then call dev->sync. */
int nb_sync(nb_volume *vol);

/*
 * Write out any deferred metadata (see nb_write) without asking the device to
 * flush its cache. Cheap when nothing is pending. Callers should use this
 * when a file is closed after writing, so the window in which an unplug can
 * lose the last file's size and directory entry does not stay open while the
 * volume sits idle. Errors as for a deferred write: EIO and the failure latch.
 */
int nb_flush_metadata(nb_volume *vol);

/*
 * Bring a read/write volume to a state in which the device can be removed
 * without warning: write out deferred metadata, flush the library, ask the
 * device to flush its cache, then clear the in-use marker durably and flush
 * again. On success the on-disk volume is exactly what a clean unmount would
 * leave, and stays so until the next mutating call. That call (nb_create,
 * nb_remove, nb_rename, nb_write, nb_truncate, nb_set_times) first sets the
 * marker durably again BEFORE changing anything else (after its argument
 * checks; a call that then fails for an ordinary reason such as ENOENT leaves
 * the volume marked until the next quiesce); if it cannot set the marker it
 * returns EIO, performs nothing, and sets the failure latch.
 * No-op returning 0 on a read-only volume or when already quiescent.
 * EIO (latch set) if anything fails; the marker is then left SET (if the
 * failure came after the clear reached the device, all data was already
 * durable, so the volume is complete either way). Never clears the marker
 * once the latch is set.
 */
int nb_quiesce(nb_volume *vol);
/* 1 if the volume is read-only or currently quiescent (safe to remove), else 0. */
int nb_is_quiescent(nb_volume *vol);

/* Refresh capacity figures and state (cheap enough for statfs). */
int nb_volume_get_info(nb_volume *vol, nb_volume_info *info);

/* ---- Items ---------------------------------------------------------------- */

/*
 * An item is addressed by its full NTFS MFT reference (record number in the
 * low 48 bits, sequence number in the high 16). A reference whose record was
 * freed or reused fails with ESTALE or ENOENT instead of touching another file.
 */
typedef uint64_t nb_ref;
#define NB_ROOT_RECORD 5u               /* MFT record number of the root dir */

/* Returns the full reference of the root directory. */
nb_ref nb_root(nb_volume *vol);

typedef enum nb_type { NB_FILE = 1, NB_DIR = 2, NB_REPARSE = 3 } nb_type;

/* Subset of NTFS FILE_ATTRIBUTE_* flags reported in nb_attr.ntfs_flags. */
#define NB_FLAG_READONLY   0x0001u
#define NB_FLAG_HIDDEN     0x0002u
#define NB_FLAG_SYSTEM     0x0004u
#define NB_FLAG_COMPRESSED 0x0800u
#define NB_FLAG_ENCRYPTED  0x4000u
#define NB_FLAG_SPARSE     0x0200u

typedef struct nb_attr {
    nb_ref   ref;
    nb_ref   parent;        /* 0 if unknown */
    nb_type  type;          /* NB_REPARSE: symlink/junction/other reparse point */
    uint32_t ntfs_flags;
    uint32_t nlink;
    uint64_t size;          /* unnamed data stream; 0 for directories */
    uint64_t alloc_size;
    struct timespec btime, mtime, ctime, atime;
} nb_attr;

int nb_getattr(nb_volume *vol, nb_ref ref, nb_attr *out);

/*
 * Case-preserving lookup of one name in a directory. An entry whose stored
 * name matches `name` exactly always wins; only if there is none is the
 * NTFS $UpCase case-insensitive match used (volumes written by Linux or WSL
 * can hold "a" and "A" side by side, and each must resolve to itself).
 * Every name-taking function below resolves names the same way.
 * ENOENT if absent. NTFS metadata files ($MFT, ...) are never returned.
 * If stored_name is not NULL it receives the name exactly as stored on disk.
 */
#define NB_NAME_MAX 768                 /* 255 UTF-16 units as UTF-8, plus NUL */
int nb_lookup(nb_volume *vol, nb_ref dir, const char *name, nb_attr *out,
              char stored_name[NB_NAME_MAX]);

/*
 * Enumerate a whole directory from the start. Each entry is reported once
 * (DOS 8.3 alias names, "." / "..", NTFS metadata files and names that are
 * not valid UTF-16 are skipped). The callback returns 0 to continue or a
 * positive errno to abort, which nb_readdir then returns.
 */
typedef int (*nb_dirent_cb)(void *ctx, const char *name, nb_ref ref, nb_type type);
int nb_readdir(nb_volume *vol, nb_ref dir, nb_dirent_cb cb, void *ctx);

/*
 * Create a regular file or directory. EEXIST if any name matching
 * case-insensitively exists. EINVAL for names Windows cannot use
 * (reserved characters \ / : * ? " < > |, control characters, trailing dot or
 * space, CON/PRN/AUX/NUL/COM1..9/LPT1..9), ENAMETOOLONG over 255 UTF-16 units.
 */
int nb_create(nb_volume *vol, nb_ref dir, const char *name, bool is_dir, nb_attr *out);

/*
 * Remove one name. For a directory: ENOTEMPTY unless empty. `ref` must be the
 * item the caller believes the name refers to; ESTALE if it is something else.
 */
int nb_remove(nb_volume *vol, nb_ref dir, const char *name, nb_ref ref);

/*
 * Rename/move. If the destination exists: EEXIST unless `replace`; with
 * `replace` the destination is removed first (a non-empty directory gives
 * ENOTEMPTY and nothing changes; file-over-directory and directory-over-file
 * give EISDIR / ENOTDIR). Moving a directory into its own subtree gives
 * EINVAL. A rename that only changes case is supported. The item keeps its
 * nb_ref. Same name rules as nb_create. `src_ref` must be the item the caller
 * believes src_name refers to; ESTALE if it is something else. If source and
 * destination are two names of the same file (hard links) and do not differ
 * only by case, nothing is changed and 0 is returned (POSIX).
 * Not atomic across a crash or unplug: an interruption can leave a
 * ".nbtmp-xxxxxxxx" name or an extra hard link behind, never a lost file.
 * If the move itself completed but removing the replaced item's temporary
 * name failed, 0 is returned (the rename did happen) and the leftover is logged.
 */
int nb_rename(nb_volume *vol, nb_ref src_dir, const char *src_name, nb_ref src_ref,
              nb_ref dst_dir, const char *dst_name, bool replace);

/*
 * File data (unnamed stream). Reads past EOF return fewer bytes (0 at EOF).
 * Writes extend the file as needed; a short count with return 0 is possible
 * only if at least one byte was written, otherwise the errno (e.g. ENOSPC) is
 * returned. Encrypted files: EACCES for read and write. Compressed files:
 * read is supported, write/truncate give ENOTSUP. Directories: EISDIR.
 *
 * Deferred metadata: when nb_write returns 0 the file DATA and its cluster
 * allocation have been handed to the device, but the bridge keeps that one
 * file open, so its MFT record and directory entry (size, times) may be
 * written later: at the next call other than nb_read / nb_getattr /
 * nb_volume_get_info on the same volume, at nb_sync, or at nb_unmount.
 * All calls still observe the up-to-date size and times. If that deferred
 * write fails, the call that triggered it returns EIO WITHOUT performing its
 * own operation and the failure latch is set (nb_unmount then leaves the
 * in-use flag on the volume). Callers that need the metadata on the device
 * must call nb_sync.
 */
int nb_read(nb_volume *vol, nb_ref ref, uint64_t offset, void *buf, size_t len, size_t *done);
int nb_write(nb_volume *vol, nb_ref ref, uint64_t offset, const void *buf, size_t len, size_t *done);
int nb_truncate(nb_volume *vol, nb_ref ref, uint64_t size);

/* Set timestamps; NULL leaves a field unchanged. */
int nb_set_times(nb_volume *vol, nb_ref ref, const struct timespec *btime,
                 const struct timespec *mtime, const struct timespec *atime);

/*
 * True once a device write or sync has failed, or a device read has failed
 * on a read/write volume (e.g. the drive was unplugged). From then on every
 * modifying call fails with EIO; reads are still attempted.
 */
bool nb_has_failed(nb_volume *vol);

#ifdef __cplusplus
}
#endif
#endif /* NTFSBRIDGE_H */
