/*
 * The records of the LVM Fixture images (test/vm/fixtures/lvm/<name>.volumes,
 * written by lvm-fixtures.py; format in test/vm/README.md, "LVM fixture
 * images"): the volume group, its physical volumes, which image each is in
 * and where, its logical volumes in metadata order, and the images.
 */
#ifndef TSK_UNIT_TESTS_POOL_LVM_FIXTURE_H
#define TSK_UNIT_TESTS_POOL_LVM_FIXTURE_H

#include <cstdint>
#include <istream>
#include <string>
#include <vector>

namespace pooltest {

struct FixturePv {
    std::string name;    // pv0, pv1, ... as the metadata names them
    std::string image;   // the Fixture image holding it
    uint64_t offset = 0; // byte offset of the PV in the image: the pool offset
    uint64_t size = 0;   // bytes
    std::string uuid;    // as the metadata writes it, with dashes
    uint64_t pe_count = 0;
    bool has_mda = false; // has a metadata area
};

struct FixtureLv {
    unsigned index = 0; // 0-based position in the metadata
    std::string name;
    uint64_t size = 0; // bytes
    std::string type;  // linear, striped, thin-pool, thin
    bool visible = false;
    bool openable = false; // every segment linear or striped
    std::string sha256;    // of the volume's content; empty if not openable
    std::string manifest;  // its file system's Manifest, relative to the
                           // record; empty if none
    std::string segments;  // the generator's summary; empty if none
};

struct FixtureImage {
    std::string name;
    uint64_t size = 0;
    std::string sha256;
};

struct FixtureRecord {
    std::string vg;
    std::string vg_uuid;
    uint64_t extent_sectors = 0; // extent size in 512-byte sectors
    uint64_t extents = 0;        // extents of all physical volumes
    std::vector<FixturePv> pvs;
    std::vector<FixtureLv> lvs; // in metadata order (index)
    std::vector<FixtureImage> images;
};

// Reads a record. Returns false with a message in `error` if it is
// malformed: a wrong header, a line of an unknown kind or with a wrong
// number of fields, a malformed number or flag, logical volumes out of
// order, a physical volume in an image with no image line, or no volume
// group.
bool read_fixture_record(
    std::istream &in, FixtureRecord &rec, std::string &error);
bool read_fixture_record(
    const std::string &path, FixtureRecord &rec, std::string &error);

// True if the record's segments of the volume name a physical volume other
// than `pv` ("0+8:pv0@8,8+8:pv1@0": each area is <pv>@<extent>).
bool uses_another_pv(const FixtureLv &lv, const std::string &pv);

// The names of the committed LVM Fixture images.
const std::vector<std::string> &lvm_fixture_names();

} // namespace pooltest

#endif
