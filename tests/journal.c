// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "efs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
#ifdef TEST_RING
#define N 1280
#define SUPER ((EfsSuperblock *)disk[0])
#define COMMITTED (b==0 && SUPER->journal_state==EFS_DIRTY)
#else
#define N 256
#define COMMITTED (b==N-33 && disk[b][0])
#endif
static unsigned char disk[N][EFS_BLOCK_SIZE], initial[N][EFS_BLOCK_SIZE], pending[N][EFS_BLOCK_SIZE];
static int cut, step, committed;

static int readblock(void *ctx, uint64_t b, void *data) {
    (void)ctx;
    memcpy(data,disk[b],EFS_BLOCK_SIZE);
    return 0;
}
static int writeblock(void *ctx, uint64_t b, const void *data) {
    (void)ctx;
    if (++step == cut) return 1;
    memcpy(disk[b],data,EFS_BLOCK_SIZE);
    if (COMMITTED) {
        committed=1;
        memcpy(pending,disk,sizeof disk);
    }
    return 0;
}
static int flush(void *ctx) {
    (void)ctx;
    return ++step == cut;
}
static EfsDevice dev = {NULL,N,readblock,writeblock,NULL,flush};

static void check_file(Efs *fs,const char *name) {
    char data[8];
    size_t bytes;
    CHECK(!efs_read(fs,name,0,data,sizeof data,&bytes));
    CHECK(bytes==5 && !memcmp(data,"hello",5));
}

int main(void) {
    Efs *fs;
    CHECK(!efs_format(&dev,64));
    CHECK(!efs_mount(&fs,&dev));
    CHECK(efs_journal_status(fs)==1);
    CHECK(!efs_create(fs,"/a",EFS_FILE));
    CHECK(!efs_write(fs,"/a",0,"hello",5));
    CHECK(!efs_create(fs,"/dir",EFS_DIR));
    efs_unmount(fs);
#ifdef TEST_RING
    CHECK(!memcmp(SUPER->journal_magic,"EFSJNL02",8));
    CHECK(SUPER->journal_state==EFS_CLEAN && SUPER->journal_seq>=3);
    SUPER->journal_head=EFS_RING_BLOCKS-1;
#endif
    memcpy(initial,disk,sizeof disk);
    for (int i=1;;i++) {
        memcpy(disk,initial,sizeof disk);
        CHECK(!efs_mount(&fs,&dev));
        step=committed=0;
        cut=i;
        int rc=efs_rename(fs,"/a","/dir/b");
        cut=0;
        efs_unmount(fs);
        CHECK(!efs_mount(&fs,&dev));
        EfsInode in;
        CHECK(efs_stat(fs,committed?"/a":"/dir/b",&in)==EFS_NOTFOUND);
        check_file(fs,committed?"/dir/b":"/a");
        efs_unmount(fs);
        if (!rc) break;
        CHECK(rc==EFS_IO);
    }
    EfsDevice ro=dev;
    ro.write=NULL;
    memcpy(disk,pending,sizeof disk);
    CHECK(!efs_mount(&fs,&ro));
    check_file(fs,"/dir/b");
    efs_unmount(fs);
    CHECK(!memcmp(disk,pending,sizeof disk));
    for (int i=1;;i++) {
        memcpy(disk,pending,sizeof disk);
        step=0;
        cut=i;
        int rc=efs_mount(&fs,&dev);
        cut=0;
        if (!rc) efs_unmount(fs);
        CHECK(!efs_mount(&fs,&dev));
        check_file(fs,"/dir/b");
        efs_unmount(fs);
        if (!rc) break;
        CHECK(rc==EFS_IO);
    }
    for (unsigned i=0;i<2;i++) {
#ifdef TEST_RING
        unsigned b=i ? N-EFS_RING_BLOCKS : N-1;
#else
        unsigned b=N-33+i;
#endif
        memcpy(disk,pending,sizeof disk);
        disk[b][8]^=1;
        step=0;
        CHECK(efs_mount(&fs,&dev)==EFS_CORRUPT && step==0);
    }
    // File contents bypass the 32-slot metadata journal. The final
    // metadata commit exposes the new length only after data is durable.
    static unsigned char large[40*EFS_BLOCK_SIZE], copy[sizeof large];
    memset(large,0x5a,sizeof large);
    memcpy(disk,initial,sizeof disk);
    CHECK(!efs_mount(&fs,&dev));
    CHECK(!efs_create(fs,"/large",EFS_FILE));
    memcpy(initial,disk,sizeof disk);
    efs_unmount(fs);
    for (int i=1;;i++) {
        memcpy(disk,initial,sizeof disk);
        CHECK(!efs_mount(&fs,&dev));
        step=committed=0;
        cut=i;
        int rc=efs_write(fs,"/large",0,large,sizeof large);
        cut=0;
        efs_unmount(fs);
        CHECK(!efs_mount(&fs,&dev));
        size_t bytes;
        CHECK(!efs_read(fs,"/large",0,copy,sizeof copy,&bytes));
        CHECK(bytes==(committed?sizeof large:0));
        CHECK(!memcmp(large,copy,bytes));
        efs_unmount(fs);
        if (!rc) break;
        CHECK(rc==EFS_IO);
    }
    puts("journal recovery passed");
}
