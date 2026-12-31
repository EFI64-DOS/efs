// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#ifndef EFI64DOS_EFS_H
#define EFI64DOS_EFS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EFS_MAGIC 0x31534645ULL
#define EFS_BLOCK_SIZE 4096u
#define EFS_RING_BLOCKS 1024u
enum { EFS_CLEAN = 0, EFS_DIRTY = 1 };
#define EFS_NAME_MAX 55u
#define EFS_ROOT 1u
#define EFS_INLINE 8u
#define EFS_EXTRA 170u

enum { EFS_FREE = 0, EFS_FILE = 1, EFS_DIR = 2, EFS_SYMLINK = 3 };
enum {
    EFS_OK = 0, EFS_INVALID = -1, EFS_IO = -2, EFS_CORRUPT = -3,
    EFS_NOMEM = -4, EFS_FULL = -5, EFS_NOTFOUND = -6, EFS_EXISTS = -7,
    EFS_NOTDIR = -8, EFS_ISDIR = -9, EFS_NOTEMPTY = -10, EFS_READONLY = -11,
    EFS_FRAGMENTED = -12, EFS_NAMETOOLONG = -13
};

// EFS1 on-disk records. All integer fields are little-endian.
#pragma pack(push, 1)
typedef struct {
    uint64_t magic, total_blocks, free_blocks;
    uint64_t bitmap_start_blk, bitmap_blocks;
    uint64_t inode_table_blk, inode_count, data_start_blk;
    uint8_t reserved[8]; // volume identifier
    char journal_magic[8];
    uint32_t journal_state, journal_head;
    uint64_t journal_seq;
    uint8_t padding[4000];
} EfsSuperblock;

typedef struct {
    uint64_t logical_blk, physical_blk, block_count;
} EfsExtent;

typedef struct {
    uint32_t mode, extent_count;
    uint64_t size_bytes, allocated_blocks, indirect_ext_blk;
    uint64_t created_ts, modified_ts;
    uint32_t uid, gid;
    uint16_t permissions, flags;
    uint32_t extra_links; // regular files only, zero for original single-name inodes
    EfsExtent extents[EFS_INLINE];
} EfsInode;

typedef struct {
    uint32_t inode_num;
    uint16_t name_len;
    uint8_t file_type, reserved;
    char name[EFS_NAME_MAX + 1];
} EfsDirEntry;

typedef struct {
    uint64_t count;
    EfsExtent extents[EFS_EXTRA];
    uint8_t reserved[8];
} EfsIndirect;
#pragma pack(pop)

// Each callback transfers one complete block and returns zero on success.
// A null write callback mounts read-only. The timestamp callback is optional.
typedef struct {
    void *context;
    uint64_t blocks;
    int (*read)(void *, uint64_t block, void *data);
    int (*write)(void *, uint64_t block, const void *data);
    uint64_t (*now)(void *);
    // Durable write barrier. Required on writable journaled volumes.
    int (*flush)(void *);
} EfsDevice;

typedef struct Efs Efs;

// 0 legacy/volatile, 1 clean journal, 2 recovered transaction
int efs_journal_status(const Efs *fs);
int efs_format(const EfsDevice *device, uint32_t inode_count);
/* Size-constrained optical media use the 33-block journal. */
int efs_format_compact(const EfsDevice *device, uint32_t inode_count);
int efs_mount(Efs **result, const EfsDevice *device);
void efs_unmount(Efs *fs);
const EfsSuperblock *efs_info(const Efs *fs);
const char *efs_error(int result);

enum { EFS_PERMISSIONS=1, EFS_IMMUTABLE=2 };
int efs_setattr(Efs *fs,const char *path,uint32_t uid,uint32_t gid,uint16_t permissions);
int efs_create_as(Efs *fs,const char *path,uint32_t mode,uint32_t uid,uint32_t gid,uint16_t permissions);
int efs_set_mtime(Efs *fs, const char *path, uint64_t seconds);
int efs_touch(Efs *fs, const char *path);
int efs_link(Efs *fs,const char *src,const char *dest);
int efs_symlink(Efs *fs, const char *target, const char *path);
int efs_lstat(Efs *fs, const char *path, EfsInode *out);
int efs_stat(Efs *fs, const char *path, EfsInode *out);
int efs_stat_id(Efs *fs, const char *path, EfsInode *out, uint32_t *id);
int efs_create(Efs *fs, const char *path, uint32_t mode);
// Prefer exact spellings, with ASCII case folding for DOS callers.
void efs_dos_lookup(Efs *fs);
int efs_rename(Efs *fs, const char *src, const char *dst);
int efs_remove(Efs *fs, const char *path);
// Initialize cursor to zero. Returns 1 for an entry, 0 at end or a negative error.
int efs_readdir(Efs *fs, const char *path, uint64_t *cursor, EfsDirEntry *out);
int efs_read(Efs *fs, const char *path, uint64_t offset, void *data,
             size_t length, size_t *bytes_read);
// Write at or before EOF. A successful write transfers the entire request.
int efs_write(Efs *fs, const char *path, uint64_t offset, const void *data, size_t length);
int efs_truncate(Efs *fs, const char *path, uint64_t size);

#ifdef __cplusplus
}
#endif
#endif
