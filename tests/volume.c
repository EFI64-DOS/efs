// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "efs.h"
#include "efs_boot.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define BLOCKS 400
static unsigned char disk[BLOCKS][EFS_BLOCK_SIZE];

static int read_block(void *ctx, uint64_t block, void *out) {
    (void)ctx;
    if (block >= BLOCKS) return -1;
    memcpy(out, disk[block], EFS_BLOCK_SIZE);
    return 0;
}

static int write_block(void *ctx, uint64_t block, const void *in) {
    (void)ctx;
    if (block >= BLOCKS) return -1;
    memcpy(disk[block], in, EFS_BLOCK_SIZE);
    return 0;
}

static unsigned char boot_buf[EFS_BLOCK_SIZE];

static int boot_read(void *ctx, uint32_t block) {
    return !read_block(ctx, block, boot_buf);
}

static int boot_emit(void *ctx, uint32_t pos, uint32_t len, uint32_t size) {
    uint32_t *received = ctx;
    if (pos != *received || len != EFS_BLOCK_SIZE || pos + len > size) return 0;
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t expected = pos + i < 2 ? "MZ"[pos + i] : pos / EFS_BLOCK_SIZE;
        if (boot_buf[i] != expected) return 0;
    }
    *received += len;
    return 1;
}

int main(void) {
    EfsDevice dev = {NULL, BLOCKS, read_block, write_block, NULL, NULL};
    Efs *fs;
    EfsInode ino;
    unsigned char buf[EFS_BLOCK_SIZE];
    size_t got;
    CHECK(!efs_format(&dev, 96));
    CHECK(!efs_mount(&fs, &dev));
    uint64_t initial = efs_info(fs)->free_blocks;
    CHECK(!efs_create(fs, "/d", EFS_DIR));
    CHECK(!efs_create(fs, "/d/a", EFS_FILE));
    CHECK(!efs_create(fs, "/b", EFS_FILE));
    CHECK(efs_create(fs, "/b", EFS_FILE) == EFS_EXISTS);
    CHECK(efs_remove(fs, "/d") == EFS_NOTEMPTY);
    CHECK(efs_create(fs, "/missing/file", EFS_FILE) == EFS_NOTFOUND);
    CHECK(efs_write(fs, "/b", 1, "x", 1) == EFS_INVALID);
    unsigned count = EFS_INLINE + EFS_EXTRA;
    for (unsigned i = 0; i < count; ++i) {
        memset(buf, i, sizeof(buf));
        CHECK(!efs_write(fs, "/d/a", i * sizeof(buf), buf, sizeof(buf)));
        CHECK(!efs_write(fs, "/b", i * sizeof(buf), buf, sizeof(buf)));
    }
    CHECK(!efs_stat(fs, "/d/a", &ino));
    CHECK(ino.extent_count == EFS_INLINE && ino.indirect_ext_blk);
    uint64_t left = efs_info(fs)->free_blocks;
    CHECK(efs_write(fs, "/d/a", ino.size_bytes, "x", 1) == EFS_FRAGMENTED);
    CHECK(efs_truncate(fs, "/b", UINT64_MAX) == EFS_FULL);
    CHECK(efs_info(fs)->free_blocks == left);
    efs_unmount(fs);
    CHECK(!efs_mount(&fs, &dev));
    for (unsigned i = 0; i < count; ++i) {
        CHECK(!efs_read(fs, "d\\a", i * sizeof(buf), buf, sizeof(buf), &got));
        CHECK(got == sizeof(buf));
        for (size_t j = 0; j < got; ++j) CHECK(buf[j] == i);
    }
    // Exercise exactly the reader compiled into both firmware loaders.
    CHECK(!efs_write(fs, "/d/a", 0, "MZ", 2));
    uint32_t received = 0;
    EfsBoot reader = {&received, boot_buf, BLOCKS, 0, 0, 0, boot_read, boot_emit, 0};
    CHECK(!bootEfsKernel(&reader, "/d/a", 100));
    CHECK(!bootEfsKernel(&reader, "/d/missing", UINT32_MAX));
    CHECK(bootEfsKernel(&reader, "/d/a", UINT32_MAX) == count * EFS_BLOCK_SIZE);
    CHECK(received == count * EFS_BLOCK_SIZE);
    CHECK(!efs_write(fs, "/d/a", 4095, "abc", 3));
    CHECK(!efs_truncate(fs, "/d/a", 4097));
    CHECK(!efs_stat(fs, "/d/a", &ino) && !ino.indirect_ext_blk);
    CHECK(!efs_truncate(fs, "/d/a", 8193));
    CHECK(!efs_read(fs, "/d/a", 4095, buf, sizeof(buf), &got));
    CHECK(got == sizeof(buf) && buf[0] == 'a' && buf[1] == 'b');
    for (size_t i = 2; i < got; ++i) CHECK(!buf[i]);
    CHECK(!efs_read(fs, "/d/a", 8192, buf, sizeof(buf), &got) && got == 1 && !buf[0]);
    CHECK(!efs_remove(fs, "/d/a"));
    CHECK(!efs_remove(fs, "/d"));
    CHECK(!efs_remove(fs, "/b"));
    CHECK(efs_info(fs)->free_blocks == initial);
    CHECK(!efs_create(fs, "/Parent", EFS_DIR));
    CHECK(!efs_create(fs, "/Parent/child", EFS_DIR));
    CHECK(!efs_create(fs, "/Parent/data", EFS_FILE));
    CHECK(!efs_write(fs, "/Parent/data", 0, "saved", 5));
    CHECK(efs_stat(fs, "/parent", &ino) == EFS_NOTFOUND);
    efs_dos_lookup(fs);
    CHECK(efs_rename(fs, "/parent", "/PARENT/child/loop") == EFS_INVALID);
    CHECK(!efs_rename(fs, "/PARENT/DATA", "/Parent/child/renamed"));
    CHECK(!efs_create(fs, "/old", EFS_FILE));
    CHECK(!efs_write(fs, "/old", 0, "old", 3));
    CHECK(!efs_rename(fs, "/parent/child/renamed", "/old"));
    efs_unmount(fs);
    CHECK(!efs_mount(&fs, &dev));
    CHECK(!efs_read(fs, "/old", 0, buf, sizeof buf, &got));
    CHECK(got == 5 && !memcmp(buf, "saved", 5));
    CHECK(!efs_remove(fs, "/old"));
    CHECK(!efs_remove(fs, "/Parent/child"));
    CHECK(!efs_remove(fs, "/Parent"));
    CHECK(efs_info(fs)->free_blocks == initial);
    char name[EFS_NAME_MAX + 2];
    memset(name, 'x', sizeof(name));
    name[sizeof(name)-1] = 0;
    CHECK(efs_create(fs, name, EFS_FILE) == EFS_NAMETOOLONG);
    CHECK(!efs_create(fs, name + 1, EFS_FILE));
    efs_unmount(fs);
    dev.write = NULL;
    CHECK(!efs_mount(&fs, &dev));
    CHECK(efs_remove(fs, name + 1) == EFS_READONLY);
    efs_unmount(fs);
    disk[1][0] ^= 1;
    CHECK(efs_mount(&fs, &dev) == EFS_CORRUPT);
    return 0;
}
