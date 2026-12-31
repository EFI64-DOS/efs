// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// One transaction per mutating call. Caller serializes access to the volume.
// The entire commit record fits in the first atomic sector of a 4K block.
typedef struct {
    uint32_t magic, count, checksum, reserved;
    uint64_t target[JMAX];
    uint32_t crc[JMAX];
} Commit;
_Static_assert(sizeof(Commit) <= 512, "commit record");
#define COMMIT_MAGIC 0x314a4645u

static uint32_t crc32_block(const void *data, size_t size) {
    const uint8_t *p = data;
    uint32_t v = UINT32_MAX;
    while (size--) {
        v ^= *p++;
        for (int i = 0; i < 8; i++)
            v = (v >> 1) ^ ((v & 1) ? 0xedb88320u : 0);
    }
    return ~v;
}

static int barrier(Efs *fs) {
    if (fs->dev.flush && fs->dev.flush(fs->dev.context)) fs->failed = 1;
    return fs->failed ? EFS_IO : EFS_OK;
}

static void discard(Efs *fs) {
    while (fs->count) free(fs->redo[--fs->count]);
}

static int write_block(Efs *fs, uint64_t b, const void *src) {
    if (!fs->journal) return direct_write(fs, b, src);
    if (!fs->dev.write) return EFS_READONLY;
    if (b >= fs->limit) return EFS_CORRUPT;
    for (unsigned i = 0; i < fs->count; i++) {
        if (fs->dest[i] == b) {
            memcpy(fs->redo[i], src, EFS_BLOCK_SIZE);
            return EFS_OK;
        }
    }
    if (fs->count == JMAX) return EFS_FULL;
    uint8_t *p = malloc(EFS_BLOCK_SIZE);
    if (!p) return EFS_NOMEM;
    memcpy(p, src, EFS_BLOCK_SIZE);
    fs->dest[fs->count] = b;
    fs->redo[fs->count++] = p;
    return EFS_OK;
}

// The active record is rooted by the first sector of the superblock. Only
// DIRTY references a published record. CLEAN points to the next free slot.
static uint64_t slot(Efs *fs,unsigned delta) {
    return fs->limit + (fs->ring ? (fs->sb.journal_head+delta)%EFS_RING_BLOCKS : delta);
}

static int checkpoint(Efs *fs) {
    for (unsigned i = 0; i < fs->count; i++)
        if (!fs->ring || fs->dest[i])
            TRY(direct_write(fs, fs->dest[i], fs->redo[i]));
    TRY(barrier(fs));
    if (fs->ring) {
        fs->sb.journal_head=(fs->sb.journal_head+1+fs->count)%EFS_RING_BLOCKS;
        fs->sb.journal_state=EFS_CLEAN;
        fs->sb.journal_seq++;
        TRY(direct_write(fs,0,&fs->sb));
        return barrier(fs);
    }
    memset(fs->buf, 0, EFS_BLOCK_SIZE);
    TRY(direct_write(fs, fs->limit, fs->buf));
    return barrier(fs);
}

static int commit(Efs *fs) {
    Commit h = {.magic = COMMIT_MAGIC, .count = fs->count};
    for (unsigned i = 0; i < fs->count; i++) {
        h.target[i] = fs->dest[i];
        h.crc[i] = crc32_block(fs->redo[i], EFS_BLOCK_SIZE);
        TRY(direct_write(fs, slot(fs,1+i), fs->redo[i]));
    }
    TRY(barrier(fs)); // File data and journal payload precede publication.
    if (fs->ring) h.reserved=(uint32_t)fs->sb.journal_seq;
    h.checksum = crc32_block(&h, sizeof(h));
    memset(fs->buf, 0, EFS_BLOCK_SIZE);
    memcpy(fs->buf, &h, sizeof(h));
    TRY(direct_write(fs, slot(fs,0), fs->buf));
    TRY(barrier(fs));
    if (fs->ring) {
        fs->sb.journal_state=EFS_DIRTY;
        TRY(direct_write(fs,0,&fs->sb));
        TRY(barrier(fs));
    }
    return checkpoint(fs);
}

// Present the committed view to check_volume before modifying any home block.
static int recover(Efs *fs) {
    fs->limit = fs->sb.total_blocks;
    fs->ring=!memcmp(fs->sb.journal_magic,"EFSJNL02",8);
    if (!fs->ring && memcmp(fs->sb.journal_magic,"EFSJNL01",8))
        return !memcmp(fs->sb.journal_magic,"EFSJNL",6) ? EFS_CORRUPT : EFS_OK;
    unsigned blocks=fs->ring ? EFS_RING_BLOCKS : JMAX+1;
    if (fs->limit - fs->sb.data_start_blk <= blocks) return EFS_CORRUPT;
    if (fs->dev.write && !fs->dev.flush) return EFS_INVALID;
    fs->journal = 1;
    fs->limit -= blocks;
    if (fs->ring) {
        if (fs->sb.journal_head>=blocks || fs->sb.journal_state>EFS_DIRTY) return EFS_CORRUPT;
        if (fs->sb.journal_state==EFS_CLEAN) return EFS_OK;
    }
    TRY(read_block(fs, slot(fs,0), fs->buf));
    Commit h;
    memcpy(&h, fs->buf, sizeof(h));
    if (!h.magic && !fs->ring) {
        for (size_t i = 0; i < sizeof(h); i++)
            if (fs->buf[i]) return EFS_CORRUPT;
        return EFS_OK;
    }
    uint32_t crc = h.checksum;
    h.checksum = 0;
    if (h.magic != COMMIT_MAGIC || !h.count || h.count > JMAX ||
        (fs->ring && h.reserved!=(uint32_t)fs->sb.journal_seq) ||
        crc != crc32_block(&h, sizeof(h))) return EFS_CORRUPT;
    for (unsigned i = 0; i < h.count; i++) {
        if (h.target[i] >= fs->limit) return EFS_CORRUPT;
        for (unsigned j = 0; j < i; j++)
            if (h.target[i] == h.target[j]) return EFS_CORRUPT;
        uint8_t *p = malloc(EFS_BLOCK_SIZE);
        if (!p) return EFS_NOMEM;
        fs->dest[i] = h.target[i];
        fs->redo[fs->count++] = p;
        TRY(read_block(fs, slot(fs,1+i), p));
        if (crc32_block(p, EFS_BLOCK_SIZE) != h.crc[i]) return EFS_CORRUPT;
        if (!h.target[i]) {
            if (fs->ring) {
                EfsSuperblock *redo=(void *)p;
                if (redo->journal_state!=EFS_CLEAN) return EFS_CORRUPT;
                redo->journal_state=EFS_DIRTY;
            } else fs->sb.free_blocks = ((EfsSuperblock *)p)->free_blocks;
            if (memcmp(&fs->sb, p, sizeof(fs->sb))) return EFS_CORRUPT;
        }
    }
    return EFS_OK;
}

static int finish(Efs *fs, int rc) {
    if (!fs || !fs->journal || !fs->dev.write) return rc;
    if (rc == EFS_OK && fs->count) rc = commit(fs);
    int restore=fs->count || fs->dirty_first!=UINT64_MAX;
    discard(fs);
    if (rc) fs->cached_table = 0;
    if (rc && restore && !fs->failed) {
        // Only the free count is mutable. Retain the validated layout.
        TRY(read_block(fs, 0, fs->buf));
        memcpy(&fs->sb.free_blocks, fs->buf+offsetof(EfsSuperblock,free_blocks),
               sizeof(fs->sb.free_blocks));
        for (uint64_t i = 0; i < fs->sb.bitmap_blocks; i++)
            TRY(read_block(fs, 1 + i, fs->bitmap + i * EFS_BLOCK_SIZE));
        fs->dirty_first = UINT64_MAX;
        fs->dirty_last = 0;
        fs->hint = fs->sb.data_start_blk;
    }
    return rc;
}

int efs_journal_status(const Efs *fs) {
    return fs ? fs->journal : 0;
}
