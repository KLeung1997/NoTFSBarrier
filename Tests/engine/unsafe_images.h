/* Builders for unsafe-state test images, using libntfs-3g directly (NOT the bridge).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNSAFE_IMAGES_H
#define UNSAFE_IMAGES_H
#include <stdint.h>

/* Set VOLUME_IS_DIRTY in $Volume (what Windows does while a volume is mounted). */
int ui_set_dirty_flag(const char *path);
/* Replace both $LogFile restart pages by valid ones that say "not shut down
 * cleanly" (client in use, RESTART_VOLUME_IS_CLEAN clear). major/minor = 1/1
 * is an ordinary unclean journal; 2/0 is the Windows 8+ Fast Startup /
 * cached-metadata marker. Verifies with ntfs_check_logfile/ntfs_is_logfile_clean. */
int ui_make_journal_unclean(const char *path, int major, int minor);
/* OR extra FILE_ATTRIBUTE_* bits into the standard information of a file in
 * the root directory (flag-only simulation of compressed/encrypted/reparse). */
int ui_add_file_flags(const char *path, const char *name, uint32_t attr_bits);
/* SHA-256-free whole-file digest helper for "image unchanged" checks. */
int ui_file_digest(const char *path, unsigned char out[32]);
/* Create a file/directory by libntfs-3g directly, case-sensitively (no collision check). */
int ui_create(const char *path, const char *dirpath, const char *name, int is_dir);
/* Add a hard link (libntfs-3g directly). */
int ui_link(const char *path, const char *existing, const char *newdir, const char *newname);
/* On-disk volume dirty flag read independently: 1 set, 0 clear, <0 -errno. */
int ui_read_dirty_flag(const char *path);
/* Make the INDX block(s) holding `name` loop onto themselves (see unsafe_images.c). */
int ui_make_index_loop(const char *path, const char *name);
/* Data sizes recorded by each $FILE_NAME structure named `name` on the image (raw scan). */
int ui_filename_sizes(const char *path, const char *name, uint64_t *out, int max);
#endif
