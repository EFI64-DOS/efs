// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later

#include "efs.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "EFS1 requires a little-endian target"
#endif
_Static_assert(sizeof(EfsSuperblock) == EFS_BLOCK_SIZE, "superblock layout");
_Static_assert(sizeof(EfsExtent) == 24, "extent layout");
_Static_assert(sizeof(EfsInode) == 256, "inode layout");
_Static_assert(sizeof(EfsDirEntry) == 64, "directory layout");
_Static_assert(sizeof(EfsIndirect) == EFS_BLOCK_SIZE, "indirect layout");

#define BITS (EFS_BLOCK_SIZE * 8u)
#define INODES (EFS_BLOCK_SIZE / sizeof(EfsInode))
#define TRY(expr) do { int status_ = (expr); if (status_ < 0) return status_; } while (0)

typedef struct {
    EfsInode inode;
    EfsIndirect extra;
} Node;

#define JMAX 32
struct Efs {
    uint64_t limit, dest[JMAX];
    uint8_t *redo[JMAX];
    unsigned count;
    int journal;
    unsigned ring;
    EfsDevice dev;
    EfsSuperblock sb;
    uint8_t *bitmap;
    uint64_t hint, dirty_first, dirty_last;
    int failed, dos;
    uint64_t cached_table;
    uint8_t table[EFS_BLOCK_SIZE];
    uint8_t buf[EFS_BLOCK_SIZE];
};

static uint64_t ceil_div(uint64_t n, uint64_t d) {
    return n / d + (n % d != 0);
}

static uint64_t now(const EfsDevice *d) {
    return d->now ? d->now(d->context) : 0;
}

static int read_block(Efs *fs, uint64_t block, void *out) {
    if (fs->failed) return EFS_IO;
    if (block >= fs->dev.blocks) return EFS_CORRUPT;
    for (unsigned i = 0; i < fs->count; ++i)
        if (fs->dest[i] == block) {
            memcpy(out, fs->redo[i], EFS_BLOCK_SIZE);
            return EFS_OK;
        }
    if (fs->dev.read(fs->dev.context, block, out)) {
        fs->failed = 1;
        return EFS_IO;
    }
    return EFS_OK;
}

static int direct_write(Efs *fs, uint64_t block, const void *in) {
    if (!fs->dev.write) return EFS_READONLY;
    if (fs->failed) return EFS_IO;
    if (block >= fs->dev.blocks) return EFS_CORRUPT;
    if (fs->dev.write(fs->dev.context, block, in)) {
        fs->failed = 1;
        return EFS_IO;
    }
    return EFS_OK;
}

#include "journal.inc"

// Inode numbers are one-based. The root occupies the first table slot.
static int inode_io(Efs *fs, uint32_t id, EfsInode *inode, int writing) {
    if (!id || id > fs->sb.inode_count) return EFS_CORRUPT;
    uint64_t block = fs->sb.inode_table_blk + (id - 1) / INODES;
    if (fs->failed) return EFS_IO;
    uint8_t *slot = fs->table + ((id - 1) % INODES) * sizeof(*inode);
    if (fs->cached_table != block) {
        TRY(read_block(fs, block, fs->table));
        fs->cached_table = block;
    }
    if (!writing) {
        memcpy(inode, slot, sizeof(*inode));
        return EFS_OK;
    }
    memcpy(slot, inode, sizeof(*inode));
    return write_block(fs, block, fs->table);
}

static int used(Efs *fs, uint64_t b) {
    return (fs->bitmap[b / 8] >> (b % 8)) & 1;
}

static void mark(Efs *fs, uint64_t b, int allocate) {
    uint8_t mask = (uint8_t)(1u << (b % 8));
    if (allocate) {
        fs->bitmap[b / 8] |= mask;
        --fs->sb.free_blocks;
    } else {
        fs->bitmap[b / 8] &= (uint8_t)~mask;
        ++fs->sb.free_blocks;
        if (fs->hint > b) fs->hint = b;
    }
    if (b / BITS < fs->dirty_first) fs->dirty_first = b / BITS;
    if (b / BITS > fs->dirty_last) fs->dirty_last = b / BITS;
}

static int flush_map(Efs *fs) {
    if (fs->dirty_first == UINT64_MAX) return EFS_OK;
    for (uint64_t b = fs->dirty_first; b <= fs->dirty_last; ++b) {
        uint8_t *map = fs->bitmap + b * EFS_BLOCK_SIZE;
        if (fs->journal) {
            TRY(read_block(fs, 1 + b, fs->buf));
            if (!memcmp(fs->buf, map, EFS_BLOCK_SIZE)) continue;
        }
        TRY(write_block(fs, 1 + b, map));
    }
    fs->dirty_first = UINT64_MAX;
    fs->dirty_last = 0;
    return write_block(fs, 0, &fs->sb);
}

static int layout(EfsSuperblock *s, uint64_t blocks, uint64_t count) {
    if (count < 2 || count > UINT32_MAX || blocks > UINT64_MAX / EFS_BLOCK_SIZE)
        return EFS_INVALID;
    s->magic = EFS_MAGIC;
    s->total_blocks = blocks;
    s->bitmap_start_blk = 1;
    s->bitmap_blocks = ceil_div(blocks, BITS);
    s->inode_table_blk = 1 + s->bitmap_blocks;
    s->inode_count = count;
    s->data_start_blk = s->inode_table_blk + ceil_div(count, INODES);
    if (s->data_start_blk >= blocks) return EFS_INVALID;
    s->free_blocks = blocks - s->data_start_blk;
    return EFS_OK;
}

static int format_volume(const EfsDevice *d, uint32_t count, int compact) {
    if (!d || !d->write) return EFS_INVALID;
    Efs fs = {.dev = *d};
    TRY(layout(&fs.sb, d->blocks, count));
    // Invalidate any previous superblock before publishing the new metadata.
    TRY(write_block(&fs, 0, fs.buf));
    uint64_t limit = d->blocks;
    if (d->flush && fs.sb.free_blocks > 2 * JMAX) {
        TRY(barrier(&fs));
        unsigned ring=!compact && fs.sb.free_blocks > EFS_RING_BLOCKS+2*JMAX;
        unsigned blocks=ring ? EFS_RING_BLOCKS : JMAX+1;
        memcpy(fs.sb.journal_magic,ring ? "EFSJNL02" : "EFSJNL01",8);
        limit -= blocks;
        fs.sb.free_blocks -= blocks;
        TRY(write_block(&fs, limit, fs.buf));
    }
    for (uint64_t i = 0; i < fs.sb.bitmap_blocks; ++i) {
        memset(fs.buf, 0, sizeof(fs.buf));
        for (uint64_t bit = 0; bit < BITS && i * BITS + bit < fs.sb.data_start_blk; ++bit)
            fs.buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
        for (uint64_t b = limit; b < d->blocks; ++b)
            if (b / BITS == i) fs.buf[b % BITS / 8] |= 1u << (b % 8);
        TRY(write_block(&fs, 1 + i, fs.buf));
    }
    uint64_t ts = now(d);
    EfsInode root = {.mode = EFS_DIR, .created_ts = ts, .modified_ts = ts};
    memset(fs.buf, 0, sizeof(fs.buf));
    memcpy(fs.buf, &root, sizeof(root));
    for (uint64_t i = fs.sb.inode_table_blk; i < fs.sb.data_start_blk; ++i) {
        TRY(write_block(&fs, i, fs.buf));
        if (i == fs.sb.inode_table_blk) memset(fs.buf, 0, sizeof(fs.buf));
    }
    TRY(barrier(&fs));
    TRY(write_block(&fs, 0, &fs.sb));
    return barrier(&fs);
}

int efs_format(const EfsDevice *d, uint32_t count) {
    return format_volume(d,count,0);
}

int efs_format_compact(const EfsDevice *d, uint32_t count) {
    return format_volume(d,count,1);
}

static EfsExtent *extent(Node *n, unsigned i) {
    return i < EFS_INLINE ? &n->inode.extents[i] : &n->extra.extents[i - EFS_INLINE];
}

static unsigned extent_count(const Node *n) {
    return n->inode.extent_count + (unsigned)n->extra.count;
}

static int valid_block(Efs *fs, uint64_t b) {
    return b >= fs->sb.data_start_blk && b < fs->limit;
}

// Root directory links only. Targets are relative so FUSE stays on the volume.
static int link_target(const char *s) {
    return !strcmp(s,"usr/lib") || !strcmp(s,"usr/lib64") || !strcmp(s,"usr/include");
}

static int load(Efs *fs, uint32_t id, Node *n) {
    TRY(inode_io(fs, id, &n->inode, 0));
    EfsInode *in = &n->inode;
    n->extra.count = 0;
    if (in->mode == EFS_SYMLINK) {
        const char *s = (const char *)in->extents;
        if (in->extent_count || in->allocated_blocks || in->indirect_ext_blk ||
            !(in->flags & EFS_IMMUTABLE) || in->size_bytes >= sizeof in->extents ||
            s[in->size_bytes] || strlen(s) != in->size_bytes || !link_target(s)) return EFS_CORRUPT;
        return EFS_OK;
    }
    if (in->mode > EFS_DIR || in->extent_count > EFS_INLINE) return EFS_CORRUPT;
    if (in->indirect_ext_blk) {
        if (!valid_block(fs, in->indirect_ext_blk) || in->extent_count != EFS_INLINE)
            return EFS_CORRUPT;
        TRY(read_block(fs, in->indirect_ext_blk, &n->extra));
        if (!n->extra.count || n->extra.count > EFS_EXTRA) return EFS_CORRUPT;
    }
    uint64_t logical = 0;
    for (unsigned i = 0; i < extent_count(n); ++i) {
        EfsExtent *e = extent(n, i);
        if (!valid_block(fs, e->physical_blk) || !e->block_count ||
            e->block_count > fs->limit - e->physical_blk ||
            e->logical_blk != logical || e->block_count > fs->sb.total_blocks - logical)
            return EFS_CORRUPT;
        logical += e->block_count;
    }
    if (logical != in->allocated_blocks || ceil_div(in->size_bytes, EFS_BLOCK_SIZE) > logical ||
        (in->mode == EFS_DIR && in->size_bytes % sizeof(EfsDirEntry)) ||
        (!in->mode && logical)) return EFS_CORRUPT;
    return EFS_OK;
}

static int save(Efs *fs, uint32_t id, Node *n) {
    if (n->inode.indirect_ext_blk)
        TRY(write_block(fs, n->inode.indirect_ext_blk, &n->extra));
    n->inode.modified_ts = now(&fs->dev);
    TRY(inode_io(fs, id, &n->inode, 1));
    return flush_map(fs);
}

static uint64_t physical(Node *n, uint64_t logical) {
    for (unsigned i = 0; i < extent_count(n); ++i) {
        EfsExtent *e = extent(n, i);
        if (logical - e->logical_blk < e->block_count)
            return e->physical_blk + (logical - e->logical_blk);
    }
    return UINT64_MAX;
}

// A null write source zero-fills newly exposed file bytes.
static int transfer(Efs *fs, Node *n, uint64_t pos, void *out, const void *in,
                    uint64_t bytes) {
    while (bytes) {
        uint64_t block = physical(n, pos / EFS_BLOCK_SIZE);
        size_t start = pos % EFS_BLOCK_SIZE, count = EFS_BLOCK_SIZE - start;
        if (bytes < count) count = (size_t)bytes;
        if (out || (count != EFS_BLOCK_SIZE && pos - start < n->inode.size_bytes))
            TRY(read_block(fs, block, fs->buf));
        else if (count != EFS_BLOCK_SIZE)
            memset(fs->buf, 0, sizeof(fs->buf));
        if (out) {
            memcpy(out, fs->buf + start, count);
            out = (uint8_t *)out + count;
        } else {
            if (in) {
                memcpy(fs->buf + start, in, count);
                in = (const uint8_t *)in + count;
            } else memset(fs->buf + start, 0, count);
            if (n->inode.mode == EFS_FILE) TRY(direct_write(fs, block, fs->buf));
            else TRY(write_block(fs, block, fs->buf));
        }
        bytes -= count;
        pos += count;
    }
    return EFS_OK;
}

static int valid_name(const char *name, size_t len) {
    return len && len <= EFS_NAME_MAX && !memchr(name, 0, len) &&
           !memchr(name, '/', len) && !memchr(name, '\\', len) &&
           !(len == 1 && name[0] == '.') && !(len == 2 && !memcmp(name, "..", 2));
}

typedef struct {
    uint32_t parent, names, extra;
    uint8_t mode, expected, state;
} Reference;

// Reconstruct the bitmap from the inode table, rejecting shared blocks.
// Directories form a tree. A file may have multiple names, but its
// recorded count must match the directory scan and its extents stay unique.
static int check_volume(Efs *fs, Reference *refs) {
    uint64_t free_on_disk = fs->sb.free_blocks;
    fs->sb.free_blocks = fs->sb.total_blocks;
    for (uint64_t b = fs->limit; b < fs->sb.total_blocks; b++) mark(fs, b, 1);
    for (uint64_t b = 0; b < fs->sb.data_start_blk; ++b) mark(fs, b, 1);
    Node n;
    for (uint64_t id = 1; id <= fs->sb.inode_count; ++id) {
        TRY(load(fs, (uint32_t)id, &n));
        refs[id].mode = (uint8_t)n.inode.mode;
        refs[id].extra=n.inode.extra_links;
        if (n.inode.mode!=EFS_FILE && n.inode.extra_links) return EFS_CORRUPT;
        if (n.inode.indirect_ext_blk) {
            if (used(fs, n.inode.indirect_ext_blk)) return EFS_CORRUPT;
            mark(fs, n.inode.indirect_ext_blk, 1);
        }
        for (unsigned i = 0; i < extent_count(&n); ++i) {
            EfsExtent *e = extent(&n, i);
            for (uint64_t b = e->physical_blk; b < e->physical_blk + e->block_count; ++b) {
                if (used(fs, b)) return EFS_CORRUPT;
                mark(fs, b, 1);
            }
        }
        if (n.inode.mode != EFS_DIR) continue;
        for (uint64_t pos = 0; pos < n.inode.size_bytes; pos += sizeof(EfsDirEntry)) {
            if (pos % EFS_BLOCK_SIZE == 0)
                TRY(read_block(fs, physical(&n, pos / EFS_BLOCK_SIZE), fs->buf));
            EfsDirEntry ent;
            memcpy(&ent, fs->buf + pos % EFS_BLOCK_SIZE, sizeof(ent));
            uint32_t child = ent.inode_num;
            if (!child) continue;
            if (child == EFS_ROOT || child > fs->sb.inode_count ||
                (refs[child].parent && (refs[child].expected!=EFS_FILE || ent.file_type!=EFS_FILE)) ||
                (ent.file_type != EFS_FILE && ent.file_type != EFS_DIR &&
                 !(id == EFS_ROOT && ent.file_type == EFS_SYMLINK)) ||
                !valid_name(ent.name, ent.name_len) || ent.name[ent.name_len]) return EFS_CORRUPT;
            if (++refs[child].names>65535) return EFS_CORRUPT;
            refs[child].parent = (uint32_t)id;
            refs[child].expected = ent.file_type;
        }
    }
    if (refs[EFS_ROOT].mode != EFS_DIR || fs->sb.free_blocks != free_on_disk)
        return EFS_CORRUPT;
    refs[EFS_ROOT].state = 2;
    for (uint64_t id = 2; id <= fs->sb.inode_count; ++id) {
        if (refs[id].mode != refs[id].expected) return EFS_CORRUPT;
        if (!refs[id].mode) continue;
        if (refs[id].names-1!=refs[id].extra) return EFS_CORRUPT;
        uint32_t p = (uint32_t)id;
        while (p && !refs[p].state) {
            refs[p].state = 1;
            p = refs[p].parent;
        }
        if (!p || refs[p].state == 1) return EFS_CORRUPT;
        for (p = (uint32_t)id; refs[p].state == 1; p = refs[p].parent)
            refs[p].state = 2;
    }
    for (uint64_t i = 0; i < fs->sb.bitmap_blocks; ++i) {
        TRY(read_block(fs, 1 + i, fs->buf));
        if (memcmp(fs->buf, fs->bitmap + i * EFS_BLOCK_SIZE, EFS_BLOCK_SIZE))
            return EFS_CORRUPT;
    }
    fs->dirty_first = UINT64_MAX;
    fs->dirty_last = 0;
    fs->hint = fs->sb.data_start_blk;
    return EFS_OK;
}

int efs_mount(Efs **out, const EfsDevice *d) {
    if (!out || !d || !d->read || !d->blocks) return EFS_INVALID;
    *out = NULL;
    Efs *fs = calloc(1, sizeof(*fs));
    if (!fs) return EFS_NOMEM;
    fs->dev = *d;
    int rc = read_block(fs, 0, &fs->sb);
    EfsSuperblock expected = {0};
    if (rc) goto fail;
    if (layout(&expected, d->blocks, fs->sb.inode_count) ||
        fs->sb.free_blocks > expected.free_blocks) {
        rc = EFS_CORRUPT;
        goto fail;
    }
    expected.free_blocks = fs->sb.free_blocks;
    if (memcmp(&expected, &fs->sb, offsetof(EfsSuperblock, reserved))) {
        rc = EFS_CORRUPT;
        goto fail;
    }
    rc = recover(fs);
    if (rc) goto fail;
    rc = EFS_NOMEM;
    if (expected.bitmap_blocks > SIZE_MAX / EFS_BLOCK_SIZE ||
        expected.inode_count >= SIZE_MAX / sizeof(Reference)) goto fail;
    fs->bitmap = calloc((size_t)expected.bitmap_blocks, EFS_BLOCK_SIZE);
    if (!fs->bitmap) goto fail;
    Reference *refs = calloc((size_t)expected.inode_count + 1, sizeof(*refs));
    if (!refs) goto fail;
    rc = check_volume(fs, refs);
    free(refs);
    if (rc) goto fail;
    if (fs->count) {
        if (d->write) {
            rc = checkpoint(fs);
            if (rc) goto fail;
            discard(fs);
        }
        fs->journal = 2;
    }
    *out = fs;
    return EFS_OK;
fail:
    efs_unmount(fs);
    return rc;
}

void efs_unmount(Efs *fs) {
    if (fs) { discard(fs); free(fs->bitmap); }
    free(fs);
}

const EfsSuperblock *efs_info(const Efs *fs) {
    return fs ? &fs->sb : NULL;
}

// Release the tail, including the indirect block when all remaining extents fit inline.
static void trim(Efs *fs, Node *n, uint64_t keep) {
    EfsInode *in = &n->inode;
    while (in->allocated_blocks > keep) {
        EfsExtent *e = extent(n, extent_count(n) - 1);
        mark(fs, e->physical_blk + --e->block_count, 0);
        --in->allocated_blocks;
        if (!e->block_count) {
            memset(e, 0, sizeof(*e));
            if (n->extra.count) --n->extra.count;
            else --in->extent_count;
        }
    }
    if (in->indirect_ext_blk && !n->extra.count) {
        mark(fs, in->indirect_ext_blk, 0);
        in->indirect_ext_blk = 0;
    }
}

static uint64_t next_free(Efs *fs) {
    while (fs->hint < fs->limit && used(fs, fs->hint)) ++fs->hint;
    return fs->hint;
}

// Allocation is staged in memory. Roll back before writing any file data
// if the bitmap or the extent list cannot accommodate the whole request.
static int reserve(Efs *fs, Node *n, uint64_t blocks) {
    EfsInode *in = &n->inode;
    uint64_t initial = in->allocated_blocks;
    if (blocks <= initial) return EFS_OK;
    if (blocks - initial > fs->sb.free_blocks) return EFS_FULL;
    while (in->allocated_blocks < blocks) {
        unsigned count = extent_count(n);
        EfsExtent *last = count ? extent(n, count - 1) : NULL;
        uint64_t b = last ? last->physical_blk + last->block_count : 0;
        if (valid_block(fs, b) && !used(fs, b)) {
            ++last->block_count;
        } else {
            if (count == EFS_INLINE + EFS_EXTRA) {
                trim(fs, n, initial);
                return EFS_FRAGMENTED;
            }
            if (count == EFS_INLINE) {
                if (blocks - in->allocated_blocks >= fs->sb.free_blocks) {
                    trim(fs, n, initial);
                    return EFS_FULL;
                }
                memset(&n->extra, 0, sizeof(n->extra));
                in->indirect_ext_blk = next_free(fs);
                mark(fs, in->indirect_ext_blk, 1);
            }
            b = next_free(fs);
            *extent(n, count) = (EfsExtent){in->allocated_blocks, b, 1};
            if (count < EFS_INLINE) ++in->extent_count;
            else ++n->extra.count;
        }
        mark(fs, b, 1);
        ++in->allocated_blocks;
    }
    return EFS_OK;
}

void efs_dos_lookup(Efs *fs) {
    if (fs) fs->dos = 1;
}

static unsigned fold(unsigned char c) {
    return c >= 'a' && c <= 'z' ? c - 32 : c;
}

// Return an existing slot or the first reusable slot for insertion.
static int find_entry(Efs *fs, Node *dir, const char *name, size_t len,
                      uint64_t *slot, uint32_t *child) {
    if (dir->inode.mode != EFS_DIR) return EFS_NOTDIR;
    *child = 0;
    *slot = dir->inode.size_bytes;
    for (uint64_t pos = 0; pos < dir->inode.size_bytes; pos += sizeof(EfsDirEntry)) {
        EfsDirEntry ent;
        if (!(pos % EFS_BLOCK_SIZE))
            TRY(read_block(fs, physical(dir, pos / EFS_BLOCK_SIZE), fs->buf));
        memcpy(&ent, fs->buf + pos % EFS_BLOCK_SIZE, sizeof ent);
        if (!ent.inode_num) {
            if (!*child && pos < *slot) *slot = pos;
        } else if (ent.name_len == len && !memcmp(ent.name, name, len)) {
            *child = ent.inode_num;
            *slot = pos;
            break;
        } else if (fs->dos && !*child && ent.name_len == len) {
            size_t i = 0;
            while (i < len && fold(ent.name[i]) == fold(name[i])) ++i;
            if (i == len) { *slot = pos; *child = ent.inode_num; }
        }
    }
    return EFS_OK;
}

typedef struct {
    uint32_t parent, id;
    uint64_t slot;
    const char *name;
    size_t len;
} Lookup;

static int walk(Efs *fs, const char *path, Lookup *at, Node *node, uint32_t forbidden, int follow) {
    if (!fs || !path || !*path) return EFS_INVALID;
    *at = (Lookup){.id = EFS_ROOT};
    TRY(load(fs, at->id, node));
    while (*path == '/' || *path == '\\') ++path;
    while (*path) {
        at->name = path;
        while (*path && *path != '/' && *path != '\\') ++path;
        at->len = (size_t)(path - at->name);
        if (at->len > EFS_NAME_MAX) return EFS_NAMETOOLONG;
        if (!valid_name(at->name, at->len)) return EFS_INVALID;
        if (forbidden && at->id == forbidden) return EFS_INVALID;
        at->parent = at->id;
        TRY(find_entry(fs, node, at->name, at->len, &at->slot, &at->id));
        if (!at->id) return EFS_NOTFOUND;
        TRY(load(fs, at->id, node));
        if (node->inode.mode == EFS_SYMLINK && (*path || follow)) {
            if (follow < 0 || at->parent != EFS_ROOT) return EFS_INVALID;
            char target[sizeof node->inode.extents];
            memcpy(target, node->inode.extents, sizeof target);
            Lookup dest;
            int rc = walk(fs, target, &dest, node, forbidden, -1);
            if (rc == EFS_NOTFOUND) return EFS_NOTDIR;
            TRY(rc);
            if (node->inode.mode != EFS_DIR) return EFS_NOTDIR;
            at->id = dest.id;
        }
        if (*path && node->inode.mode != EFS_DIR) return EFS_NOTDIR;
        while (*path == '/' || *path == '\\') ++path;
    }
    return EFS_OK;
}

static int resolve(Efs *fs, const char *path, Lookup *at, Node *node) {
    return walk(fs, path, at, node, 0, 1);
}

int efs_touch(Efs *fs, const char *path) {
    if (!fs) return EFS_INVALID;
    return efs_set_mtime(fs,path,now(&fs->dev));
}

static int op_set_mtime(Efs *fs, const char *path, uint64_t seconds) {
    if (!fs) return EFS_INVALID;
    if (!fs->dev.write) return EFS_READONLY;
    Node node;
    Lookup at;
    TRY(resolve(fs, path, &at, &node));
    if (node.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    node.inode.modified_ts = seconds;
    return inode_io(fs, at.id, &node.inode, 1);
}

int efs_lstat(Efs *fs, const char *path, EfsInode *out) {
    Lookup at;
    Node node;
    if (!out) return EFS_INVALID;
    TRY(walk(fs,path,&at,&node,0,0));
    *out = node.inode;
    return EFS_OK;
}

int efs_stat(Efs *fs, const char *path, EfsInode *out) {
    return efs_stat_id(fs, path, out, NULL);
}

int efs_stat_id(Efs *fs, const char *path, EfsInode *out, uint32_t *id) {
    if (!out) return EFS_INVALID;
    Node node;
    Lookup at;
    TRY(resolve(fs, path, &at, &node));
    *out = node.inode;
    if (id) *id = at.id;
    return EFS_OK;
}

static int op_setattr(Efs *fs,const char *path,uint32_t uid,uint32_t gid,uint16_t permissions) {
    if (!fs || !fs->dev.write) return EFS_READONLY;
    Node n;
    Lookup at;
    TRY(resolve(fs,path,&at,&n));
    if (n.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    n.inode.uid=uid;
    n.inode.gid=gid;
    n.inode.permissions=permissions&0777;
    n.inode.flags|=EFS_PERMISSIONS;
    return inode_io(fs,at.id,&n.inode,1);
}

int efs_create(Efs *fs, const char *path, uint32_t mode) {
    // Old callers (including image tools) retain the legacy defaults.
    return efs_create_as(fs,path,mode,0,0,UINT16_MAX);
}

static int create_node(Efs *fs,const char *path,uint32_t mode,uint32_t uid,uint32_t gid,
                       uint16_t permissions,const char *target);

static int op_symlink(Efs *fs, const char *target, const char *path) {
    if (!fs || !target || !link_target(target) || !path || *path != '/' ||
        strcmp(path, target+3)) return EFS_INVALID;
    return create_node(fs,path,EFS_SYMLINK,0,0,0777,target);
}

static int op_create_as(Efs *fs,const char *path,uint32_t mode,uint32_t uid,uint32_t gid,uint16_t permissions) {
    if (!fs || (mode != EFS_FILE && mode != EFS_DIR)) return EFS_INVALID;
    return create_node(fs,path,mode,uid,gid,permissions,NULL);
}

static int create_node(Efs *fs,const char *path,uint32_t mode,uint32_t uid,uint32_t gid,
                       uint16_t permissions,const char *target) {
    if (!fs->dev.write) return EFS_READONLY;
    Lookup at;
    Node dir;
    int rc = walk(fs, path, &at, &dir, 0, 0);
    if (!rc) return EFS_EXISTS;
    if (rc != EFS_NOTFOUND || at.name[at.len]) return rc;
    if (dir.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    EfsInode inode;
    uint64_t id;
    for (id = 2; id <= fs->sb.inode_count; ++id) {
        TRY(inode_io(fs, (uint32_t)id, &inode, 0));
        if (inode.mode == EFS_FREE) break;
    }
    if (id > fs->sb.inode_count) return EFS_FULL;
    EfsDirEntry ent = {.inode_num = (uint32_t)id, .file_type = (uint8_t)mode,
                       .name_len = (uint16_t)at.len};
    memcpy(ent.name, at.name, at.len);
    uint64_t end = at.slot + sizeof(ent);
    TRY(reserve(fs, &dir, ceil_div(end, EFS_BLOCK_SIZE)));
    uint64_t ts = now(&fs->dev);
    inode = (EfsInode){.mode = mode, .created_ts = ts, .modified_ts = ts};
    if (permissions!=UINT16_MAX) {
        inode.uid=uid;
        inode.gid=gid;
        inode.permissions=permissions&0777;
        inode.flags=EFS_PERMISSIONS;
    }
    if (target) {
        inode.flags |= EFS_IMMUTABLE;
        inode.size_bytes = strlen(target);
        memcpy(inode.extents, target, inode.size_bytes+1);
    }
    TRY(inode_io(fs, ent.inode_num, &inode, 1));
    TRY(transfer(fs, &dir, at.slot, NULL, &ent, sizeof(ent)));
    if (end > dir.inode.size_bytes) dir.inode.size_bytes = end;
    return save(fs, at.parent, &dir);
}

int efs_readdir(Efs *fs, const char *path, uint64_t *cursor, EfsDirEntry *out) {
    if (!cursor || !out) return EFS_INVALID;
    Lookup at;
    Node dir;
    TRY(resolve(fs, path, &at, &dir));
    if (dir.inode.mode != EFS_DIR) return EFS_NOTDIR;
    while (*cursor < dir.inode.size_bytes / sizeof(*out)) {
        TRY(transfer(fs, &dir, *cursor * sizeof(*out), out, NULL, sizeof(*out)));
        ++*cursor;
        if (out->inode_num) return 1;
    }
    return 0;
}

static int empty_dir(Efs *fs, Node *n) {
    EfsDirEntry entry;
    for (uint64_t pos = 0; pos < n->inode.size_bytes; pos += sizeof(entry)) {
        TRY(transfer(fs, n, pos, &entry, NULL, sizeof(entry)));
        if (entry.inode_num) return EFS_NOTEMPTY;
    }
    return EFS_OK;
}

static int clear_slot(Efs *fs, Node *dir, uint64_t slot) {
    EfsDirEntry entry;
    TRY(transfer(fs, dir, slot, NULL, NULL, sizeof(entry)));
    while (dir->inode.size_bytes) {
        uint64_t pos = dir->inode.size_bytes - sizeof(entry);
        TRY(transfer(fs, dir, pos, &entry, NULL, sizeof(entry)));
        if (entry.inode_num) break;
        dir->inode.size_bytes = pos;
    }
    trim(fs, dir, ceil_div(dir->inode.size_bytes, EFS_BLOCK_SIZE));
    return EFS_OK;
}

static int op_link(Efs *fs,const char *src,const char *dest) {
    if (!fs) return EFS_INVALID;
    if (!fs->dev.write) return EFS_READONLY;
    Lookup from,to;
    Node file,dir;
    TRY(walk(fs,src,&from,&file,0,0));
    if (file.inode.mode!=EFS_FILE) return EFS_INVALID;
    if (file.inode.extra_links>=65534) return EFS_FULL;
    int rc=walk(fs,dest,&to,&dir,0,0);
    if (!rc) return EFS_EXISTS;
    if (rc!=EFS_NOTFOUND || to.name[to.len]) return rc;
    if ((file.inode.flags|dir.inode.flags)&EFS_IMMUTABLE) return EFS_READONLY;
    EfsDirEntry entry={.inode_num=from.id,.file_type=EFS_FILE,.name_len=to.len};
    memcpy(entry.name,to.name,to.len);
    uint64_t end=to.slot+sizeof entry;
    TRY(reserve(fs,&dir,ceil_div(end,EFS_BLOCK_SIZE)));
    file.inode.extra_links++;
    TRY(inode_io(fs,from.id,&file.inode,1));
    rc=transfer(fs,&dir,to.slot,NULL,&entry,sizeof entry);
    if (rc) {
        file.inode.extra_links--;
        TRY(inode_io(fs,from.id,&file.inode,1));
        return rc;
    }
    if (end>dir.inode.size_bytes) dir.inode.size_bytes=end;
    return save(fs,to.parent,&dir);
}

static int drop_name(Efs *fs,uint32_t id,Node *n) {
    if (n->inode.extra_links) {
        n->inode.extra_links--;
        return inode_io(fs,id,&n->inode,1);
    }
    trim(fs,n,0);
    EfsInode empty={0};
    return inode_io(fs,id,&empty,1);
}

static int op_rename(Efs *fs, const char *src, const char *dst) {
    if (!fs) return EFS_INVALID;
    if (!fs->dev.write) return EFS_READONLY;
    Lookup from, to;
    Node node, dir;
    TRY(walk(fs, src, &from, &node, 0, 0));
    if (node.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    if (from.id == EFS_ROOT) return EFS_INVALID;
    uint32_t mode = node.inode.mode;
    int rc = walk(fs, dst, &to, &node, from.id, 0);
    if (!rc) {
        if (node.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
        if (to.id == EFS_ROOT) return EFS_INVALID;
        if (to.id == from.id) return EFS_OK;
        if (node.inode.mode != mode) return mode == EFS_DIR ? EFS_NOTDIR : EFS_ISDIR;
        if (mode == EFS_DIR) TRY(empty_dir(fs, &node));
    } else if (rc != EFS_NOTFOUND || to.name[to.len]) return rc;
    EfsDirEntry ent = {.inode_num = from.id, .file_type = (uint8_t)mode,
                       .name_len = (uint16_t)to.len};
    memcpy(ent.name, to.name, to.len);
    if (!to.id && to.parent == from.parent) to.slot = from.slot;
    TRY(load(fs,from.parent,&dir));
    if (dir.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    TRY(load(fs, to.parent, &dir));
    if (dir.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    uint64_t end = to.slot + sizeof(ent);
    TRY(reserve(fs, &dir, ceil_div(end, EFS_BLOCK_SIZE)));
    TRY(transfer(fs, &dir, to.slot, NULL, &ent, sizeof(ent)));
    if (end > dir.inode.size_bytes) dir.inode.size_bytes = end;
    if (to.id) {
        TRY(drop_name(fs,to.id,&node));
    }
    if (to.parent != from.parent) {
        TRY(save(fs, to.parent, &dir));
        TRY(load(fs, from.parent, &dir));
    }
    if (to.parent != from.parent || to.slot != from.slot)
        TRY(clear_slot(fs, &dir, from.slot));
    return save(fs, from.parent, &dir);
}

static int op_remove(Efs *fs, const char *path) {
    if (!fs) return EFS_INVALID;
    if (!fs->dev.write) return EFS_READONLY;
    Node n, dir;
    Lookup at;
    TRY(walk(fs, path, &at, &n, 0, 0));
    if (at.id == EFS_ROOT) return EFS_INVALID;
    if (n.inode.mode == EFS_DIR) TRY(empty_dir(fs, &n));
    TRY(load(fs, at.parent, &dir));
    if ((dir.inode.flags|n.inode.flags)&EFS_IMMUTABLE) return EFS_READONLY;
    TRY(clear_slot(fs, &dir, at.slot));
    TRY(drop_name(fs,at.id,&n));
    return save(fs, at.parent, &dir);
}

int efs_read(Efs *fs, const char *path, uint64_t offset, void *data,
             size_t length, size_t *bytes_read) {
    if (!bytes_read || (!data && length)) return EFS_INVALID;
    *bytes_read = 0;
    Node n;
    Lookup at;
    TRY(resolve(fs, path, &at, &n));
    if (n.inode.mode != EFS_FILE) return EFS_ISDIR;
    if (offset >= n.inode.size_bytes) return EFS_OK;
    uint64_t available = n.inode.size_bytes - offset;
    if (length > available) length = (size_t)available;
    TRY(transfer(fs, &n, offset, data, NULL, length));
    *bytes_read = length;
    return EFS_OK;
}

static int op_write(Efs *fs, const char *path, uint64_t offset, const void *data, size_t length) {
    if (!fs || (!data && length) || length > UINT64_MAX - offset) return EFS_INVALID;
    if (!fs->dev.write) return EFS_READONLY;
    Node n;
    Lookup at;
    TRY(resolve(fs, path, &at, &n));
    if (n.inode.mode != EFS_FILE) return EFS_ISDIR;
    if (n.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    if (offset > n.inode.size_bytes) return EFS_INVALID;
    if (!length) return EFS_OK;
    uint64_t end = offset + length;
    TRY(reserve(fs, &n, ceil_div(end, EFS_BLOCK_SIZE)));
    TRY(transfer(fs, &n, offset, NULL, data, length));
    if (end > n.inode.size_bytes) n.inode.size_bytes = end;
    return save(fs, at.id, &n);
}

static int op_truncate(Efs *fs, const char *path, uint64_t size) {
    if (!fs) return EFS_INVALID;
    if (!fs->dev.write) return EFS_READONLY;
    Node n;
    Lookup at;
    TRY(resolve(fs, path, &at, &n));
    if (n.inode.mode != EFS_FILE) return EFS_ISDIR;
    if (n.inode.flags&EFS_IMMUTABLE) return EFS_READONLY;
    uint64_t old = n.inode.size_bytes;
    uint64_t blocks = ceil_div(size, EFS_BLOCK_SIZE);
    if (size > old) {
        TRY(reserve(fs, &n, blocks));
        TRY(transfer(fs, &n, old, NULL, NULL, size - old));
    } else trim(fs, &n, blocks);
    n.inode.size_bytes = size;
    return save(fs, at.id, &n);
}

const char *efs_error(int result) {
    static const char *const messages[] = {
        "success", "invalid argument", "I/O failure", "invalid or damaged EFS1 volume",
        "out of memory", "no free blocks or inodes", "path not found", "already exists",
        "not a directory", "is a directory", "directory not empty", "read-only volume",
        "extent limit reached", "filename exceeds 55 bytes"
    };
    if (result > 0 || result < EFS_NAMETOOLONG) return "unknown error";
    return messages[-result];
}

int efs_set_mtime(Efs *fs, const char *path, uint64_t seconds) {
    return finish(fs, op_set_mtime(fs, path, seconds));
}

int efs_setattr(Efs *fs,const char *path,uint32_t uid,uint32_t gid,uint16_t permissions) {
    return finish(fs, op_setattr(fs, path, uid, gid, permissions));
}

int efs_symlink(Efs *fs, const char *target, const char *path) {
    return finish(fs, op_symlink(fs, target, path));
}

int efs_create_as(Efs *fs,const char *path,uint32_t mode,uint32_t uid,uint32_t gid,uint16_t permissions) {
    return finish(fs, op_create_as(fs, path, mode, uid, gid, permissions));
}

int efs_link(Efs *fs,const char *src,const char *dest) {
    return finish(fs, op_link(fs, src, dest));
}

int efs_rename(Efs *fs, const char *src, const char *dst) {
    return finish(fs, op_rename(fs, src, dst));
}

int efs_remove(Efs *fs, const char *path) {
    return finish(fs, op_remove(fs, path));
}

int efs_write(Efs *fs, const char *path, uint64_t offset, const void *data, size_t length) {
    return finish(fs, op_write(fs, path, offset, data, length));
}

int efs_truncate(Efs *fs, const char *path, uint64_t size) {
    return finish(fs, op_truncate(fs, path, size));
}
