# EFS

EFS is a little-endian, extent-based filesystem for EFI64-DOS. It includes a C11 static library and a POSIX host tool for raw EFS1 images. The library uses caller-supplied block I/O. The EFI64-DOS kernel mounts EFS alongside FAT. The BIOS and UEFI menu loaders share [a read-only boot reader](include/efs_boot.h) for loading the kernel from EFS.

EFI64-DOS boot images store a nonzero little-endian 32-bit volume identifier at superblock offset 64. The loader passes it to the kernel to find the boot EFS as `C:`. The installer assigns a fresh identifier to the target. Generic EFS volumes can leave it zero.

## Build and try it

From this directory on macOS or Linux, run the following commands to build, test, and create a 16 MiB image.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure

build/efsctl mkfs demo.img 4096
build/efsctl mkdir demo.img /docs
build/efsctl put demo.img README.md "/docs/EFS guide.md"
build/efsctl ls demo.img /docs
build/efsctl cat demo.img "/docs/EFS guide.md"
build/efsctl get demo.img "/docs/EFS guide.md" copy.md
cmp README.md copy.md
build/efsctl rm demo.img "/docs/EFS guide.md"
build/efsctl rm demo.img /docs
build/efsctl info demo.img
```

`mkfs IMAGE BLOCKS [INODES]` takes a count of 4096-byte blocks. By default it reserves one inode per four blocks, bounded to 16–65536 inodes. The image contains a single volume starting at byte zero. There is no partition table. The tool refuses to overwrite an existing image with `mkfs` or an existing destination with `put` or `get`. Use only one writer and close other mounts before editing an image.

## Mount an image with FUSE

The optional `efsfuse` program mounts a raw EFS1 image or the first primary MBR partition of type `0xEA` in an EFI64-DOS boot image. It opens the image read/write. **Stop QEMU first and unmount before starting QEMU or rebuilding the image.** The tools use advisory locks, which other image writers may ignore.

Install pkg-config and a FUSE 3 development package. On macOS the wrapper was tested with Fuse-T. CMake automatically enables the target if it finds the fuse3 package. Run these commands from this repository.

```sh
cmake -S . -B build -DEFS_BUILD_FUSE=ON
cmake --build build --target efsfuse
mkdir -p build/mnt
build/efsfuse ../cmake-build-debug/efi64dos.img "$PWD/build/mnt"
ls build/mnt
printf 'Hello from the host\n' > build/mnt/MESSAGE.TXT
```

Unmount with `umount "$PWD/build/mnt"` on macOS or `fusermount3 -u "$PWD/build/mnt"` on Linux. To keep the mount process in the foreground, append `-f` to the mount command and use a second terminal for file operations. macOS may create additional AppleDouble files beginning with `._`.

The wrapper serializes operations and supports directories, read/write, zero-filled extension, truncation, deletion, rename and fsync. The host FUSE adapter synthesizes mount-user ownership and modes independently of the guest. EFS1 has no general-purpose symlinks, extended attributes or persistent open-file identifiers. Close files before moving or deleting them. A seek past EOF followed by a write allocates the intervening space.

## EFI64-DOS build

With the EFI64-DOS SDK and Newlib installed, build the x86-64 COFF library with the SDK toolchain.

```sh
cmake -S . -B build/target \
  -DCMAKE_TOOLCHAIN_FILE=/usr/local/efi64dos-sdk/lib/cmake/efi64dos/efi64dos-toolchain.cmake
cmake --build build/target
```

Include [efs.h](include/efs.h) and link the archive or use the CMake target `EFS::efs` via `add_subdirectory`. The library requires calloc, free, memchr, memcmp, memcpy and memset.

1. Fill an `EfsDevice` with the volume block count, device context and callbacks. Each transfer reads or writes exactly 4096 bytes and returns zero on success. For a 512-byte sector device, transfer eight sectors beginning at `partition_start_lba + 8 * block`. Convert a successful EFI64-DOS disk call to zero. Supply a null write callback for read-only access. Optional `now` returns Unix seconds, defaulting to zero.
2. Call `efs_format(&device, inode_count)` only to initialize a volume. **Formatting destroys existing filesystem metadata.** Open a formatted volume with `efs_mount(&fs, &device)`. Keep the callback context alive until `efs_unmount(fs)`.
3. Use `efs_create` with `EFS_FILE` or `EFS_DIR`, then `efs_read`, `efs_write`, `efs_truncate`, `efs_stat`, `efs_readdir`, `efs_rename` and `efs_remove`. Paths start at root, accept either slash style and compare names byte for byte. The kernel enables `efs_dos_lookup` for ASCII case-insensitive fallback, preferring an exact match. Avoid filenames differing only by case on DOS volumes. Dot and double-dot components are invalid. Writes can start anywhere through EOF. Extend with truncate for zero-filled bytes. Only empty directories can be removed.
4. Functions report negative errors through `efs_error`. A read at EOF succeeds with zero bytes. Directory enumeration takes a cursor initialized to zero and returns 1 per entry and 0 at the end.

## EFS1 disk format

| Region | Layout |
| --- | --- |
| Block 0 | 4096-byte superblock with magic `0x31534645` |
| Starting at block 1 | Allocation bitmap, one bit per volume block, low bit first. A set bit means allocated, including metadata. |
| After bitmap | 16 packed 256-byte inodes per block. Inode 1 occupies slot zero and represents the root directory. Mode 0 is free, 1 is a file and 2 is a directory. |
| Data region | File bytes, directory records and optional indirect extent blocks |

Each 24-byte extent describes a contiguous range in 4096-byte blocks. Logical ranges start at zero without gaps. The inode counts up to eight inline extents. One optional indirect block holds a 64-bit count, up to 170 more extents and eight reserved bytes. The inode's allocated block count excludes the indirect block.

Directories contain 64-byte entries. Inode number zero marks a reusable slot. Names occupy up to 55 bytes plus a NUL terminator. The byte length excludes the terminator.

Regular files can have several names on one volume. The final four bytes before the inline extents hold the number of additional names. Zero preserves the original one-name layout. The mount scan verifies this count. Deletion and rename release the inode only after the last name disappears. Older EFS tools reject volumes while multiple names point to an inode. Upgrade the tools and kernel together before using hard links.

Mounting scans the inode table and directories, checks parent links and extent ownership, and compares the reconstructed bitmap and free count with disk. The bitmap stays in memory while mounted. The mount scan also needs temporary space proportional to the inode count.

EFS1 has no journal, automatic repair or sparse files. Serialize access. A failed device transfer disables further I/O on that mount. Unmount and check the volume before reuse. An interrupted update can leave inconsistent metadata that prevents mounting.

## License

[GPL-2.0-only OR GPL-3.0-or-later](LICENSE).

## Guest ownership and permissions

The 256-byte inode keeps its file-type field and its first extent at offset
64. Bytes 48 through 59 now hold 32-bit UID and GID fields followed by
16-bit permissions and flags. `EFS_PERMISSIONS` distinguishes an explicit
mode of 0000 from older uninitialized attributes. `EFS_IMMUTABLE` prevents
data, metadata and directory changes, including by root. The guest maps
legacy files to 0644, directories and executables to 0755, `/tmp` to
0777 and `/etc/passwd` to 0600. The guest VFS checks caller credentials.
Image tools are trusted offline editors.

### System directory links

EFS inode type 3 stores an immutable, NUL-terminated relative target inline in the extent array. The byte size excludes the terminator and no blocks are allocated. Only the root links `/lib`, `/lib64` and `/include` to the matching directories in `usr/` are supported. Use `efsctl symlink IMAGE usr/lib /lib` to create one and `efsctl readlink IMAGE /lib` to inspect it. Older EFS drivers reject volumes using this extension. Upgrade EFS tools and the kernel together.
