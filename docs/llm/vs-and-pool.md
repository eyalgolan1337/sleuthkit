# Volume system and pool layers (`tsk/vs/`, `tsk/pool/`)

A **volume system** (VS) is a partition table: it splits an image into contiguous runs of sectors (partitions, also called volumes). A **pool** is a container whose volumes may use non-contiguous blocks: an APFS container, or an LVM volume group. Both layers sit between the image layer (`TSK_IMG_INFO`, see `base-and-img.md`) and the file system layer (`TSK_FS_INFO`, see `fs.md`), and both are optional: a file system can be opened directly on an image.

Read this file before writing code that enumerates partitions, opens APFS or LVM volumes, or converts a partition or pool volume into a file system handle, and before changing anything under `tsk/vs/` or `tsk/pool/`. Everything here was checked against the source at release 4.15.0.

## Layer stack and where the code lives

```
TSK_IMG_INFO  --tsk_vs_open-->  TSK_VS_INFO  --part_list-->  TSK_VS_PART_INFO
     |                                                            |
     |  tsk_pool_open_img_sing(img, byte_off)   tsk_pool_open_sing(part)
     v                                                            v
              TSK_POOL_INFO  --vol_list-->  TSK_POOL_VOLUME_INFO
                   |  pool->get_img_info(pool, pvol_block)
                   v
              TSK_IMG_INFO (itype == TSK_IMG_TYPE_POOL)  --tsk_fs_open_img*-->  TSK_FS_INFO
```

- Client code includes only `tsk/libtsk.h`. `tsk/vs/tsk_vs.h` says it is not meant to be included directly.
- `tsk/vs/` is plain C. The public API (and the inline C++ wrappers `TskVsInfo` and `TskVsPartInfo`) is in `tsk_vs.h`; internal prototypes are in `tsk_vs_i.h`. `mm_open.c` holds open/close and autodetection, `mm_part.c` the partition list, `mm_io.c` the read functions, `mm_types.c` the type-name table. Each format has one file: `dos.c` (MBR and extended tables), `gpt.c`, `bsd.c`, `sun.c`, `mac.c` (Apple Partition Map).
- `tsk/pool/` is C++ (built as C++14) behind a C API. The C API is in `tsk_pool.h` and implemented in `pool_open.cpp`, `pool_read.cpp`, `pool_types.cpp`. The classes are `TSKPool` (abstract, `tsk_pool.hpp`), `APFSPool` (`tsk_apfs.hpp`, `apfs_pool.cpp`), `LVM2Pool` (the fork's native LVM pool, `lvm2_pool_compat.hpp`, `lvm2_pool.cpp`, on the metadata reader in `lvm2_metadata.hpp`/`.cpp`), and the template `TSKPoolCompat<T>` (`pool_compat.hpp`) with its subclasses `APFSPoolCompat` and `LVM2PoolCompat`, which embed and fill the C struct. The upstream libvslvm wrapper (`LVMPool` in `tsk_lvm.hpp` and `lvm_pool.cpp`, `LVMPoolCompat` in `lvm_pool_compat.hpp`/`.cpp`) is still in the tree, unchanged and unused: nothing includes it and its sources are not compiled (see "Optional dependencies"). `img_bfio_handle.c` is a C file.
- Each directory has its own `Makefile.am` building a convenience library (`tsk/vs/Makefile.am`: `libtskvs_la_SOURCES`; `tsk/pool/Makefile.am`: `libtskpool_la_SOURCES`). The Visual Studio project `win32/libtsk/libtsk.vcxproj` compiles the five APFS/common pool sources (`apfs_pool_compat.cpp`, `apfs_pool.cpp`, `pool_open.cpp`, `pool_read.cpp`, `pool_types.cpp`) and the native LVM pool's (`lvm2_metadata.cpp`, `lvm2_pool.cpp`; added in #66 without a Windows build to check them), not the wrapper's `lvm_pool*.cpp` or `img_bfio_handle.c`.
- `tsk/img/pool.hpp` defines `IMG_POOL_INFO`, the image subtype that represents one pool volume. It records `pool_info` and `pvol_block`.

## Units and offsets

Mixing these up is the most common mistake in this area.

| Value | Unit | Relative to |
|---|---|---|
| `tsk_vs_open` `offset` argument, `TSK_VS_INFO.offset` | bytes | start of image |
| `TSK_VS_INFO.block_size` | bytes per sector | may differ from `img_info->sector_size` (see below) |
| `TSK_VS_PART_INFO.start`, `.len` | sectors of `vs->block_size` | `vs->offset`, not the start of the image |
| `tsk_vs_read_block` `a_addr` | sectors | `vs->offset` |
| `tsk_vs_part_read` `a_off` | bytes | start of the partition |
| `tsk_vs_part_read_block` `a_addr` | sectors | start of the partition |
| `tsk_pool_open_img*` `offset`, `TSK_POOL_INFO.img_offset` | bytes | start of image |
| `tsk_pool_read` `a_off` | bytes | start of the pool (`img_offset` is added) |
| `TSK_POOL_INFO.block_size`, `.num_blocks` | APFS: container block size and count. LVM: 512, and the size of the volume group (every extent of every physical volume) in 512-byte sectors. | |
| `TSK_POOL_VOLUME_INFO.block` | APFS: block number of the volume superblock. LVM: logical volume index + 1, a number, not a location. Either way it is the `pvol_block` to pass to `get_img_info`. | start of the pool (APFS) |
| `TSK_POOL_VOLUME_INFO.num_blocks` | APFS: container blocks allocated to the volume. LVM: the volume's size in 512-byte sectors. | |
| `tsk_fs_open_img*` `a_offset` | bytes | start of the image that is passed in; for an LVM pool image, pass `pool->img_offset` (see below) |

The byte offset of a partition in the image is always:

```c
TSK_OFF_T off = part->vs->offset + (TSK_OFF_T) part->start * part->vs->block_size;
```

`tsk_fs_open_vol`, `tsk_pool_open_sing` and `tsk_pool_open` all compute exactly this. Use `vs->block_size`, never `img->sector_size`, because `tsk_vs_gpt_open` retries with 512, 1024, ... 8192 bytes when the image sector size fails, and `tsk_vs_mac_open` swaps between 512 and 4096.

## Volume system API

Signatures, copied from `tsk/vs/tsk_vs.h`:

```c
typedef TSK_WALK_RET_ENUM(*TSK_VS_PART_WALK_CB) (TSK_VS_INFO * a_vs,
    const TSK_VS_PART_INFO * a_vs_part, void *a_ptr);

TSK_VS_INFO *tsk_vs_open(TSK_IMG_INFO *, TSK_DADDR_T, TSK_VS_TYPE_ENUM);
void tsk_vs_close(TSK_VS_INFO *);
const TSK_VS_PART_INFO *tsk_vs_part_get(const TSK_VS_INFO *, TSK_PNUM_T idx);
uint8_t tsk_vs_part_walk(TSK_VS_INFO * vs, TSK_PNUM_T start, TSK_PNUM_T last,
    TSK_VS_PART_FLAG_ENUM flags, TSK_VS_PART_WALK_CB action, void *ptr);
ssize_t tsk_vs_read_block(TSK_VS_INFO * a_vs, TSK_DADDR_T a_addr, char *buf, size_t len);
ssize_t tsk_vs_part_read(const TSK_VS_PART_INFO * a_vs_part, TSK_OFF_T a_off, char *buf, size_t len);
ssize_t tsk_vs_part_read_block(const TSK_VS_PART_INFO * a_vs_part, TSK_DADDR_T a_addr, char *buf, size_t len);
```

The type helpers are `tsk_vs_type_toid`, `tsk_vs_type_toid_utf8`, `tsk_vs_type_toname`, `tsk_vs_type_todesc`, `tsk_vs_type_supported` and `tsk_vs_type_print`.

### Opening

- `tsk_vs_open(img, offset, type)` returns NULL on error. A NULL image gives `TSK_ERR_IMG_NOFILE`. An image of type `TSK_IMG_TYPE_LOGICAL` gives `TSK_ERR_VS_UNSUPTYPE`. Every format opener fails with `TSK_ERR_VS_ARG` when `img->sector_size` is 0.
- Only DOS, BSD, Sun, Mac and GPT can be opened. `TSK_VS_TYPE_APFS` exists in `TSK_VS_TYPE_ENUM` but `tsk_vs_open` rejects it with `TSK_ERR_VS_UNSUPTYPE`; use the pool API. There is no `TSK_VS_TYPE_LVM` in 4.15; LVM is only reachable as a pool type. `TSK_VS_TYPE_DBFILLER` is a placeholder for database code and is not openable either.
- The openable types and `TSK_VS_TYPE_APFS` (0x20) are single bits; `TSK_VS_TYPE_DBFILLER` (0xF0) and `TSK_VS_TYPE_UNSUPP` (0xffff) are not, so compare those with `==`, not a bit mask.
- `tsk_vs_type_supported()` returns the OR of the five openable types. `tsk_vs_type_toid*` matches the short names `dos`, `mac`, `bsd`, `sun`, `gpt` exactly (case-sensitive), returns `TSK_VS_TYPE_UNSUPP` for anything else, and does not accept NULL.

### Autodetection order and conflict rules

With `TSK_VS_TYPE_DETECT`, `tsk_vs_open` runs every opener in the order DOS, BSD, GPT, Sun, Mac, and discards the errors of failed probes. The rules for more than one match are:

1. DOS is probed in "test" mode (`tsk_vs_dos_open(img, offset, 1)`), which rejects sector 0 when its OEM name field starts with `MSDOS`, `MSWIN` or `NTFS` (or is exactly `FAT`), so that a FAT or NTFS boot sector is not taken for an MBR. Requesting `TSK_VS_TYPE_DOS` explicitly skips this test.
2. BSD replaces DOS without reporting a conflict, because a BSD disk label lives behind a sector that carries the DOS magic.
3. GPT found from its **backup** table (`vs->is_backup == 1`) together with DOS: DOS wins and the GPT result is closed.
4. GPT found from its primary table together with DOS: GPT wins if the DOS table has a partition whose description starts with `GPT Safety` and whose `start` is at most 63 (the protective MBR). Otherwise both are closed and the call fails with `TSK_ERR_VS_MULTTYPE`. GPT together with BSD also fails with `TSK_ERR_VS_MULTTYPE`.
5. Sun or Mac together with anything found earlier fails with `TSK_ERR_VS_MULTTYPE`.
6. If nothing matched, `detectDiskEncryption` (`tsk/util/detect_encryption.h`) inspects the data at `offset`. A known encryption signature gives `TSK_ERR_VS_ENCRYPTED` with the product description as the error string.

A failed autodetect with no encryption signature returns NULL with the TSK error code left at 0; see "Known defects and traps". `TskAuto` (see `auto-hashdb-cpp.md`) treats any NULL other than `TSK_ERR_VS_MULTTYPE` as "no volume system" and tries a file system at the same offset. Callers should do the same.

### The partition list

- `vs->part_list` is a doubly linked list sorted by `start`. `addr` is the 0-based position in that sorted list and is the index used by `tsk_vs_part_get` and `tsk_vs_part_walk`. It is not the slot number in the on-disk table; that is `slot_num`, with `table_num` identifying which table (for example, which DOS extended table). Both are `int8_t` in 4.15 (`tsk_vs_part_add` takes `int8_t table, int8_t slot`), so large values wrap; see "Known defects and traps".
- Each entry has exactly one kind in `flags` (`TSK_VS_PART_FLAG_ENUM`): `ALLOC` is a real partition; `META` covers sectors that hold partition-table structures (for example the DOS table sector, DOS extended partitions, the GPT header and entry array) and can overlap the other kinds; `UNALLOC` entries are mostly synthesized by `tsk_vs_part_unused`, which every opener calls last and which adds one for every gap between non-`META` entries and for the tail of the image (`mac.c` can also mark a table entry `UNALLOC`). Synthesized entries have `table_num == -1` and `slot_num == -1` and the description `Unallocated`.
- Consequently `part_count` counts all three kinds. Filter with the flags when only real partitions are wanted.
- `desc` is a UTF-8 string owned by the list. For a GPT entry it is the entry's UTF-16 name converted to UTF-8 (empty if the conversion fails); the partition type GUID is not decoded. The GPT metadata entries are `Safety Table`, `GPT Header` and `Partition Table`. For DOS it is a type name plus the type byte, for example `NTFS / exFAT (0x07)`.
- Only the first two entries of a DOS, GPT or BSD table are checked against the image size (search for "first couple" in `dos.c`, `gpt.c`, `bsd.c`). Later entries can start or end beyond the image, so do not assume `start + len` is inside it.
- Parser limits: `gpt_load_table` rejects a header whose table start LBA is past the image and caps the entry count at 8192; `bsd_load_table` caps the slice count at 16; `dos_load_ext_table` stops a chain deeper than 128 extended tables with `TSK_ERR_VS_BLK_NUM`. `dos_load_prim_table` swallows any extended-table error (it resets the error and moves on), so the open still succeeds, with only the partitions added before the failure.

### Walking and reading

- `tsk_vs_part_walk(vs, start, last, flags, cb, ptr)` calls `cb` for entries with `start <= addr <= last` whose flags intersect `flags`. Both bounds are inclusive and must be less than `part_count`, otherwise the call returns 1 with `TSK_ERR_VS_WALK_RNG`. Pass `vs->part_count - 1` as `last` to walk everything. `flags == 0` means all kinds.
- The callback returns `TSK_WALK_CONT`, `TSK_WALK_STOP` (walk returns 0) or `TSK_WALK_ERROR` (walk returns 1). The walk does not set an error code for `TSK_WALK_ERROR`; the callback must.
- `tsk_vs_read_block` and `tsk_vs_part_read_block` require `len` to be a multiple of `vs->block_size` and otherwise return -1 with `TSK_ERR_VS_READ`. All three read functions return the byte count from `tsk_img_read` or -1.
- `tsk_vs_part_get` validates its handle (NULL or bad tag gives `TSK_ERR_VS_ARG`). `tsk_vs_part_walk`, `tsk_vs_close` and the three read functions do not check for NULL or a stale handle.

### Example: walk partitions and open a file system on each

```c
#include <tsk/libtsk.h>

static TSK_WALK_RET_ENUM
part_cb(TSK_VS_INFO *vs, const TSK_VS_PART_INFO *part, void *ptr)
{
    (void) vs; (void) ptr;
    printf("%" PRIuPNUM ": start %" PRIuDADDR " len %" PRIuDADDR " sectors (%s)\n",
        part->addr, part->start, part->len, part->desc);

    /* Opens at byte offset vs->offset + start * vs->block_size. */
    TSK_FS_INFO *fs = tsk_fs_open_vol(part, TSK_FS_TYPE_DETECT);
    if (fs == NULL) {
        tsk_error_reset();          /* no recognizable file system: not fatal */
        return TSK_WALK_CONT;
    }
    printf("  file system: %s\n", tsk_fs_type_toname(fs->ftype));
    tsk_fs_close(fs);
    return TSK_WALK_CONT;
}

int list_partitions(const TSK_TCHAR *path)
{
    TSK_IMG_INFO *img = tsk_img_open_sing(path, TSK_IMG_TYPE_DETECT, 0);
    if (img == NULL) { tsk_error_print(stderr); return 1; }

    TSK_VS_INFO *vs = tsk_vs_open(img, 0, TSK_VS_TYPE_DETECT);
    if (vs == NULL) {
        /* The error code may be 0 here. A real tool would now try
         * tsk_fs_open_img(img, 0, TSK_FS_TYPE_DETECT). */
        tsk_img_close(img);
        return 1;
    }

    uint8_t err = tsk_vs_part_walk(vs, 0, vs->part_count - 1,
        TSK_VS_PART_FLAG_ALLOC, part_cb, NULL);
    if (err) tsk_error_print(stderr);

    tsk_vs_close(vs);   /* invalidates every TSK_VS_PART_INFO */
    tsk_img_close(img); /* image last */
    return err;
}
```

### C++ wrappers

`TskVsInfo` and `TskVsPartInfo` are thin inline wrappers in `tsk_vs.h`. `TskVsInfo::open` returns 1 on error and 0 on success. `TskVsInfo::getPart` and `getImgInfo` return objects allocated with `new` that the caller must `delete`; `getPart` returns a wrapper object even when the lookup failed, so check its contents rather than the pointer. The destructor closes the volume system only if this object opened it.

## Pool API

Signatures, copied from `tsk/pool/tsk_pool.h`:

```c
const TSK_POOL_INFO *tsk_pool_open_sing(const TSK_VS_PART_INFO *part, TSK_POOL_TYPE_ENUM type);
const TSK_POOL_INFO *tsk_pool_open(int num_vols, const TSK_VS_PART_INFO *const parts[], TSK_POOL_TYPE_ENUM type);
const TSK_POOL_INFO *tsk_pool_open_img_sing(TSK_IMG_INFO *img, TSK_OFF_T offset, TSK_POOL_TYPE_ENUM type);
const TSK_POOL_INFO *tsk_pool_open_img(int num_imgs, TSK_IMG_INFO *const imgs[], const TSK_OFF_T offsets[], TSK_POOL_TYPE_ENUM type);
void tsk_pool_close(const TSK_POOL_INFO *);
ssize_t tsk_pool_read(TSK_POOL_INFO *a_fs, TSK_OFF_T a_off, char *a_buf, size_t a_len);
TSK_FS_ATTR_RUN *tsk_pool_unallocated_runs(const TSK_POOL_INFO *);
```

The type helpers are `tsk_pool_type_toid`, `tsk_pool_type_toid_utf8` (names `auto`, `apfs`, `lvm`; anything else gives `TSK_POOL_TYPE_UNSUPP`), `tsk_pool_type_toname` (NULL for an unknown id) and `tsk_pool_type_print`.

The struct `TSK_POOL_INFO` also carries three function pointers that are part of the working API even though the header marks them `\internal`, because no wrapper functions exist:

```c
void (*close)(const struct _TSK_POOL_INFO *);                       /* use tsk_pool_close */
uint8_t (*poolstat)(const struct _TSK_POOL_INFO *pool, FILE *hFile); /* 0 on success, 1 on error */
TSK_IMG_INFO* (*get_img_info)(const struct _TSK_POOL_INFO *pool, TSK_DADDR_T pvol_block);
```

### Opening

- A pool can start at any byte offset: offset 0 of an image, or the start of a partition. `tsk_pool_open_sing(part, type)` derives the offset from the partition and calls `tsk_pool_open_img_sing`.
- All four open functions return NULL on error. The array variants exist for pools that span several devices: `tsk_pool_open` takes partitions (of one image or of several), `tsk_pool_open_img` pairs of image and byte offset. An LVM pool takes the physical volumes of one volume group as its members (see "LVM pools", "Members"). `APFSPool` throws unless exactly one member is given.
- `TSK_POOL_TYPE_DETECT` tries APFS, then LVM, in every build. APFS is recognised by reading and checksum-validating the container (NX) superblock; the constructor then selects the checkpoint superblock with the highest transaction id, falling back to block 0. LVM is recognised by the physical volume's label and metadata (see "LVM pools").
- Error codes: an explicitly requested type that fails to parse gives `TSK_ERR_POOL_UNKTYPE` with the C++ exception text as the error string. A failed `DETECT` and an unknown type give `TSK_ERR_POOL_UNSUPTYPE`. For a failed `DETECT` the error string is just `"0"`; the real reason (the last type tried, so LVM's) is printed to stderr only when `tsk_verbose` is set.
- `tsk_pool_open_sing` and `tsk_pool_open` validate the partition pointer (in `tsk_pool_open`, each `parts[i]`) and the partition's `vs` pointer and tag (`TSK_ERR_POOL_ARG`). `tsk_pool_open_img` validates nothing: `imgs`, `offsets` and `num_imgs` must be correct. It reports `TSK_ERR_POOL_ARG` ("out of memory") only if building its member vectors throws `std::bad_alloc`.

### Pool volumes

`pool->vol_list` is a `next`/`prev` linked list of `num_vols` entries of `TSK_POOL_VOLUME_INFO` (it is NULL when there are no volumes). The fields are:

| Field | APFS | LVM |
|---|---|---|
| `index` | 0-based position | 0-based position in the metadata's `logical_volumes` |
| `block` | block number of the volume superblock | `index` + 1 |
| `num_blocks` | blocks allocated to the volume | volume size in 512-byte sectors |
| `desc` | volume name | logical volume name |
| `password_hint` | set only when `TSK_POOL_VOLUME_FLAG_ENCRYPTED` is set, otherwise NULL | NULL |
| `flags` | `ENCRYPTED`, `CASE_SENSITIVE` | `HIDDEN`, `NOT_OPENABLE` (the fork's) |

For both, `vol->block` is the value to pass as `pvol_block` to `get_img_info`. The command-line tools take the same number through their pool-volume option (`-B`), where 0 means "no pool"; that is why LVM uses index + 1.

### LVM pools

The native LVM pool (`LVM2Pool`, the fork's, #6) reads LVM2 metadata itself; libvslvm and libbfio are not used. `lvm2_metadata.cpp` starts with a description of the on-disk format.

- **What opens.** A physical volume: in one of the first four 512-byte sectors at the pool offset, a label `LABELONE` of type `LVM2 001` that names its own sector and has a correct checksum. The label's physical volume header lists the metadata areas; each area's header (checksum, magic, version 1, its own offset) names the committed copy of the volume group's text metadata, which may wrap around the end of the area (it then goes on right after the header) and must match its checksum. Older copies left in the area are never looked at. If the physical volume has several metadata areas, the text with the highest `seqno` is used. LVM1 is not recognised. A physical volume without a metadata area (or with none that holds valid text) has no copy of the metadata and does not open alone.
- **Limits** (#71). What the reader takes from the image is bounded whatever the image says: four sectors for the label, whose lists of areas must end within its sector; 512 bytes for each metadata area header; a committed text of at most 64 MiB (`MAX_METADATA_TEXT`), which must lie in the area as the header sizes it (the label's size of the area is not used) and is read only after its offset and size passed those checks; at most 2^20 sections, assignments and values in a text (`MAX_ELEMENTS`; a logical volume of one linear segment takes 26, so about 40000 such volumes), nested at most 16 deep. A text over a limit is not valid metadata, so the area holds none. Numbers that do not fit 64 bits, or are negative or fractions, are not numbers where one is needed. What is wrong with the volume group itself or with a physical volume's section (no identifier, no `seqno`, an `extent_size` of 0, no `pe_count`, a size in sectors past 64 bits, something that is not a section where a volume should be) fails the open. What is wrong with one logical volume's section (no identifier, no `segment_count` or one its `segment<n>` sections do not bear out, a segment without its fields, a `stripe_count` that the `stripes` list does not bear out, a size past 64 bits) costs that volume only: it is listed by name with no segments and a size of 0, and flagged (below).
- **Members** (#69). The members of an LVM pool are physical volumes of one volume group, in any order, each at its own image and offset; not all of the group's need to be given. Every member must have a label. Each member's metadata is the text with the highest `seqno` of its own metadata areas; the pool uses the one with the highest `seqno` among the members, and matches every member to its physical volume in it by the label's UUID. A member without a metadata area is accepted next to one that has the metadata. The open fails (as "no valid metadata" below) if two members' metadata name different volume groups, if a member without metadata is not a physical volume of the metadata used, or if the same physical volume is given twice. If two physical volumes of the metadata have the same name or the same identifier (#71), neither counts as a member, whatever was given: it is not known which one a member or a segment means, and the volumes on them are flagged. A member that has metadata of the group but is not listed in the metadata used (its own is older, and the physical volume was since taken out of the group; or, alone, its own metadata does not list it) is accepted and holds no volume. `pool->img_offset` is the first member's offset, so the order of the members decides where the volume starts in a pool image; it changes nothing else. `TSK_POOL_INFO.num_blocks` counts the extents of every physical volume of the metadata, present or not.
- **Volume list.** Every logical volume of the metadata, in the metadata's order, hidden ones included (a thin pool's `_tdata` and `_tmeta`, `lvol0_pmspare`, mirror and raid legs). `TSK_POOL_VOLUME_FLAG_HIDDEN` marks a volume whose `status` has no `VISIBLE`. `TSK_POOL_VOLUME_FLAG_NOT_OPENABLE` marks a volume that `get_img_info` cannot give an image for: a segment of a type other than `striped` (which is also how LVM writes a linear segment: `stripe_count = 1`) or `linear`, a stripe on a physical volume that is not a member of the pool, segments that do not make sense (no segments at all, which is also how a volume with a damaged section is listed; a gap or an overlap in the volume's extents, no stripes, no extents, more extents than the physical volume has, extents that do not divide into the stripes, a segment of several stripes with no `stripe_size`, one of 0, or stripe areas that do not divide into whole stripe units), a volume whose bytes would lie past the largest image offset (`TSK_OFF_T`), or a volume the metadata leaves in doubt (#71): its name or its identifier (compared without dashes) is also another volume's, or one of its areas shares an extent of a physical volume with another area (of another volume, of another segment or of another stripe of the same one; every volume that has such an area is flagged). The flags are worked out once, when the pool opens (`LVM2Pool::find_openable`). Damaged metadata that still parses therefore costs the volumes it makes doubtful, not the volume group. A pool opened from some of the physical volumes of a volume group still lists every volume of the group; the ones that need a missing physical volume are flagged, and `get_img_info` fails for them with `TSK_ERR_POOL_GENPOOL`.
- **Pool fields.** `block_size` is 512 whatever the device's sector size, `num_blocks` the volume group's size in sectors, `img_offset` the byte offset of the physical volume (of the first member, if several are given) in its image.
- **`poolstat`** (`pstat`) keeps the upstream layout: `Volume group <id>`, `Type: LVM`, then for each volume, in index order, `+-> Volume <id>` and `Name: <name>`. The identifiers are the metadata's (`xxxxxx-xxxx-xxxx-xxxx-xxxx-xxxx-xxxxxx`). The n-th volume printed is `-B n`. Hidden and not-openable volumes are listed like the others; the flags are only in the API.
- **Reading volumes.** `get_img_info` gives a pool image for every volume that is not flagged `NOT_OPENABLE`, hidden ones included (see "From pool volume to image to file system"). A volume's segments map its extents, in order, to extents of the physical volumes, which start at each physical volume's `pe_start`; they may lie anywhere on them, in any order, and a volume may mix linear and striped segments. A linear segment (one stripe) is one run of extents. A segment of `stripe_count` N > 1 (#70) has N areas (the `stripes` list: physical volume, first extent), each `extent_count / N` extents long; its bytes go to the areas in turn, `stripe_size` sectors at a time, as device-mapper's striped target maps them: byte `b` of the segment is in unit `u = b / unit` (`unit` = `stripe_size` × 512), in area `u % N`, at `(u / N) × unit + b % unit` from that area's start. Any `stripe_size` that divides an area into whole units is read, a power of two or not (lvm2 itself writes powers of two). `stripe_size` is ignored for one stripe. A segment of type `linear` is read like one of type `striped`, several stripes included (lvm2 writes `striped` with one stripe for a linear segment, never `linear`; the parser accepts both names). For a flagged volume `get_img_info` returns NULL with `TSK_ERR_POOL_GENPOOL`, for a `pvol_block` of 0 or past the last volume with `TSK_ERR_POOL_ARG`, in both cases with no error string.
- **Errors.** Opening sets `TSK_ERR_POOL_UNKTYPE` (type asked for) or `TSK_ERR_POOL_UNSUPTYPE` (detection), like APFS. The exception texts are the upstream wrapper's: `Unable to open LVM handle` (a member with no LVM2 label), `Unable to retrieve LVM volume group` (no valid metadata, or members that are not one volume group's physical volumes, each once).
- **Limits.** The metadata text is at most 64 MiB, sections nest at most 16 deep. Numbers other than non-negative integers that fit 64 bits are parsed and ignored.

### From pool volume to image to file system

There is no direct "open file system on pool" function that works (see the traps section). The real sequence, used by every tool in `tools/fstools/` (and `tsk_recover`, `tsk_comparedir`), is:

1. `pool = tsk_pool_open_img_sing(img, pool_byte_offset, type)` or `tsk_pool_open_sing(part, type)`.
2. `pool_img = pool->get_img_info(pool, vol->block)`. This returns a new `TSK_IMG_INFO` with `itype == TSK_IMG_TYPE_POOL`, or NULL on error.
3. `fs = tsk_fs_open_img_decrypt(pool_img, offset, fstype, password)` (or `tsk_fs_open_img`). The tools pass the same byte offset they opened the pool at.

`TskAuto::findFilesInPool` (`tsk/auto/auto.cpp`) does steps 1 and 2 for APFS and LVM. For APFS it then calls the internal `apfs_open(pool_img, 0, TSK_FS_TYPE_APFS, "")` directly. For LVM (the fork's, #68) it does step 3 for each visible volume: `tsk_fs_open_img_decrypt(pool_img, pool->img_offset, TSK_FS_TYPE_DETECT, <the file system password>)`. Any other `ctype` is reported as `TSK_ERR_POOL_UNSUPTYPE`. See `auto-hashdb-cpp.md` for the walk.

The pool image copies `size`, `sector_size`, `num_img` and the `images` pointer from the underlying image (the name array is shared, not copied) and has its own read cache and `cache_lock`. What it represents differs by type:

- **APFS.** The pool image is a pass-through to the whole underlying image: `size` is the underlying image size and reads use the same absolute offsets. It exists to carry `pool_info` and `pvol_block` to the APFS file system code. `apfs_open` (`tsk/fs/apfs_open.cpp`) requires a pool image and `TSK_FS_TYPE_APFS`, ignores the offset argument, and takes the volume from `pvol_block`. Conversely, APFS cannot be opened on a non-pool image.
- **LVM.** The pool image is the logical volume, shifted: byte 0 of the volume is at offset `pool->img_offset` in the pool image, not at 0 (the upstream wrapper's convention, which the tools rely on), so the file system is opened at `pool->img_offset` (any type, including `TSK_FS_TYPE_DETECT`). `size` is `img_offset` plus the volume's size, so the whole volume, its last byte included, is readable through `tsk_img_read`. A read that starts below `img_offset` or at or past `size` fails with `TSK_ERR_IMG_READ_OFF` (but see `base-and-img.md`, "Known defects and traps", `tsk_img_read_no_cache`, for lengths that are not a multiple of the sector size); one that runs past the end returns the bytes up to it. The pool image's read callback reads each linear segment from the member that is its physical volume, and each stripe unit of a striped segment from the member that holds that unit's area, through `tsk_img_read` on that member's image (one read per stripe unit at most, so a read across many small units makes many small member reads). The pool image's `sector_size`, `num_img` and `images` are the first member's image's. `imgstat` prints the upstream wrapper's `Image Type:\t\tLVM logical volume` and the size.

### Example: open every APFS volume in a container

```c
#include <tsk/libtsk.h>

/* `part` is a partition that holds an APFS container. When the container
 * starts at a known byte offset instead, use tsk_pool_open_img_sing(). */
int walk_apfs_pool(const TSK_VS_PART_INFO *part, const char *password)
{
    const TSK_POOL_INFO *pool = tsk_pool_open_sing(part, TSK_POOL_TYPE_APFS);
    if (pool == NULL) { tsk_error_print(stderr); return 1; }

    for (const TSK_POOL_VOLUME_INFO *vol = pool->vol_list; vol != NULL;
        vol = vol->next) {
        TSK_IMG_INFO *pool_img = pool->get_img_info(pool, vol->block);
        if (pool_img == NULL) { tsk_error_print(stderr); continue; }

        /* The offset argument is ignored for APFS; the type must be APFS. */
        TSK_FS_INFO *fs = tsk_fs_open_img_decrypt(pool_img, 0,
            TSK_FS_TYPE_APFS, password ? password : "");
        if (fs != NULL) {
            printf("volume %d (%s): root inode %" PRIuINUM "\n",
                vol->index, vol->desc, fs->root_inum);
            tsk_fs_close(fs);
        }
        else {
            tsk_error_print(stderr);
        }
        tsk_img_close(pool_img);    /* before tsk_pool_close */
    }

    tsk_pool_close(pool);           /* frees the pool and vol_list */
    return 0;
}
```

An LVM pool is walked with the same loop: skip the volumes flagged `TSK_POOL_VOLUME_FLAG_NOT_OPENABLE` (and usually the `HIDDEN` ones), and open the file system with `tsk_fs_open_img(pool_img, pool->img_offset, TSK_FS_TYPE_DETECT)`. Check `pool->ctype` at run time to choose; no feature macro is involved.

### Reading and unallocated space

- `tsk_pool_read` reads raw bytes from the underlying image at `a_off` plus the pool's image offset. It takes a non-const `TSK_POOL_INFO *` although the open functions return a const pointer, so a cast is needed. For LVM it is the same raw pass-through over the pool's first member, not a read through logical volumes.
- `tsk_pool_unallocated_runs` returns a linked list of `TSK_FS_ATTR_RUN` (`addr` and `len` in pool blocks, `offset` cumulative) that the caller frees with `tsk_fs_attr_run_free`. It returns NULL when there are no runs, on allocation failure, and always for LVM, which does not implement it.
- Neither function checks its pool argument.

### Optional dependencies

| Feature | Macro | Notes |
|---|---|---|
| APFS pools | none | always built |
| LVM pools (`LVM2Pool`, `LVM2PoolCompat`) | none | always built, no library |
| The upstream libvslvm wrapper (`LVMPool`, `LVMPoolCompat`) | `HAVE_LIBVSLVM` | unused since #66. `lvm_pool.cpp` and `lvm_pool_compat.cpp` are no longer in `libtskpool_la_SOURCES` (they are in `EXTRA_DIST`, so `make dist` still ships them) and `pool_open.cpp` no longer includes `lvm_pool_compat.hpp`. The files are byte-identical to upstream's, to keep merges easy; don't edit them. `configure` still probes libvslvm and libbfio and defines the macros; nothing in the LVM path tests them |
| `img_bfio_handle.{h,c}` (libbfio adapter over `TSK_IMG_INFO`) | `HAVE_LIBBFIO` | still compiled; only the unused wrapper called it |

The macros come from the generated `tsk/tsk_config.h` via `tsk/base/tsk_base_i.h`; the project files under `win32/` do not define them. See `build-and-test.md` for configure options.

## Conventions shared by both layers

- **Return values.** Open and get functions return NULL on error. `tsk_vs_part_walk` and `poolstat` return 1 on error and 0 on success. Read functions return a byte count or -1. The reason is in the per-thread TSK error state (`tsk_error_get_errno`, `tsk_error_get_errstr`, `tsk_error_print`; see `base-and-img.md`). VS codes are `TSK_ERR_VS_*` and pool codes `TSK_ERR_POOL_*` in `tsk/base/tsk_base.h`.
- **Exceptions.** The pool classes signal errors with C++ exceptions. The C entry points in `pool_open.cpp` and `apfs_open` catch `std::runtime_error` where they construct a pool; `tsk_pool_open` and `tsk_pool_open_img` also catch every other `std::exception` from anything they do (function try blocks, #71: `std::bad_alloc`, and the `std::length_error` of a negative number of images), and return NULL with `TSK_ERR_POOL_ARG`. `poolstat`/`getImageInfo` catch `std::exception`. `TSKPool`'s constructor is not `noexcept` (it was upstream's, although constructing its `TSKGuid` allocates, so a failed allocation there ended the program). The LVM pool's constructors turn their own `std::bad_alloc` into `std::runtime_error`; its pool image's read and `getImageInfo` do not allocate with `new`. When adding code that is reachable from a C entry point, throw `std::runtime_error` (or a subclass) or catch at the boundary.
- **Ownership.** A `TSK_VS_INFO` and a `TSK_POOL_INFO` borrow their `TSK_IMG_INFO`; neither closes it. Partition entries and their `desc` strings belong to the volume system; pool volume entries and their strings belong to the pool. The image returned by `get_img_info` belongs to the caller and is closed with `tsk_img_close`. A `TSK_FS_INFO` never closes the image it was opened on.
- **Close order.** Close in reverse order of opening: file system, then pool image, then pool, then volume system, then image. The pool image and an APFS file system keep pointers into the pool, the pool reads through the image, and the pool image shares the underlying image's `images` name array.
- **Stale pointers.** `tsk_vs_close` frees every `TSK_VS_PART_INFO`, so pointers obtained from `tsk_vs_part_get` or a walk callback must not be used afterwards. A `TSK_POOL_INFO` is embedded in the C++ pool object, so `tsk_pool_close` frees it too. Closing either handle twice is a use-after-free: `tsk_vs_close` checks only for NULL, and the tag check in `tsk_pool_close` reads freed memory.
- **Threads.** A volume system is not modified after `tsk_vs_open` and its reads go through `tsk_img_read`, which takes the image cache lock, so concurrent reads on one handle follow the image layer's rules. `APFSPool` keeps an unsynchronised block cache (`_block_cache` in `tsk_apfs.hpp`, documented there as not thread safe), and an APFS pool image calls the underlying image's `read` function directly rather than `tsk_img_read`. An LVM pool image reads through `tsk_img_read` and keeps no state of its own besides the image cache. Do not use one pool, or file systems opened on it, from several threads without external locking.

## Modifying the library

- **New volume system format.** Add the opener prototype to `tsk_vs_i.h`, the enum value to `TSK_VS_TYPE_ENUM`, a row to `vs_open_table` in `mm_types.c`, a `case` in the non-detect switch of `tsk_vs_open`, a probe with explicit conflict handling in its detect branch, and the source file to `libtskvs_la_SOURCES` in `tsk/vs/Makefile.am` and to `win32/libtsk/libtsk.vcxproj`. An opener must allocate the struct with `tsk_malloc` (which zeroes), set `tag`, `vstype`, `img_info`, `offset`, `block_size` and `close`, add entries with `tsk_vs_part_add` (the `desc` string must be heap-allocated because `tsk_vs_part_free` frees it), and finish with `tsk_vs_part_unused`.
- **New pool type.** Derive from `TSKPool`, wrap it in a `TSKPoolCompat<T>` subclass that fills `vol_list` and implements `poolstat` and `getImageInfo`, then add it to `tsk_pool_open_img`, `pool_type_table` in `pool_types.cpp`, and `TSK_POOL_TYPE_ENUM`, and the sources to `libtskpool_la_SOURCES` in `tsk/pool/Makefile.am` and to `win32/libtsk/libtsk.vcxproj`. Fill `vol_list` in the compat constructor (as `APFSPoolCompat::init_volumes` and `LVM2PoolCompat::init_volumes` do) and set `num_vols` to match, or callers cannot enumerate volumes. Allocate `vol_list` with `new[]` and each `desc` with `new char[]`: `~TSKPoolCompat` frees them. `TskAuto::findFilesInPool` (`tsk/auto/auto.cpp`) branches on `pool->ctype` and needs a matching case.
- The top-level `Makefile.am` installs `tsk/pool/lvm_pool_compat.hpp` (and the other upstream pool `.hpp` files), but `lvm_pool_compat.hpp` includes `tsk/base/tsk_base_i.h` and `tsk_lvm.hpp`, neither of which is installed. The native LVM pool's headers (`lvm2_metadata.hpp`, `lvm2_pool_compat.hpp`) are internal and not installed. Treat the pool C++ headers as internal; external code should use the C API.
- `pool_open.cpp` and the flags enum in `tsk_pool.h` keep upstream's two-space style: the fork's edits there sit between `// clang-format off` and `// clang-format on`.

## Unit tests (`unit_tests/pool/`)

The pool layer's CppUnit tests are one program, `test_pool`, run by `make check` (when `unit_tests/` is built, see `build-and-test.md`, "Tests") and directly as `unit_tests/pool/test_pool` from any directory, with the same suite filter as `test_fs` (`test_pool LvmOpenTest`). They use the public API only (`<tsk/libtsk.h>`), as a convention.

| File | Contents |
| --- | --- |
| `test_pool.cpp` | `main`: every fixture in the CppUnit registry, or the suites whose names contain the argument |
| `lvm_fixture.h`, `lvm_fixture.cpp` | `pooltest::read_fixture_record`: the record of an LVM Fixture image (`<fixture>.volumes`: the volume group, each physical volume with its image and pool offset, each logical volume in metadata order with its size, type, hidden and openable flags, content hash and Manifest, each image), and `lvm_fixture_names` |
| `lvm_fixture_test.cpp` | The record reader on hand-made records (every field; malformed ones rejected), and every committed record with its unpacked images and Manifests |
| `lvm_open_test.cpp` | The native LVM pool (#66). Each physical volume with a metadata area, of each Fixture image, opened at its pool offset with `tsk_pool_open_img_sing` (and the fixture `partition` with `tsk_pool_open_sing`), autodetected and as `TSK_POOL_TYPE_LVM`: the pool's fields and the volume list against the record (order, names, sizes, both flags), `get_img_info` giving an image for exactly the volumes that are not flagged. Volumes flagged for their segments (types, gaps, extents past the physical volume, no stripes, stripes with no stripe size, extents that don't divide into the stripes, areas that don't divide into stripe units, a stripe size whose bytes overflow, a stripe past the physical volume or on one the metadata doesn't have) or for sizes whose bytes would have no image offset; two stripes on the member and a single stripe with a `stripe_size` are not flagged. `poolstat`'s layout. Metadata that wraps (`wrapped`), a stale copy (`stale`). On changed copies of `wrapped.img`, written to the test data directory for the test: a bad text checksum, bad label and header checksums, the label in each of the first four sectors, an LVM1 label. No pool: zeros, a tiny image, a physical volume without a metadata area alone. An APFS container still detected as APFS. The members of a volume group together (#69): each two-member fixture in both orders, every openable volume read to its hash (`spanning`'s volume on both members, `nomda`'s on the member without a metadata area, `striped`'s three striped volumes from #70); on changed copies of `spanning`, one member with newer metadata (`seqno` 2, a volume renamed), on either member, first or last, and newer metadata that no longer lists the other member; no pool: the same member twice, members of two volume groups (also a member without metadata next to another group's), a member that is no physical volume; `tsk_pool_open` on the partitions of `LvmDisk` (`changed_image.h`: a DOS-partitioned disk put together from the images of `spanning` and `nomda`, four partitions out of order) |
| `lvm_read_test.cpp` | Reading LVM volumes (#67). Every openable volume of every Fixture image that one physical volume holds, from that physical volume: a pool image of type `TSK_IMG_TYPE_POOL`, `img_offset` plus the volume's size long, whose content hashes to the record's, read in pieces past `tsk_img_read`'s cache and through it. On `segments`, reads at and across segment and extent boundaries; on `striped`, from a pool of both members (#70), reads that start, end or lie inside a stripe unit, cross one or several units and an extent boundary, of `stripe4k` and `stripe64k`, and reads across the linear and striped segments of `mixed`, each compared with the volume read whole (which hashes to the record); on `partition` (`img_offset` 2 MiB), the last byte, short reads at the end, and failed reads past the end and below `img_offset`; on a copy of `wrapped` moved by 1000 bytes, a pool at an offset that is not a multiple of 512. The file system of every visible readable volume that has a Manifest (XFS, ext4), walked by the validation setup's harness (pool and file system autodetected, the file system at `img_offset`) and compared with its Manifest under the Strict rules |
| `auto_pool_test.cpp` | `TskAuto` on pools (#68), with a subclass that records the volumes passed to `filterPoolVol`, the file systems passed to `filterFs` and the paths passed to `processFile`: `findFilesInImg` walks every visible volume of a physical volume on a whole disk (`single`: XFS and ext4) and in a GPT partition (`partition`), each volume's paths equal to its Manifest's; hidden volumes are neither filtered nor walked (`hidden`); a visible volume that cannot be opened is one registered error (`TSK_ERR_POOL_GENPOOL`, `Block: <n>`) and the walk goes on (`hidden`, `nomda-pv0`, `spanning-pv1`, where the volumes it cannot open come first); a volume without a file system (a changed copy of `stale`) is one error (`TSK_ERR_FS_UNKTYPE`); `filterPoolVol` SKIP (also of a volume that cannot be opened: no error) and STOP; `processFile` STOP with and without `setStopProcessing`; `setStopProcessing` from `handleError` after either kind of error; the APFS container walked as before; a pool the subclass skips or stops at (LVM, APFS) is closed. Volume groups (#69), on `LvmDisk`: each group is one pool with both members, every volume walked once, also when the subclass skips the group's first partition, and again by a second walk; the partition of the member without metadata is no error; a subclass that skips every pool is offered a group from each member that has metadata; `findFilesInPool` called directly opens one member. A damaged physical volume (#71), on `LvmDisk` with one partition changed: the only copy of a group's metadata damaged (its two partitions are one `TSK_ERR_FS_UNKTYPE` error each, the other group is walked whole), a label damaged (one such error, an error for each volume that needs that member, the rest walked), a damaged copy next to a good one (no error, nothing lost). Striped volumes (#70): the harness's TskAuto walk of `StripedDisk` (`changed_image.h`) matches each striped volume's Manifest, and its `--list-pool-volumes` (the VM's pool volume flags check) lists `StripedDisk`'s volumes as openable with both partitions as members and as not openable with one, and `hidden`'s thin pool and thin volume as not openable. The validation setup's harness in its TskAuto mode (`tsk-harness --auto`) over every Fixture image, each walked volume compared with its Manifest under the Strict rules, and its `!error auto-volume` for a volume TskAuto cannot open. A subclass with no pool filter of its own (`DefaultWalker`): TskAuto's `filterPool` and `filterPoolVol` answer CONT, and `findFilesInImg` walks the volumes of `single` and `partition` (paths equal to the Manifests') and the APFS container's volume. Run under valgrind to see the closes (`auto-hashdb-cpp.md`, trap 4) |
| `pool_test_data.h` | `pooltest::data_path`: where the test data is |
| `fs_location_test.cpp` | `TskFsLocation` and `TskFsHandle` (#88; `auto-hashdb-cpp.md`, "Reopening a file system TskAuto found"). A `TskAuto` subclass takes each file system's location in `filterFs` (or from the first file `processFile` gets), and after the walk each is opened again with `TskFsHandle` on the same image and walked through `TskFsInfo` and the other C++ wrappers (`tskval::write_fs_manifest`), compared with its Manifest under the Strict rules: `single` (both volumes, members `{0}`, names and identifiers from the metadata text), `partition` (members `{2 MiB}`), `LvmDisk` (five volumes of two groups, members in the order `TskAuto` put them together: `{1 MiB, 27 MiB}` and `{44 MiB, 18 MiB}`), `StripedDisk` (three volumes), a plain ext4 partition on a DOS disk made from `single`'s ext4 volume (not a pool volume, offset 1 MiB), and that file system as a whole disk (offset 0). The offset form against `TskFsInfo::open` (same file system; same error at offset 0; `TSK_ERR_FS_ARG` for no image). A volume number that names another volume on a changed copy of `single` (renamed, another identifier, removed): `TSK_ERR_POOL_GENPOOL`, `Block: <n>`. A file system that no longer opens as the recorded type: the file system open's error, nothing left open. `fromFs` on NULL (`TSK_ERR_FS_ARG`) and on the APFS container's volume (`TSK_ERR_POOL_UNSUPTYPE`). Moves, reopens and a failed open of one holder; `TskFsFile::open` on `fs()`. The harness's `--auto --reopen` mode (the VM's reopen checks) on `single` and `StripedDisk`, and its `!error auto-volume` for `hidden`'s thin pool. Run under valgrind to see the closes |
| `lvm_hardening_test.cpp` | The LVM pool on damaged and hostile input (#71), on changed copies of `wrapped` (mostly `small_pv`: its label and metadata area header with a hand-made text and no extents): a label whose header, lists or metadata area are outside its sector or the image; a metadata area header whose place, size or text location are outside the area, and a text over the size limit; the image cut in the label, the header, the text (no pool) and in the extents (opens; reads give what is there); the text cut at every length; 20000 volumes, 50000 segments, 50000 stripes, counts and sizes that do not fit; over 2^20 assignments, values or sections (no pool, and at most 512 MiB held, measured with `alloc_hook`); areas that overlap, segments that leave gaps or map twice, a `stripe_size` of 0, a segment of no extents; volume and physical volume names and identifiers used twice; a volume whose own section is damaged, between two that are read; a member count of 0 or less; 1500 texts and 1500 labels and headers changed at random from a fixed sequence, every pool that opens used through the API (`use_pool`: the list, `get_img_info`, reads, `poolstat`); and each allocation of an open failed in turn through all four open functions, for LVM and detection: a pool or NULL with a TSK error, never an exception |
| `lvm_patch.h` | The fixtures' layout (`LABEL`, `MDA`, `MDA_SIZE`), lvm2's checksum (`lvm_crc`, `fix_label_crc`, `fix_header_crc`), the committed text read and replaced (`metadata_text`, `set_metadata_text`), `small_pv`, and the handles `ImgPtr`, `PoolPtr` |
| `alloc_hook.h`, `alloc_hook.cpp` | `test_pool`'s own `operator new`: makes the n-th allocation fail (`alloc_fail_at`) and measures the most bytes held (`alloc_peak_start`). Unused under valgrind, which has its own (`alloc_hook_active` is then false and the tests that need it do nothing) |
| `changed_image.h` | `pooltest::read_file` and `pooltest::ChangedImage`: a changed copy of a Fixture image in the test data directory for the length of a test. `pooltest::dos_disk`: a disk with a DOS partition table whose partitions are Fixture images (`dos_disk_of`: any contents); `LvmDisk` takes a function that changes each partition's content first. `pooltest::StripedDisk`: the two physical volumes of `striped` in two partitions, `striped-pv1` at 1 MiB and `striped-pv0` at 23 MiB. `pooltest::LvmDisk`: a disk with a DOS partition table whose four partitions are the physical volumes of the fixtures `spanning` and `nomda`, out of order (`spanning-pv1` at 1 MiB, `nomda-pv1`, which has no metadata area, at 18 MiB, `spanning-pv0` at 27 MiB, `nomda-pv0` at 44 MiB) |
| `vm_harness.cpp`, `vm_manifest.cpp`, `vm_compare.cpp`, `vm_sha256.cpp` | Compile the validation setup's harness, Manifest reader, comparison step and SHA-256 (`test/vm/harness/`, `test/vm/manifest/`) into `test_pool`, as in `unit_tests/fs/` |

**valgrind.** `make -C unit_tests/pool check-valgrind` runs `test_pool` under valgrind and fails on any error or leak except the upstream image-layer leaks listed in `unit_tests/pool/valgrind.supp` (`aff_open`, `vmdk_open` and `vhdi_open` leak on a file that is not their format; `base-and-img.md`, "Known defects and traps"). It takes several minutes and is not part of `make check`.

**Test data.** Before the tests run, `make check` unpacks into the build directory, which `test_pool` finds through `POOL_TEST_DATA_DIR`: `lvm/` holds the LVM Fixture images, their records and their ext4 volumes' Manifests from `test/vm/fixtures/lvm/` (see `test/vm/README.md`, "LVM fixture images"); `xfs/v5.manifest` is the Manifest of the XFS volume of the fixture `single`, which its record names as `../xfs/v5.manifest`; `apfs/container.img` is a 1 MiB APFS container with one empty volume (`test/vm/fixtures/apfs/`, see its `README.md`). A record names files by their uncompressed names. The images are sparse.

| Fixture | Physical volumes | Logical volumes (metadata order) |
| --- | --- | --- |
| `single` | one, whole disk | `xfs` (one segment: the XFS Fixture image `v5`), `ext4` |
| `segments` | one, whole disk | `scattered`: four linear segments, out of order on disk, with gaps |
| `spanning` | two | `onpv0`, `span` (one segment on each), `onpv1` |
| `striped` | two | `stripe64k` (2 stripes of 64 KiB), `stripe4k` (2 stripes of 4 KiB), `mixed` (linear 4 MiB on pv0, 2 stripes of 128 KiB over 8 MiB with the first on pv1, linear 4 MiB on pv1) |
| `hidden` | one, whole disk | `data`, `pool` (thin pool), `thin` (thin volume), and hidden `lvol0_pmspare`, `pool_tmeta`, `pool_tdata` |
| `partition` | one, in a GPT partition at 2 MiB | `inpart` |
| `nomda` | two, the second without a metadata area | `onpv0`, `onpv1` |
| `wrapped` | one, whole disk; its metadata text wraps around the end of the metadata area | `data` |
| `stale` | one, whole disk; an older copy of the metadata (seqno 1, one volume) lies before the current one (seqno 2) | `first`, `second` |

## Where upstream documentation is wrong or missing

- `tsk/docs/vs.dox` (section `vs_open`) says the C++ wrapper for volume systems is `TskImgInfo::open()`/`close()`. The class is `TskVsInfo`.
- `tsk/docs/vs.dox` (section `vs_open2`) says the partition starting offset is relative to the start of the disk image. It is in sectors relative to `vs->offset`.
- `tsk/docs/pool.dox` is a stub that says "This section is not complete". It does not describe `get_img_info` or the file system hand-off.
- `tsk_pool.h` documents the volume tag as `TSK_POOL_VOLUME_INFO_TAG`; the macro that exists is `TSK_POOL_VOL_INFO_TAG`.
## Known defects and traps

Each item was confirmed in the source. Line numbers are for 4.15.0 and will drift; search for the symbol.

1. **`tsk_fs_open_pool` and `tsk_fs_open_pool_decrypt` do not exist.** They are declared in `tsk/fs/tsk_fs.h` (about line 1065) but defined nowhere in the C/C++ tree, so calling them fails at link time. Use `get_img_info` plus `tsk_fs_open_img_decrypt`.
2. **Tools test the wrong code after a pool open.** `tools/fstools/fsstat.cpp`, `fls.cpp`, `blkls.cpp`, `tools/pooltools/pstat.cpp`, `tools/autotools/tsk_recover.cpp` and others compare against `TSK_ERR_FS_UNSUPTYPE` after `tsk_pool_open_img_sing`, which never matches. Do not copy that check.
3. **Failed VS autodetection usually leaves the error code at 0.** In the "nothing found" branch of `tsk_vs_open` (`mm_open.c`), `TSK_ERR_VS_UNKTYPE` is set only when `detectDiskEncryption` returns NULL, which happens only when its allocation fails. In the normal case it returns a result of type `ENCRYPTION_DETECTED_NONE`, and `tsk_vs_open` returns NULL with no error set. Test the return value, not the error code.
4. **Leaked DOS handle in autodetection.** In `tsk_vs_open`, when both DOS and BSD open, `prev_vs` is overwritten with the BSD handle and the DOS `TSK_VS_INFO` is never closed (the code that closed it is commented out).
5. **Only linear and striped LVM volumes are readable, and only from the members given.** The native LVM pool lists all volumes of the volume group and reads those whose segments are all linear or striped and on physical volumes that are members of the pool; a volume with a segment (or one stripe of one) on a physical volume that was not given is flagged `NOT_OPENABLE`, so a striped volume always needs every physical volume it is striped over. Thin volumes: #64; mirror, raid, cache, snapshot and VDO volumes are flagged. The fstools take one image and one offset, so they open a volume group from one physical volume and read only the volumes entirely on it. `TskAuto` puts a volume group together from the partitions of one volume system only (`auto-hashdb-cpp.md`); a group spread over several disk images needs `tsk_pool_open_img`. A pool image is the volume shifted by `img_offset` (see "From pool volume to image to file system"): bytes below `img_offset` are not the image's, and code that reads a pool image from 0 gets an error.
6. **What damaged LVM metadata costs.** Since #71 hostile or damaged LVM input is either no pool or a pool with the doubtful volumes flagged (see "LVM pools", "Limits" and "Volume list"; `lvm_hardening_test.cpp`). Two things remain. An image that ends before the extents a volume names (a truncated image) still opens, and its volumes are not flagged: reads give the bytes that are there and fail past them, like reads of any truncated image. And an open can be slow on purpose: every metadata area of every member is read and checksummed (bit by bit, up to 64 MiB each, about a second) before its text is parsed, and `TskAuto` opens pools pairwise to group the partitions of a volume system (`auto-hashdb-cpp.md`), so a disk with many partitions that each hold a physical volume of another volume group with the largest metadata takes a number of opens that grows with the square of the partitions. It ends, and memory stays bounded (the text, plus at most 2^20 parsed elements), but it is not fast.
7. **`tsk_vs_part_read` has no bounds check against the partition.** It reads at `a_off` from the partition start and is limited only by the image size, so it reads past the end of the partition. Clamp to `part->len * vs->block_size` in the caller. The block variants are also unchecked.
8. **The trailing unallocated entry ignores `vs->offset`.** `tsk_vs_part_unused` (`mm_part.c`) compares partition ends, which are relative to `vs->offset`, with `img_info->size / block_size`, so for a volume system opened at a non-zero offset the last `Unallocated` entry extends past the end of the image by `vs->offset`.
9. **`TskAuto` drops `vs->offset`.** The partition callback in `tsk/auto/auto.cpp` (the one that calls `hasPool`, `findFilesInPool` and `findFilesInFsRet`) passes `start * vs->block_size` without adding `vs->offset`, unlike `tsk_pool_open_sing` and `tsk_fs_open_vol`, for both pools and file systems. `mmls -r` (`tools/vstools/mmls.cpp`) records recursion offsets the same way. Both are only correct for a volume system at offset 0.
10. **`slot_num` and `table_num` are `int8_t`.** `gpt_load_table` passes the entry index (up to 8191) as `slot`, so GPT entries from index 128 on get wrapped, negative slot numbers, and index 255 becomes -1, the value used for synthesized and metadata entries. `dos_load_ext_table` allows table depth 128, which wraps to -128 in `table_num`. Do not use `slot_num < 0` alone to recognise synthesized entries; use `flags` and `desc`.
11. **Unvalidated arguments.** `tsk_pool_open_img`, `tsk_pool_read` and `tsk_pool_unallocated_runs` check nothing. `tsk_vs_type_toid*` and `tsk_pool_type_toid*` dereference a NULL string.
12. **Misnamed pool type helper.** `pool_types.cpp` defines `TSK_POOL_TYPE_ENUM tsk_fs_type_supported()` with C++ linkage and no declaration in any header. There is no usable `tsk_pool_type_supported`. `tsk_pool_type_print` prints the heading "Supported file system types:".
13. **A missing check in the tools.** `fsstat.cpp` and its siblings in `tools/fstools/` assign the result of `get_img_info` to `img` and evaluate `img->sector_size` for the offset argument of `tsk_fs_open_img_decrypt` with no NULL check, so a failed `get_img_info` crashes the tool with a segmentation fault. On an LVM pool that is a `-B` naming a volume flagged `NOT_OPENABLE` or one that does not exist. New code should check the pool image itself, as the example above does.
14. **`TskAutoDb` records LVM file systems in volume coordinates (#77).** Since #68 `TskAuto` walks LVM volumes, so `tsk_loaddb` records their pools, volumes, file systems and files. Each file's `tsk_file_layout` ranges are offsets in the pool image (the volume shifted by `img_offset`), not in the disk image, every file system of one pool is recorded at the pool's `img_offset`, and `TskAutoDb::addFsInfoUnalloc` registers one error per LVM file system (it reopens it on the disk image at that offset). It does not crash and valgrind reports no errors. Do not follow an LVM file's layout into the image.
