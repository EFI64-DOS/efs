// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _FILE_OFFSET_BITS 64
#include "efs.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

static int read_block(void *ctx, uint64_t b, void *data) {
    return pread(*(int *)ctx, data, EFS_BLOCK_SIZE, (off_t)(b * EFS_BLOCK_SIZE)) != EFS_BLOCK_SIZE;
}

static int flush_efs(void *ctx) { return fsync(*(int *)ctx); }

static int write_block(void *ctx, uint64_t b, const void *data) {
    return pwrite(*(int *)ctx, data, EFS_BLOCK_SIZE, (off_t)(b * EFS_BLOCK_SIZE)) != EFS_BLOCK_SIZE;
}

static uint64_t timestamp(void *ctx) {
    (void)ctx;
    return (uint64_t)time(NULL);
}

static uint64_t number(const char *s, uint64_t max) {
    char *end;
    errno = 0;
    uint64_t v = strtoull(s, &end, 10);
    return errno || *end || *s < '0' || *s > '9' || v > max ? 0 : v;
}

static int put(Efs *fs, const char *src, const char *dst, unsigned mode) {
    FILE *in = fopen(src, "rb");
    if (!in) { perror(src); return EFS_IO; }
    int rc = mode ? efs_create_as(fs,dst,EFS_FILE,0,0,mode) : efs_create(fs,dst,EFS_FILE);
    if (rc) { fclose(in); return rc; }
    uint8_t buf[65536];
    uint64_t offset = 0;
    size_t len;
    while ((len = fread(buf, 1, sizeof(buf), in))) {
        rc = efs_write(fs, dst, offset, buf, len);
        if (rc) break;
        offset += len;
    }
    if (ferror(in)) rc = EFS_IO;
    if (fclose(in)) rc = EFS_IO;
    if (rc && efs_remove(fs, dst)) return EFS_IO;
    return rc;
}

static int get(Efs *fs, const char *src, const char *dst) {
    FILE *out = dst ? fopen(dst, "wbx") : stdout;
    if (!out) { perror(dst); return EFS_IO; }
    uint8_t buf[65536];
    uint64_t offset = 0;
    int rc;
    for (;;) {
        size_t len;
        rc = efs_read(fs, src, offset, buf, sizeof(buf), &len);
        if (rc || !len) break;
        if (fwrite(buf, 1, len, out) != len) { rc = EFS_IO; break; }
        offset += len;
    }
    if (dst ? fclose(out) : fflush(out)) rc = EFS_IO;
    if (rc && dst) unlink(dst);
    return rc;
}

static int run(Efs *fs, int argc, char **argv) {
    const char *cmd = argv[1], *path = argc > 3 ? argv[3] : "/";
    if (!strcmp(cmd, "link")) return efs_link(fs, path, argv[4]);
    if (!strcmp(cmd, "symlink")) return efs_symlink(fs, path, argv[4]);
    if (!strcmp(cmd, "readlink")) {
        EfsInode n;
        int rc = efs_lstat(fs,path,&n);
        if (rc) return rc;
        if (n.mode != EFS_SYMLINK) return EFS_INVALID;
        puts((const char *)n.extents);
        return EFS_OK;
    }
    if (!strcmp(cmd, "mkdir")) return efs_create(fs, path, EFS_DIR);
    if (!strcmp(cmd, "rm")) return efs_remove(fs, path);
    if (!strcmp(cmd, "put")) return put(fs, path, argv[4], 0);
    if (!strcmp(cmd, "put-exec")) return put(fs, path, argv[4], 0755);
    if (!strcmp(cmd, "put-0440")) return put(fs, path, argv[4], 0440);
    if (!strcmp(cmd, "get")) return get(fs, path, argv[4]);
    if (!strcmp(cmd, "cat")) return get(fs, path, NULL);
    if (!strcmp(cmd, "ls")) {
        uint64_t cursor = 0;
        EfsDirEntry entry;
        int rc;
        while ((rc = efs_readdir(fs, path, &cursor, &entry)) > 0)
            printf("%s%s\n", entry.name, entry.file_type == EFS_DIR ? "/" : "");
        return rc;
    }
    const EfsSuperblock *s = efs_info(fs);
    printf("EFS1  %" PRIu64 " blocks, %" PRIu64 " free, %" PRIu64 " inode slots\n",
           s->total_blocks, s->free_blocks, s->inode_count);
    return EFS_OK;
}

int main(int argc, char **argv) {
    const char *cmd = argc >= 3 ? argv[1] : "";
    int compact = !strcmp(cmd, "mkfs-compact");
    int mkfs = compact || !strcmp(cmd, "mkfs");
    int edit = !strcmp(cmd, "mkdir") || !strcmp(cmd, "rm");
    int put_file = !strcmp(cmd, "put") || !strcmp(cmd, "put-exec") || !strcmp(cmd, "put-0440") || !strcmp(cmd, "symlink") || !strcmp(cmd, "link");
    if (!((mkfs && (argc == 4 || argc == 5)) ||
          (!strcmp(cmd, "info") && argc == 3) ||
          (!strcmp(cmd, "ls") && (argc == 3 || argc == 4)) ||
          ((edit || !strcmp(cmd, "readlink") || !strcmp(cmd, "cat")) && argc == 4) ||
          ((put_file || !strcmp(cmd, "get")) && argc == 5))) {
        fputs("Usage: efsctl mkfs|mkfs-compact IMAGE BLOCKS [INODES]\n"
              "       efsctl info IMAGE | ls IMAGE [DIR]\n"
              "       efsctl link|symlink IMAGE TARGET PATH\n"
              "       efsctl mkdir|rm|cat|readlink IMAGE PATH\n"
              "       efsctl put|put-exec|put-0440 IMAGE HOST_FILE PATH | get IMAGE PATH HOST_FILE\n", stderr);
        return 2;
    }
    int writable = mkfs || edit || put_file;
    int flags = writable ? O_RDWR : O_RDONLY;
    if (mkfs) flags |= O_CREAT | O_EXCL;
    int fd = open(argv[2], flags, 0644);
    if (fd < 0) { perror(argv[2]); return 1; }
    if (flock(fd, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB)) {
        perror(argv[2]);
        close(fd);
        return 1;
    }
    EfsDevice dev = {&fd, 0, read_block, writable ? write_block : NULL, timestamp, flush_efs};
    int rc = EFS_INVALID;
    if (mkfs) {
        dev.blocks = number(argv[3], INT64_MAX / EFS_BLOCK_SIZE);
        uint64_t count = dev.blocks / 4;
        if (count < 16) count = 16;
        if (count > 65536) count = 65536;
        if (argc == 5) count = number(argv[4], UINT32_MAX);
        if (dev.blocks && count)
            rc = ftruncate(fd, (off_t)(dev.blocks * EFS_BLOCK_SIZE)) ?
                 EFS_IO : compact ? efs_format_compact(&dev, (uint32_t)count) :
                 efs_format(&dev, (uint32_t)count);
    } else {
        struct stat st;
        if (fstat(fd, &st)) rc = EFS_IO;
        else if (S_ISREG(st.st_mode) && st.st_size % EFS_BLOCK_SIZE == 0) {
            dev.blocks = st.st_size / EFS_BLOCK_SIZE;
            Efs *fs = NULL;
            rc = efs_mount(&fs, &dev);
            if (!rc) rc = run(fs, argc, argv);
            efs_unmount(fs);
        }
    }
    if (writable && fsync(fd)) rc = EFS_IO;
    if (close(fd)) rc = EFS_IO;
    if (rc) {
        if (mkfs) unlink(argv[2]);
        fprintf(stderr, "efsctl: %s\n", efs_error(rc));
        return 1;
    }
    return 0;
}
