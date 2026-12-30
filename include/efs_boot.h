// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Allocation-free EFS1 reader shared by real-mode and UEFI loaders.
// The caller supplies a 4 KiB buffer, partition-relative reads and a sink.
#ifndef EFS_BOOT_H
#define EFS_BOOT_H
#include "efs.h"

typedef struct {
    void *context;
    uint8_t *buf;
    uint32_t blocks, table, inodes, data;
    int (*read)(void *, uint32_t);
    int (*emit)(void *, uint32_t offset, uint32_t length, uint32_t file_size);
    uint32_t volume_id;
} EfsBoot;

static int bootInode(EfsBoot *v, uint32_t id, EfsInode *n) {
    if (!id || id > v->inodes || !v->read(v->context, v->table + (id-1)/16)) return 0;
    const uint8_t *src = v->buf + ((id-1)%16)*256;
    for (unsigned i=0; i<sizeof(*n); ++i) ((uint8_t *)n)[i] = src[i];
    return n->extent_count <= EFS_INLINE && n->size_bytes <= UINT32_MAX &&
           n->allocated_blocks <= v->blocks - v->data &&
           n->size_bytes <= (n->allocated_blocks << 12);
}

static int bootExtent(EfsBoot *v, EfsInode *n, unsigned index, EfsExtent *out) {
    const EfsExtent *e;
    if (index < n->extent_count) e = n->extents + index;
    else {
        if (n->extent_count != EFS_INLINE || n->indirect_ext_blk < v->data ||
            n->indirect_ext_blk >= v->blocks || !v->read(v->context, n->indirect_ext_blk)) return 0;
        const EfsIndirect *ind = (const EfsIndirect *)v->buf;
        if (ind->count > EFS_EXTRA || index - EFS_INLINE >= ind->count) return 0;
        e = &ind->extents[index - EFS_INLINE];
    }
    if (e->physical_blk < v->data || e->physical_blk >= v->blocks ||
        !e->block_count || e->block_count > v->blocks - e->physical_blk) return 0;
    out->physical_blk = e->physical_blk;
    out->logical_blk = e->logical_blk;
    out->block_count = e->block_count;
    return 1;
}

static uint32_t bootEfsRead(EfsBoot *v, const char *path, uint32_t limit, int kernel) {
    if (!v->blocks || !v->read(v->context, 0) || *path++ != '/') return 0;
    const EfsSuperblock *s = (const EfsSuperblock *)v->buf;
    if (s->magic != EFS_MAGIC || s->total_blocks != v->blocks ||
        s->bitmap_start_blk != 1 || s->bitmap_blocks != ((v->blocks-1)/32768 + 1) ||
        s->inode_table_blk != 1+s->bitmap_blocks || s->inode_count < 2 ||
        s->inode_count > UINT32_MAX || s->data_start_blk >= v->blocks ||
        s->data_start_blk != s->inode_table_blk + ((s->inode_count+15)>>4)) return 0;
    v->volume_id = 0;
    for (unsigned i=0; i<4; ++i) v->volume_id |= (uint32_t)s->reserved[i] << (8*i);
    v->table = s->inode_table_blk;
    v->data = s->data_start_blk;
    v->inodes = s->inode_count;
    uint32_t id = EFS_ROOT;
    for (;;) {
        EfsInode n;
        if (!bootInode(v,id,&n)) return 0;
        unsigned len = 0;
        while (path[len] && path[len] != '/') ++len;
        if (len) {
            if (len > EFS_NAME_MAX || n.mode != EFS_DIR || n.size_bytes % 64) return 0;
        } else if (n.mode != EFS_FILE || n.size_bytes < (kernel ? 112 : 1) || n.size_bytes > limit) return 0;
        uint32_t pos = 0;
        id = 0;
        for (unsigned i=0; pos<n.size_bytes && !id; ++i) {
            EfsExtent e;
            if (!bootExtent(v,&n,i,&e) || e.logical_blk != (pos>>12) ||
                e.logical_blk + e.block_count > n.allocated_blocks) return 0;
            for (uint32_t b=0; b<e.block_count && pos<n.size_bytes && !id; ++b) {
                if (!v->read(v->context, (uint32_t)e.physical_blk+b)) return 0;
                uint32_t bytes = (uint32_t)n.size_bytes-pos;
                if (bytes > EFS_BLOCK_SIZE) bytes = EFS_BLOCK_SIZE;
                if (!len) {
                    // A small configuration file stays in the caller's block buffer.
                    if (!kernel) return bytes;
                    if (!pos && (v->buf[0]!='M' || v->buf[1]!='Z')) return 0;
                    if (!v->emit(v->context,pos,bytes,n.size_bytes)) return 0;
                } else for (unsigned j=0; j<bytes; j+=64) {
                    const EfsDirEntry *d = (const EfsDirEntry *)(v->buf+j);
                    if (!d->inode_num || d->name_len != len || d->name[len]) continue;
                    unsigned k=0;
                    while (k<len) {
                        char c=d->name[k];
                        if (!kernel && c>='A' && c<='Z') c+='a'-'A';
                        if (c!=path[k]) break;
                        ++k;
                    }
                    if (k==len) { id=d->inode_num; break; }
                }
                pos += bytes;
            }
        }
        if (!len) return pos;
        if (!id) return 0;
        path += len;
        if (*path) ++path;
    }
}
static uint32_t bootEfsKernel(EfsBoot *v,const char *path,uint32_t limit) {
    return bootEfsRead(v,path,limit,1);
}
static inline uint32_t bootEfsConfig(EfsBoot *v,const char *path,uint32_t limit) {
    return limit<=EFS_BLOCK_SIZE ? bootEfsRead(v,path,limit,0) : 0;
}
#endif
