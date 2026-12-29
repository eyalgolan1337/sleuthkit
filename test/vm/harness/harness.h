/*
 * The harness: writes a Manifest of a file system in a disk image, read
 * through the public libtsk API only (it is built against the installed
 * headers). See test/vm/README.md ("The harness").
 *
 * C++14. Test-only; not installed with the library.
 */
#ifndef TSK_TEST_VM_HARNESS_H
#define TSK_TEST_VM_HARNESS_H

#include "manifest.h"

#include <tsk/libtsk.h>

#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace tskval {

struct HarnessOptions {
    std::vector<std::string> images; // one image, or the segments of one
    std::string output;              // Manifest file; empty: standard output
    // Where the file system, or the pool, starts: allocated partitions
    // (1-based, in volume-system order) or byte offsets, never both. None:
    // offset 0. Several are the members of one pool, in this order.
    std::vector<unsigned> partitions;
    std::vector<uint64_t> offsets;
    // The pool volume to read, numbered as the fstools' -B: pool volume
    // index + 1. 0: no pool, the file system is at the place above.
    uint64_t pool_volume = 0;
    // Walk the whole image with TskAuto instead (#68), as a TskAuto
    // subclass that lets every volume, pool and pool volume through, and
    // record the file system it finds in pool volume `pool_volume` (needed;
    // no partitions or offsets).
    bool auto_walk = false;
    // Write the volume list of the pool whose members are at the places
    // above instead of a Manifest (#70): see write_pool_volumes. Excludes
    // pool_volume and auto_walk.
    bool list_pool_volumes = false;
    // With auto_walk, write the record of the whole walk instead of a
    // Manifest (#78): see AUTO_WALK_HEADER. Excludes pool_volume,
    // partitions, offsets and list_pool_volumes.
    bool walk_record = false;
    // With auto_walk and pool_volume (#88), take the location of the file
    // system TskAuto finds in that pool volume (TskFsLocation::fromFs, in
    // filterFs, its files not walked) and write the Manifest of it opened
    // again after the walk (TskFsHandle, write_fs_manifest). Excludes
    // walk_record.
    bool reopen = false;
};

// The first line of a pool volume list (--list-pool-volumes).
extern const char POOL_VOLUMES_HEADER[];

// The first line of a TskAuto walk record (--auto --walk-record, #78). Then
// one line per event of the walk, in its order, tab-separated:
//   pool    <byte offset of the pool>          TskAuto opened a pool
//   volume  <-B number> <name> visible|hidden  it offered a pool volume
//   fs      <-B number>|- <type name>          it walked a file system, in
//                                              that pool volume or none
//   error   <-B number>|- <text>               it registered an error
// A field has no tab or line break and is "-" if it would be empty.
extern const char AUTO_WALK_HEADER[];

// Exit status of tsk-harness.
enum HarnessExit {
    HARNESS_OK = 0,         // complete Manifest written
    HARNESS_INCOMPLETE = 1, // Manifest written with !error, or entries left
                            // out or without content (see standard error)
    HARNESS_ERROR = 2       // bad usage, or the output could not be written
};

// Parses the command line (args excludes the program name). Returns false
// with a message in `error` on bad usage. Sets `help` for -h/--help.
bool parse_harness_args(const std::vector<std::string> &args,
    HarnessOptions &opts, bool &help, std::string &error);

// The Manifest entry for a file's metadata, without content: has_sha256 is
// false. crtime is recorded only when it is not zero, because libtsk
// reports a missing crtime as 0.
Entry entry_from_meta(const std::string &path, const TSK_FS_META &meta);

// Writes the volume list of an open pool: POOL_VOLUMES_HEADER, then one
// line per volume in the pool's order, tab-separated: its pool volume
// number (the fstools' -B), its name, "visible" or "hidden", "openable" or
// "not-openable" (TSK_POOL_VOLUME_FLAG_HIDDEN, _NOT_OPENABLE).
void write_pool_volumes(const TSK_POOL_INFO &pool, std::ostream &out);

// Writes the Manifest of an open file system as run_harness does (every
// allocated entry from the root, regular files hashed), read through the
// C++ wrapper classes only (#88): TskFsInfo::dirWalk with
// TSK_FS_DIR_WALK_FLAG_RECURSE, as TskAuto walks, then TskFsFile, TskFsName
// and TskFsMeta. An !error Manifest if the root cannot be read. Problems go
// to `err`. Returns a HarnessExit.
int write_fs_manifest(TskFsInfo &fs, std::ostream &out, std::ostream &err);

// Opens the image read-only, finds the file system (in the given partition,
// at the given offset, or at offset 0; or in the given volume of the pool
// whose members are there; or, for auto_walk, the one TskAuto finds in that
// pool volume), walks every allocated entry from the root and hashes every
// regular file. Writes the Manifest to `out`, or an !error Manifest if the
// image, volume system, partition, pool, pool volume or file system cannot
// be opened. With list_pool_volumes, writes the pool's volume list instead
// (write_pool_volumes), or the same !error Manifest if the pool cannot be
// opened. Problems go to `err`. Returns a HarnessExit.
int run_harness(
    const HarnessOptions &opts, std::ostream &out, std::ostream &err);

// The whole command: arguments, output file, run.
int harness_cli(
    const std::vector<std::string> &args, std::ostream &out, std::ostream &err);

} // namespace tskval

#endif
