// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#define _FILE_OFFSET_BITS 64
#define _DEFAULT_SOURCE
#define FUSE_DARWIN_ENABLE_EXTENSIONS 0
#define FUSE_USE_VERSION 31
#include <fuse3/fuse.h>
#include "efs.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

// One mount per process. -s serializes callbacks against the shared bitmap.
static Efs *fs;
static int fd;
static off_t base;

static int read_block(void *ctx, uint64_t block, void *buf) {
    (void)ctx;
    return pread(fd, buf, EFS_BLOCK_SIZE, base + (off_t)(block * EFS_BLOCK_SIZE)) != EFS_BLOCK_SIZE;
}

static int flush_efs(void *ctx) { return ((void)ctx, fsync(fd)); }

static int write_block(void *ctx, uint64_t block, const void *buf) {
    (void)ctx;
    return pwrite(fd, buf, EFS_BLOCK_SIZE, base + (off_t)(block * EFS_BLOCK_SIZE)) != EFS_BLOCK_SIZE;
}

static uint64_t timestamp(void *ctx) {
    (void)ctx;
    return time(NULL);
}

static int result(int rc) {
    switch (rc) {
    case EFS_OK: return 0;
    case EFS_INVALID: return -EINVAL;
    case EFS_NOMEM: return -ENOMEM;
    case EFS_FRAGMENTED: case EFS_FULL: return -ENOSPC;
    case EFS_NOTFOUND: return -ENOENT;
    case EFS_EXISTS: return -EEXIST;
    case EFS_NOTDIR: return -ENOTDIR;
    case EFS_ISDIR: return -EISDIR;
    case EFS_NOTEMPTY: return -ENOTEMPTY;
    case EFS_READONLY: return -EROFS;
    case EFS_NAMETOOLONG: return -ENAMETOOLONG;
    default: return -EIO;
    }
}

static int attributes(const char *path, struct stat *st, struct fuse_file_info *fi) {
    (void)fi;
    EfsInode n;
    int rc = efs_lstat(fs, path, &n);
    if (rc) return result(rc);
    memset(st, 0, sizeof *st);
    st->st_mode = n.mode == EFS_SYMLINK ? S_IFLNK | 0777 : n.mode == EFS_DIR ? S_IFDIR | 0755 : S_IFREG | 0644;
    st->st_nlink = n.mode == EFS_DIR ? 2 : 1+n.extra_links;
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_size = n.size_bytes;
    st->st_blksize = EFS_BLOCK_SIZE;
    st->st_blocks = (n.allocated_blocks + !!n.indirect_ext_blk) * 8;
    st->st_ctime = n.created_ts;
    st->st_atime = st->st_mtime = n.modified_ts;
    return 0;
}

static int list_dir(const char *path, void *buf, fuse_fill_dir_t fill, off_t off,
                    struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void)fi; (void)flags;
    if (off < 0) return -EINVAL;
    if (off == 0 && fill(buf, ".", NULL, 1, 0)) return 0;
    if (off <= 1 && fill(buf, "..", NULL, 2, 0)) return 0;
    uint64_t cursor = off > 2 ? off-2 : 0;
    EfsDirEntry e;
    int rc;
    while ((rc = efs_readdir(fs, path, &cursor, &e)) > 0)
        if (fill(buf, e.name, NULL, cursor+2, 0)) return 0;
    return result(rc);
}

static int open_file(const char *path, struct fuse_file_info *fi) {
    EfsInode n;
    int rc = efs_stat(fs, path, &n);
    if (rc) return result(rc);
    if (n.mode != EFS_FILE) return -EISDIR;
    return fi->flags & O_TRUNC ? result(efs_truncate(fs, path, 0)) : 0;
}

static int create_file(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)mode; (void)fi;
    return result(efs_create(fs, path, EFS_FILE));
}

static int create_dir(const char *path, mode_t mode) {
    (void)mode;
    return result(efs_create(fs, path, EFS_DIR));
}

static int remove_item(const char *path, unsigned mode) {
    EfsInode n;
    int rc = efs_stat(fs, path, &n);
    if (rc) return result(rc);
    if (n.mode != mode) return mode == EFS_FILE ? -EISDIR : -ENOTDIR;
    return result(efs_remove(fs, path));
}

static int remove_dir(const char *path) { return remove_item(path, EFS_DIR); }
static int remove_file(const char *path) { return remove_item(path, EFS_FILE); }

static int move_item(const char *from, const char *to, unsigned flags) {
    if (flags) return -EOPNOTSUPP;
    return result(efs_rename(fs, from, to));
}

static int resize_file(const char *path, off_t size, struct fuse_file_info *fi) {
    (void)fi;
    return size < 0 ? -EINVAL : result(efs_truncate(fs, path, size));
}

static int read_file(const char *path, char *buf, size_t size, off_t off, struct fuse_file_info *fi) {
    (void)fi;
    if (off < 0 || size > INT_MAX) return -EINVAL;
    size_t got;
    int rc = efs_read(fs, path, off, buf, size, &got);
    return rc ? result(rc) : (int)got;
}

static int write_file(const char *path, const char *buf, size_t size, off_t off,
                      struct fuse_file_info *fi) {
    (void)fi;
    if (off < 0 || size > INT_MAX) return -EINVAL;
    if (!size) return 0;
    EfsInode n;
    int rc = efs_stat(fs, path, &n);
    if (rc) return result(rc);
    if ((uint64_t)off > n.size_bytes) {
        rc = efs_truncate(fs, path, off);
        if (rc) return result(rc);
    }
    rc = efs_write(fs, path, off, buf, size);
    if (rc && (uint64_t)off > n.size_bytes) efs_truncate(fs, path, n.size_bytes);
    return rc ? result(rc) : (int)size;
}

static int sync_file(const char *path, int data_only, struct fuse_file_info *fi) {
    (void)path; (void)data_only; (void)fi;
    return fsync(fd) ? -errno : 0;
}

static int space(const char *path, struct statvfs *st) {
    (void)path;
    const EfsSuperblock *s = efs_info(fs);
    memset(st, 0, sizeof *st);
    st->f_bsize = st->f_frsize = EFS_BLOCK_SIZE;
    st->f_blocks = s->total_blocks - s->data_start_blk;
    st->f_bavail = st->f_bfree = s->free_blocks;
    st->f_namemax = EFS_NAME_MAX;
    return 0;
}

static int read_link(const char *path, char *buf, size_t size) {
    EfsInode n;
    int rc = efs_lstat(fs, path, &n);
    if (rc) return result(rc);
    if (!size || n.mode != EFS_SYMLINK) return -EINVAL;
    snprintf(buf,size,"%s",(const char *)n.extents);
    return 0;
}

static const struct fuse_operations ops = {
    .readlink = read_link,
    .getattr = attributes, .readdir = list_dir, .open = open_file, .create = create_file,
    .mkdir = create_dir, .unlink = remove_file, .rmdir = remove_dir, .rename = move_item,
    .truncate = resize_file, .read = read_file, .write = write_file,
    .fsync = sync_file, .fsyncdir = sync_file, .statfs = space
};

static int mount_image(void) {
    struct stat st;
    uint8_t sector[512];
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 4096 ||
        pread(fd, sector, 512, 0) != 512) return EFS_INVALID;
    uint64_t bytes = st.st_size;
    if (memcmp(sector, "EFS1", 4)) {
        if (sector[510] != 0x55 || sector[511] != 0xaa) return EFS_INVALID;
        unsigned p = 446;
        while (p < 510 && sector[p+4] != 0xea) p += 16;
        if (p == 510) return EFS_NOTFOUND;
        uint32_t start, count;
        memcpy(&start, sector+p+8, 4);
        memcpy(&count, sector+p+12, 4);
        if (!start || ((uint64_t)start + count)*512 > bytes) return EFS_CORRUPT;
        base = (off_t)start*512;
        bytes = (uint64_t)count*512;
    }
    if (bytes % EFS_BLOCK_SIZE) return EFS_CORRUPT;
    EfsDevice device = {NULL, bytes/EFS_BLOCK_SIZE, read_block, write_block, timestamp, flush_efs};
    return efs_mount(&fs, &device);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: efsfuse IMAGE MOUNTPOINT [FUSE options]\n");
        return 2;
    }
    fd = open(argv[1], O_RDWR);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB)) { perror(argv[1]); return 1; }
    int rc = mount_image();
    if (rc) {
        fprintf(stderr, "%s: %s\n", argv[1], efs_error(rc));
        close(fd);
        return 1;
    }
    argv[1] = "-s";
    rc = fuse_main(argc, argv, &ops, NULL);
    efs_unmount(fs);
    if (fsync(fd)) { perror("fsync"); rc = 1; }
    close(fd);
    return rc;
}
