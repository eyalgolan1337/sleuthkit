/*
 * The native LVM pool (#66) through the pool API (tsk/libtsk.h only): each
 * LVM Fixture image opens, autodetected and as TSK_POOL_TYPE_LVM, with the
 * volume list its record describes; poolstat keeps the upstream layout; what
 * is not an LVM2 physical volume, or has damaged metadata, does not open; an
 * APFS container is still detected as APFS.
 *
 * get_img_info gives a pool image for exactly the volumes that are not
 * flagged (what it reads: lvm_read_test.cpp) and NULL with a TSK error for
 * the others.
 *
 * The members of a volume group opened together (#69): in any order, with
 * different versions of the metadata, without a metadata area, in
 * partitions of one disk; and what is no pool (a member twice, members of
 * two volume groups, a member that is no physical volume).
 */
#include "changed_image.h"
#include "lvm_fixture.h"
#include "pool_test_data.h"
#include "sha256.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using pooltest::ChangedImage;
using pooltest::FixtureLv;
using pooltest::FixturePv;
using pooltest::FixtureRecord;
using pooltest::read_file;
using pooltest::uses_another_pv;

namespace {

struct ImgCloser {
    void operator()(TSK_IMG_INFO *p) const
    {
        tsk_img_close(p);
    }
};
using ImgPtr = std::unique_ptr<TSK_IMG_INFO, ImgCloser>;

struct PoolCloser {
    void operator()(const TSK_POOL_INFO *p) const
    {
        tsk_pool_close(p);
    }
};
using PoolPtr = std::unique_ptr<const TSK_POOL_INFO, PoolCloser>;

struct VsCloser {
    void operator()(TSK_VS_INFO *p) const
    {
        tsk_vs_close(p);
    }
};

const TSK_POOL_TYPE_ENUM BOTH_TYPES[] = {
    TSK_POOL_TYPE_DETECT, TSK_POOL_TYPE_LVM};

std::string
type_name(TSK_POOL_TYPE_ENUM type)
{
    return type == TSK_POOL_TYPE_DETECT ? " detect" : " lvm";
}

FixtureRecord
record(const std::string &name)
{
    FixtureRecord rec;
    std::string error;
    if (!pooltest::read_fixture_record(
            pooltest::data_path("lvm/" + name + ".volumes"), rec, error)) {
        CPPUNIT_FAIL(error);
    }
    return rec;
}

ImgPtr
open_path(const std::string &path)
{
    ImgPtr img(tsk_img_open_utf8_sing(path.c_str(), TSK_IMG_TYPE_RAW, 0));
    CPPUNIT_ASSERT_MESSAGE(path, img != nullptr);
    return img;
}

ImgPtr
open_image(const std::string &name)
{
    return open_path(pooltest::data_path("lvm/" + name));
}

uint32_t
last_errno()
{
    return static_cast<uint32_t>(tsk_error_get_errno());
}

// The error of an open that finds no pool of the type: what a failed APFS
// open gives. TSK_ERR_POOL_UNSUPTYPE from detection, TSK_ERR_POOL_UNKTYPE
// for a type asked for.
uint32_t
no_pool_errno(TSK_POOL_TYPE_ENUM type)
{
    return type == TSK_POOL_TYPE_DETECT ? TSK_ERR_POOL_UNSUPTYPE
                                        : TSK_ERR_POOL_UNKTYPE;
}

void
expect_no_pool(const std::string &what, TSK_IMG_INFO *img, TSK_OFF_T offset)
{
    for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
        tsk_error_reset();
        const PoolPtr pool(tsk_pool_open_img_sing(img, offset, type));
        CPPUNIT_ASSERT_MESSAGE(what + type_name(type), pool == nullptr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what + type_name(type), no_pool_errno(type), last_errno());
    }
}

// The pool of one physical volume of a fixture against its record: the
// pool's fields (the table in #6's brief) and the volume list, in metadata
// order. A volume the record calls not openable, or one with a segment on
// another physical volume, is flagged, and
// get_img_info fails for it; the others give a pool image.
void
check_pool(const std::string &what, const TSK_POOL_INFO *pool,
    const FixtureRecord &rec, const FixturePv &pv)
{
    CPPUNIT_ASSERT_MESSAGE(what, pool != nullptr);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, uint32_t(TSK_POOL_INFO_TAG), pool->tag);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, TSK_POOL_TYPE_LVM, pool->ctype);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, uint32_t(512), pool->block_size);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(
        what, rec.extents * rec.extent_sectors, pool->num_blocks);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, pv.offset, pool->img_offset);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(
        what, static_cast<int>(rec.lvs.size()), pool->num_vols);
    CPPUNIT_ASSERT_MESSAGE(what, tsk_pool_unallocated_runs(pool) == nullptr);

    const TSK_POOL_VOLUME_INFO *vol = pool->vol_list;
    const TSK_POOL_VOLUME_INFO *prev = nullptr;
    for (const FixtureLv &lv : rec.lvs) {
        const std::string w = what + " " + lv.name;
        CPPUNIT_ASSERT_MESSAGE(w, vol != nullptr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            w, uint32_t(TSK_POOL_VOL_INFO_TAG), vol->tag);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w, static_cast<int>(lv.index), vol->index);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w, uint64_t(lv.index) + 1, vol->block);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w, lv.size / 512, vol->num_blocks);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w, lv.name, std::string(vol->desc));
        CPPUNIT_ASSERT_MESSAGE(w, vol->password_hint == nullptr);
        CPPUNIT_ASSERT_MESSAGE(w, vol->prev == prev);
        const bool openable = lv.openable && !uses_another_pv(lv, pv.name);
        int flags = 0;
        if (!lv.visible) {
            flags |= TSK_POOL_VOLUME_FLAG_HIDDEN;
        }
        if (!openable) {
            flags |= TSK_POOL_VOLUME_FLAG_NOT_OPENABLE;
        }
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w, flags, static_cast<int>(vol->flags));

        tsk_error_reset();
        const ImgPtr vol_img(pool->get_img_info(pool, vol->block));
        if (openable) {
            CPPUNIT_ASSERT_MESSAGE(w, vol_img != nullptr);
        }
        else {
            CPPUNIT_ASSERT_MESSAGE(w, vol_img == nullptr);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                w, uint32_t(TSK_ERR_POOL_GENPOOL), last_errno());
        }
        prev = vol;
        vol = vol->next;
    }
    CPPUNIT_ASSERT_MESSAGE(what, vol == nullptr);

    // Volume numbers that don't exist: 0 ("no pool" for the tools), one
    // past the last, the largest.
    for (const TSK_DADDR_T block :
        {TSK_DADDR_T(0), TSK_DADDR_T(rec.lvs.size() + 1), ~TSK_DADDR_T(0)}) {
        tsk_error_reset();
        CPPUNIT_ASSERT_MESSAGE(
            what, pool->get_img_info(pool, block) == nullptr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what, uint32_t(TSK_ERR_POOL_ARG), last_errno());
    }
}

std::string
poolstat_text(const TSK_POOL_INFO *pool)
{
    FILE *f = tmpfile();
    CPPUNIT_ASSERT(f != nullptr);
    const uint8_t rc = pool->poolstat(pool, f);
    std::string text;
    CPPUNIT_ASSERT_EQUAL(0, fseek(f, 0, SEEK_SET));
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        text.append(buf, n);
    }
    fclose(f);
    CPPUNIT_ASSERT_EQUAL(0, static_cast<int>(rc));
    return text;
}

// An LVM identifier as the metadata writes it: 32 letters and digits in
// groups of 6-4-4-4-4-4-6.
bool
is_lvm_id(const std::string &id)
{
    if (id.size() != 38) {
        return false;
    }
    for (size_t i = 0; i < id.size(); ++i) {
        const bool dash =
            i == 6 || i == 11 || i == 16 || i == 21 || i == 26 || i == 31;
        if (dash ? id[i] != '-' : !isalnum(static_cast<unsigned char>(id[i]))) {
            return false;
        }
    }
    return true;
}

// lvm2's calc_crc: CRC-32 (reflected, polynomial 0xEDB88320) from
// 0xf597a6cf, with no final inversion.
uint32_t
lvm_crc(const std::string &data, size_t from, size_t len)
{
    uint32_t crc = 0xf597a6cf;
    for (size_t i = from; i < from + len; ++i) {
        crc ^= static_cast<unsigned char>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

uint64_t
le(const std::string &data, size_t at, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = bytes; i-- > 0;) {
        v = (v << 8) | static_cast<unsigned char>(data[at + i]);
    }
    return v;
}

void
put_le32(std::string &data, size_t at, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) {
        data[at + i] = static_cast<char>(v >> (8 * i));
    }
}

// The layout of the fixtures' physical volumes (lvm-fixtures.py): the label
// in sector 1, the metadata area header at 4 KiB, its one raw location at
// byte 40 of the header.
const size_t LABEL = 512;
const size_t MDA = 4096;
const size_t MDA_SIZE = 1024 * 1024 - 4096;

struct RawLocation {
    uint64_t offset; // of the text, in the metadata area
    uint64_t size;
};

RawLocation
raw_location(const std::string &image)
{
    return {le(image, MDA + 40, 8), le(image, MDA + 48, 8)};
}

// The fixture "wrapped" (one physical volume at offset 0, one volume) with
// `change` applied to its image: does it still open?
template <typename Change>
void
expect_no_pool_after(const std::string &what, Change change)
{
    std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
    change(image);
    const ChangedImage changed(what + ".img", image);
    const ImgPtr img = open_path(changed.path());
    expect_no_pool(what, img.get(), 0);
}

// The committed metadata text of a fixture's physical volume at offset 0,
// with its final NUL, put together if it wraps.
std::string
metadata_text(const std::string &image)
{
    const RawLocation loc = raw_location(image);
    const size_t first =
        static_cast<size_t>(std::min(loc.size, MDA_SIZE - loc.offset));
    return image.substr(MDA + static_cast<size_t>(loc.offset), first) +
        image.substr(MDA + 512, static_cast<size_t>(loc.size) - first);
}

// Makes `text` the committed metadata: one copy right after the metadata
// area's header, the header's raw location and checksums put right.
void
set_metadata_text(std::string &image, const std::string &text)
{
    image.replace(MDA + 512, MDA_SIZE - 512, std::string(MDA_SIZE - 512, '\0'));
    image.replace(MDA + 512, text.size(), text);
    for (unsigned i = 0; i < 8; ++i) {
        image[MDA + 40 + i] = static_cast<char>(uint64_t(512) >> (8 * i));
        image[MDA + 48 + i] =
            static_cast<char>(uint64_t(text.size()) >> (8 * i));
    }
    put_le32(image, MDA + 56, lvm_crc(text, 0, text.size()));
    put_le32(image, MDA, lvm_crc(image, MDA + 4, 508));
}

std::string
replaced(std::string text, const std::string &from, const std::string &to)
{
    const size_t at = text.find(from);
    CPPUNIT_ASSERT_MESSAGE(from, at != std::string::npos);
    return text.replace(at, from.size(), to);
}

// Opens the fixture "wrapped" with its metadata text replaced by `text`
// (checksums right). Returns whether it opened; if it did, `flags` gets the
// first volume's flags and `volumes` the number of volumes.
bool
opens_with_text(const std::string &what, const std::string &text,
    int *flags = nullptr, int *volumes = nullptr)
{
    std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
    set_metadata_text(image, text);
    const ChangedImage changed("text.img", image);
    const ImgPtr img = open_path(changed.path());
    tsk_error_reset();
    const PoolPtr pool(tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
    if (pool == nullptr) {
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what, uint32_t(TSK_ERR_POOL_UNKTYPE), last_errno());
        tsk_error_reset();
        const PoolPtr detected(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_DETECT));
        CPPUNIT_ASSERT_MESSAGE(what, detected == nullptr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what, uint32_t(TSK_ERR_POOL_UNSUPTYPE), last_errno());
        return false;
    }
    if (volumes != nullptr) {
        *volumes = pool->num_vols;
    }
    if (flags != nullptr && pool->vol_list != nullptr) {
        *flags = static_cast<int>(pool->vol_list->flags);
    }
    return true;
}

} // namespace

// The SHA-256 of `len` bytes at `off` of the image, read in 1 MiB pieces.
std::string
sha256_of(TSK_IMG_INFO *img, uint64_t off, uint64_t len)
{
    tskval::Sha256 h;
    std::vector<char> buf(1 << 20);
    uint64_t done = 0;
    while (done < len) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(buf.size(), len - done));
        const ssize_t n = tsk_img_read(
            img, static_cast<TSK_OFF_T>(off + done), buf.data(), want);
        CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(want), n);
        h.update(buf.data(), want);
        done += want;
    }
    return h.hex_digest();
}

// Physical volumes of Fixture images as the members of one pool, in the
// order given, each in its own image.
class Members {
  public:
    explicit Members(const std::vector<FixturePv> &pvs)
    {
        for (const FixturePv &pv : pvs) {
            images_.push_back(open_image(pv.image));
            imgs_.push_back(images_.back().get());
            offsets_.push_back(static_cast<TSK_OFF_T>(pv.offset));
        }
    }

    PoolPtr open(TSK_POOL_TYPE_ENUM type) const
    {
        tsk_error_reset();
        return PoolPtr(tsk_pool_open_img(static_cast<int>(imgs_.size()),
            imgs_.data(), offsets_.data(), type));
    }

    void expect_no_pool(const std::string &what) const
    {
        for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
            const PoolPtr pool = open(type);
            CPPUNIT_ASSERT_MESSAGE(what + type_name(type), pool == nullptr);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                what + type_name(type), no_pool_errno(type), last_errno());
        }
    }

  private:
    std::vector<ImgPtr> images_;
    std::vector<TSK_IMG_INFO *> imgs_;
    std::vector<TSK_OFF_T> offsets_;
};

// The pool of every member of a fixture's volume group against its record:
// every volume listed; the openable ones (linear and striped) not flagged, with
// a pool image, img_offset plus the volume's size long, whose content
// hashes to the record's; the others flagged, without one. Returns the
// number of volumes read.
unsigned
check_group(const std::string &what, const TSK_POOL_INFO *pool,
    const FixtureRecord &rec)
{
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, TSK_POOL_TYPE_LVM, pool->ctype);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, uint32_t(512), pool->block_size);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(
        what, rec.extents * rec.extent_sectors, pool->num_blocks);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(
        what, static_cast<int>(rec.lvs.size()), pool->num_vols);
    unsigned read = 0;
    const TSK_POOL_VOLUME_INFO *vol = pool->vol_list;
    for (const FixtureLv &lv : rec.lvs) {
        const std::string w = what + " " + lv.name;
        CPPUNIT_ASSERT_MESSAGE(w, vol != nullptr);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w, lv.name, std::string(vol->desc));
        const bool openable = lv.openable;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(w,
            openable ? 0 : static_cast<int>(TSK_POOL_VOLUME_FLAG_NOT_OPENABLE),
            static_cast<int>(vol->flags));
        tsk_error_reset();
        const ImgPtr vol_img(pool->get_img_info(pool, vol->block));
        if (openable) {
            CPPUNIT_ASSERT_MESSAGE(w, vol_img != nullptr);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(w,
                static_cast<TSK_OFF_T>(pool->img_offset + lv.size),
                vol_img->size);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(w, lv.sha256,
                sha256_of(vol_img.get(), pool->img_offset, lv.size));
            ++read;
        }
        else {
            CPPUNIT_ASSERT_MESSAGE(w, vol_img == nullptr);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                w, uint32_t(TSK_ERR_POOL_GENPOOL), last_errno());
        }
        vol = vol->next;
    }
    CPPUNIT_ASSERT_MESSAGE(what, vol == nullptr);
    return read;
}

class LvmOpenTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(LvmOpenTest);
    CPPUNIT_TEST(each_member_opens_with_the_volume_list);
    CPPUNIT_TEST(member_without_a_metadata_area_alone_is_no_pool);
    CPPUNIT_TEST(opens_from_a_partition);
    CPPUNIT_TEST(poolstat_keeps_the_upstream_layout);
    CPPUNIT_TEST(metadata_that_wraps_the_buffer);
    CPPUNIT_TEST(stale_copy_is_ignored);
    CPPUNIT_TEST(bad_metadata_checksum);
    CPPUNIT_TEST(bad_label_and_header_checksums);
    CPPUNIT_TEST(label_in_each_of_the_first_four_sectors);
    CPPUNIT_TEST(lvm1_label_is_no_pool);
    CPPUNIT_TEST(metadata_text_syntax);
    CPPUNIT_TEST(metadata_text_that_is_no_volume_group);
    CPPUNIT_TEST(segments_that_cannot_be_opened);
    CPPUNIT_TEST(stripe_size_that_is_not_a_power_of_two);
    CPPUNIT_TEST(member_unknown_to_the_metadata);
    CPPUNIT_TEST(pool_type_names);
    CPPUNIT_TEST(not_a_pool);
    CPPUNIT_TEST(apfs_is_still_detected);
    CPPUNIT_TEST(members_open_together_in_any_order);
    CPPUNIT_TEST(highest_sequence_number_wins);
    CPPUNIT_TEST(member_the_newest_metadata_no_longer_lists);
    CPPUNIT_TEST(duplicated_member_is_no_pool);
    CPPUNIT_TEST(members_of_different_volume_groups_are_no_pool);
    CPPUNIT_TEST(member_that_is_no_physical_volume);
    CPPUNIT_TEST(members_in_partitions_of_one_disk);
    CPPUNIT_TEST_SUITE_END();

  public:
    // Each physical volume that has a metadata area, at its pool offset (0
    // on a whole disk, 2 MiB in the fixture "partition"), autodetected and
    // as TSK_POOL_TYPE_LVM. A member of a volume group of two lists every
    // volume of the group; those with a segment on the other are flagged.
    void each_member_opens_with_the_volume_list()
    {
        unsigned flagged_for_the_other_pv = 0;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            const FixtureRecord rec = record(name);
            for (const FixturePv &pv : rec.pvs) {
                if (!pv.has_mda) {
                    continue;
                }
                const ImgPtr img = open_image(pv.image);
                for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
                    const std::string what =
                        name + "/" + pv.name + type_name(type);
                    tsk_error_reset();
                    const PoolPtr pool(tsk_pool_open_img_sing(
                        img.get(), static_cast<TSK_OFF_T>(pv.offset), type));
                    CPPUNIT_ASSERT_MESSAGE(what, pool != nullptr);
                    check_pool(what, pool.get(), rec, pv);
                }
                for (const FixtureLv &lv : rec.lvs) {
                    if (lv.openable && uses_another_pv(lv, pv.name)) {
                        ++flagged_for_the_other_pv;
                    }
                }
            }
        }
        // spanning: 2 from each side; striped: 3 from each side; nomda: 1.
        CPPUNIT_ASSERT_EQUAL(11u, flagged_for_the_other_pv);
    }

    // A physical volume without a metadata area has a label but no copy of
    // the volume group's metadata: alone, there is nothing to list.
    void member_without_a_metadata_area_alone_is_no_pool()
    {
        const FixtureRecord rec = record("nomda");
        CPPUNIT_ASSERT(!rec.pvs[1].has_mda);
        const ImgPtr img = open_image(rec.pvs[1].image);
        expect_no_pool("nomda/pv1", img.get(), 0);
    }

    // tsk_pool_open_sing on the GPT partition of the fixture "partition".
    void opens_from_a_partition()
    {
        const FixtureRecord rec = record("partition");
        const FixturePv &pv = rec.pvs[0];
        const ImgPtr img = open_image(pv.image);
        const std::unique_ptr<TSK_VS_INFO, VsCloser> vs(
            tsk_vs_open(img.get(), 0, TSK_VS_TYPE_DETECT));
        CPPUNIT_ASSERT(vs != nullptr);
        const TSK_VS_PART_INFO *part = nullptr;
        for (const TSK_VS_PART_INFO *p = vs->part_list; p != nullptr;
            p = p->next) {
            if ((p->flags & TSK_VS_PART_FLAG_ALLOC) != 0 &&
                p->start * vs->block_size == pv.offset) {
                part = p;
            }
        }
        CPPUNIT_ASSERT(part != nullptr);
        for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
            const PoolPtr pool(tsk_pool_open_sing(part, type));
            check_pool("partition" + type_name(type), pool.get(), rec, pv);
        }
        // The disk itself, at offset 0, is a GPT, not a physical volume.
        expect_no_pool("partition.img at 0", img.get(), 0);
    }

    // poolstat (pstat): the volume group's identifier, then each volume's
    // identifier and name, in index order, with no other line.
    void poolstat_keeps_the_upstream_layout()
    {
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            const FixtureRecord rec = record(name);
            const FixturePv &pv = rec.pvs[0];
            const ImgPtr img = open_image(pv.image);
            const PoolPtr pool(tsk_pool_open_img_sing(img.get(),
                static_cast<TSK_OFF_T>(pv.offset), TSK_POOL_TYPE_LVM));
            CPPUNIT_ASSERT_MESSAGE(name, pool != nullptr);
            std::istringstream text(poolstat_text(pool.get()));
            const auto line = [&text] {
                std::string l;
                CPPUNIT_ASSERT(std::getline(text, l));
                return l;
            };
            CPPUNIT_ASSERT_EQUAL(
                std::string("POOL CONTAINER INFORMATION"), line());
            CPPUNIT_ASSERT_EQUAL(
                std::string("--------------------------------------------"),
                line());
            CPPUNIT_ASSERT_EQUAL(std::string(), line());
            CPPUNIT_ASSERT_EQUAL("Volume group " + rec.vg_uuid, line());
            CPPUNIT_ASSERT_EQUAL(
                std::string("=============================================="),
                line());
            CPPUNIT_ASSERT_EQUAL(std::string("Type: LVM"), line());
            std::set<std::string> ids;
            for (const FixtureLv &lv : rec.lvs) {
                CPPUNIT_ASSERT_EQUAL(std::string("|"), line());
                const std::string volume = line();
                const std::string prefix = "+-> Volume ";
                CPPUNIT_ASSERT_EQUAL_MESSAGE(
                    volume, prefix, volume.substr(0, prefix.size()));
                const std::string id = volume.substr(prefix.size());
                CPPUNIT_ASSERT_MESSAGE(volume, is_lvm_id(id));
                ids.insert(id);
                CPPUNIT_ASSERT_EQUAL(std::string("|   ====================="
                                                 "======================"),
                    line());
                CPPUNIT_ASSERT_EQUAL("|   Name: " + lv.name, line());
            }
            std::string rest;
            CPPUNIT_ASSERT_MESSAGE(name, !std::getline(text, rest));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, rec.lvs.size(), ids.size());
        }
    }

    // The fixture "wrapped": the committed text starts in the last sector
    // of the metadata area and continues after the area's header.
    void metadata_that_wraps_the_buffer()
    {
        const FixtureRecord rec = record("wrapped");
        const RawLocation loc =
            raw_location(read_file(pooltest::data_path("lvm/wrapped.img")));
        CPPUNIT_ASSERT(loc.offset < MDA_SIZE);
        CPPUNIT_ASSERT_MESSAGE(
            "the fixture's text wraps", loc.offset + loc.size > MDA_SIZE);
        const ImgPtr img = open_image(rec.pvs[0].image);
        for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
            const PoolPtr pool(tsk_pool_open_img_sing(img.get(), 0, type));
            check_pool(
                "wrapped" + type_name(type), pool.get(), rec, rec.pvs[0]);
        }
    }

    // The fixture "stale": an older copy of the metadata (seqno 1, one
    // volume) lies right after the header, where a single copy would be;
    // the pool lists the current one's two volumes.
    void stale_copy_is_ignored()
    {
        const FixtureRecord rec = record("stale");
        const std::string image =
            read_file(pooltest::data_path("lvm/stale.img"));
        const RawLocation loc = raw_location(image);
        CPPUNIT_ASSERT(loc.offset > 512);
        const std::string old_copy = image.substr(MDA + 512, loc.offset - 512);
        CPPUNIT_ASSERT(old_copy.find("seqno = 1\n") != std::string::npos);
        CPPUNIT_ASSERT(old_copy.find("second {") == std::string::npos);
        const std::string current = image.substr(MDA + loc.offset, loc.size);
        CPPUNIT_ASSERT(current.find("seqno = 2\n") != std::string::npos);
        CPPUNIT_ASSERT_EQUAL(size_t(2), rec.lvs.size());

        const ImgPtr img = open_image(rec.pvs[0].image);
        for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
            const PoolPtr pool(tsk_pool_open_img_sing(img.get(), 0, type));
            check_pool("stale" + type_name(type), pool.get(), rec, rec.pvs[0]);
        }
    }

    // One changed byte of the metadata text, in the part before the wrap
    // and in the part after it: the text's checksum no longer matches.
    void bad_metadata_checksum()
    {
        expect_no_pool_after("text-before-wrap", [](std::string &image) {
            const RawLocation loc = raw_location(image);
            image[MDA + loc.offset + 20] ^= 0x01;
        });
        expect_no_pool_after("text-after-wrap",
            [](std::string &image) { image[MDA + 512 + 20] ^= 0x01; });
        // The checksum itself.
        expect_no_pool_after("text-checksum", [](std::string &image) {
            image[MDA + 56] ^= 0x01;
            put_le32(image, MDA, lvm_crc(image, MDA + 4, 508));
        });
    }

    // lvm2 skips a label, and a metadata area header, whose own checksum
    // is wrong.
    void bad_label_and_header_checksums()
    {
        expect_no_pool_after("label-crc", [](std::string &image) {
            image[LABEL + 70] ^= 0x01; // in the device size
        });
        expect_no_pool_after("header-crc", [](std::string &image) {
            image[MDA + 300] ^= 0x01; // unused bytes of the header
        });
        // The control: the same changes with the checksums put right open.
        std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
        image[LABEL + 70] ^= 0x01;
        put_le32(image, LABEL + 16, lvm_crc(image, LABEL + 20, 492));
        image[MDA + 300] ^= 0x01;
        put_le32(image, MDA, lvm_crc(image, MDA + 4, 508));
        const ChangedImage changed("checksums-put-right.img", image);
        const ImgPtr img = open_path(changed.path());
        const FixtureRecord rec = record("wrapped");
        const PoolPtr pool(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
        check_pool("checksums put right", pool.get(), rec, rec.pvs[0]);
    }

    // The label may be in any of the first four sectors (pvcreate
    // --labelsector 0 to 3), and names its own sector; from the fifth on
    // it is not looked for.
    void label_in_each_of_the_first_four_sectors()
    {
        const std::string original =
            read_file(pooltest::data_path("lvm/wrapped.img"));
        const FixtureRecord rec = record("wrapped");
        for (uint32_t sector = 0; sector <= 4; ++sector) {
            std::string image = original;
            std::string label = image.substr(LABEL, 512);
            label[8] = static_cast<char>(sector); // sector_xl
            put_le32(label, 16, lvm_crc(label, 20, 492));
            image.replace(LABEL, 512, std::string(512, '\0'));
            image.replace(size_t(sector) * 512, 512, label);
            const ChangedImage changed("label-sector.img", image);
            const ImgPtr img = open_path(changed.path());
            const std::string what =
                "label in sector " + std::to_string(sector);
            if (sector == 4) {
                expect_no_pool(what, img.get(), 0);
                continue;
            }
            const PoolPtr pool(
                tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_DETECT));
            check_pool(what, pool.get(), rec, rec.pvs[0]);
        }
        // A label that names another sector than the one it is in.
        expect_no_pool_after("label-wrong-sector", [](std::string &image) {
            image[LABEL + 8] = 2;
            put_le32(image, LABEL + 16, lvm_crc(image, LABEL + 20, 492));
        });
    }

    // A label of another type than "LVM2 001" (an LVM1 physical volume
    // that lvm2 labelled), its checksum right.
    void lvm1_label_is_no_pool()
    {
        expect_no_pool_after("lvm1", [](std::string &image) {
            CPPUNIT_ASSERT_EQUAL(
                std::string("LVM2 001"), image.substr(LABEL + 24, 8));
            image.replace(LABEL + 24, 8, "LVM1 001");
            put_le32(image, LABEL + 16, lvm_crc(image, LABEL + 20, 492));
        });
    }

    // The text metadata's syntax, on the fixture's own text rewritten:
    // what lvm2's config parser reads the same way still opens.
    void metadata_text_syntax()
    {
        const std::string text =
            metadata_text(read_file(pooltest::data_path("lvm/wrapped.img")));
        int flags = -1;
        int volumes = -1;
        // The control: the text as it is, moved to right after the header.
        CPPUNIT_ASSERT(opens_with_text("as it is", text, &flags, &volumes));
        CPPUNIT_ASSERT_EQUAL(1, volumes);
        CPPUNIT_ASSERT_EQUAL(0, flags);

        // Comments, indentation, single quotes, an escaped quote in a
        // string, a float and a negative number where nothing reads them.
        std::string odd = replaced(text, "tsk_wrapped {",
            "# a comment { with \" syntax\n\ttsk_wrapped\t{\n"
            "note = \"a \\\" quote and a # in a string\"\n"
            "ratio = 1.5\ndelta = -3\nhuge = 99999999999999999999999\n");
        odd = replaced(odd, "format = \"lvm2\"", "format = 'lvm2' # why not");
        odd = replaced(odd, "status = [\"READ\", \"WRITE\", \"VISIBLE\"]",
            "status = [ \"READ\" ,\n\"WRITE\",\"VISIBLE\" ]");
        flags = volumes = -1;
        CPPUNIT_ASSERT(opens_with_text("odd but valid", odd, &flags, &volumes));
        CPPUNIT_ASSERT_EQUAL(1, volumes);
        CPPUNIT_ASSERT_EQUAL(0, flags);

        // A text with no final NUL, and one cut off by an early NUL.
        CPPUNIT_ASSERT(
            opens_with_text("no final NUL", text.substr(0, text.size() - 1)));
        CPPUNIT_ASSERT(!opens_with_text(
            "early NUL", replaced(text, "seqno", std::string("se\0no", 5))));

        // Broken syntax.
        CPPUNIT_ASSERT(!opens_with_text("empty", std::string(1, '\0')));
        CPPUNIT_ASSERT(!opens_with_text("unterminated string",
            replaced(text, "format = \"lvm2\"", "format = \"lvm2")));
        CPPUNIT_ASSERT(!opens_with_text(
            "unterminated array", replaced(text, "flags = []", "flags = [")));
        CPPUNIT_ASSERT(!opens_with_text("array without commas",
            replaced(text, "[\"RESIZEABLE\", ", "[\"RESIZEABLE\" ")));
        CPPUNIT_ASSERT(!opens_with_text(
            "missing value", replaced(text, "seqno = 1", "seqno =\n}")));
        CPPUNIT_ASSERT(!opens_with_text(
            "name without = or {", replaced(text, "seqno = 1", "seqno 1")));
        CPPUNIT_ASSERT(!opens_with_text("section not closed",
            text.substr(0, text.rfind("\n}\n# Generated"))));
        CPPUNIT_ASSERT(!opens_with_text(
            "a } too many", replaced(text, "# Generated", "}\n# Generated")));
        // Sections nested far deeper than metadata ever is.
        std::string deep;
        for (int i = 0; i < 100000; ++i) {
            deep += "a{";
        }
        CPPUNIT_ASSERT(!opens_with_text("deep nesting", deep));
        CPPUNIT_ASSERT(!opens_with_text("deep nesting in the volume group",
            replaced(text, "seqno = 1", "seqno = 1\n" + deep)));
    }

    // Text that parses but does not describe a volume group lvm2 could
    // have written.
    void metadata_text_that_is_no_volume_group()
    {
        const std::string text =
            metadata_text(read_file(pooltest::data_path("lvm/wrapped.img")));
        const struct {
            const char *what;
            const char *from;
            const char *to;
        } cases[] = {
            {"no section at all", "tsk_wrapped {", "tsk_wrapped = 1\nx = ["},
            {"no volume group id", "id = \"", "idx = \""},
            {"id is a number", "id = \"", "id = 7\nidx = \""},
            {"no seqno", "seqno = 1", "seqnox = 1"},
            {"seqno is a string", "seqno = 1", "seqno = \"1\""},
            {"extent size 0", "extent_size = 2048", "extent_size = 0"},
            {"negative extent size", "extent_size = 2048",
                "extent_size = -2048"},
            {"extent size too large for 64 bits", "extent_size = 2048",
                "extent_size = 18446744073709551616"},
            {"volume group size overflows", "extent_size = 2048",
                "extent_size = 9223372036854775808"},
            {"no pe_count", "pe_count = 8", "pe_countx = 8"},
            {"volume is not a section", "data {", "data = 1\ndatax {"},
            {"no segment_count", "segment_count = 1", "segment_countx = 1"},
            {"more segments than sections", "segment_count = 1",
                "segment_count = 2"},
            {"a huge segment count", "segment_count = 1",
                "segment_count = 18446744073709551615"},
            {"segment misnamed", "segment1 {", "segment2 {"},
            {"segment without type", "type = \"striped\"",
                "typex = \"striped\""},
            {"segment without extent_count", "extent_count = 8",
                "extent_countx = 8"},
            {"stripes missing", "stripes = [", "stripesx = ["},
            {"stripes not in pairs", "\"pv0\", 0", "\"pv0\", 0, \"pv0\""},
            {"stripe_count and stripes differ", "stripe_count = 1",
                "stripe_count = 2"},
            {"stripe extent is a string", "\"pv0\", 0", "\"pv0\", \"0\""},
            {"stripe volume is a number", "\"pv0\", 0", "0, 0"},
            {"volume size overflows", "extent_count = 8",
                "extent_count = 18446744073709551615"},
        };
        for (const auto &c : cases) {
            CPPUNIT_ASSERT_MESSAGE(
                c.what, !opens_with_text(c.what, replaced(text, c.from, c.to)));
        }
    }

    // A striped segment whose stripe size is not a power of two, both
    // stripes on the member: the fixture "wrapped" (pe_start 1 MiB, extents
    // of 1 MiB) with its volume made 6 extents of 2 stripes of 3 sectors
    // (1536 bytes), the areas at extents 0 and 3, and every 4-byte word of
    // those extents holding its own byte offset from pe_start. The volume
    // is the areas' units taken in turn, unit by unit.
    void stripe_size_that_is_not_a_power_of_two()
    {
        const uint32_t unit = 3 * 512;
        const uint32_t area1 = 3 << 20; // extent 3
        const uint32_t size = 6 << 20;
        std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
        set_metadata_text(image,
            replaced(metadata_text(image),
                "extent_count = 8\n\ntype = \"striped\"\nstripe_count = "
                "1\n\nstripes = [\n\"pv0\", 0",
                "extent_count = 6\n\ntype = \"striped\"\nstripe_count = "
                "2\nstripe_size = 3\n\nstripes = [\n\"pv0\", 0, \"pv0\", 3"));
        const size_t pe_start = 1 << 20;
        for (uint32_t off = 0; off < size; off += 4) {
            put_le32(image, pe_start + off, off);
        }
        const ChangedImage changed("odd-stripes.img", image);
        const ImgPtr img = open_path(changed.path());
        tsk_error_reset();
        const PoolPtr pool(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT(pool != nullptr);
        CPPUNIT_ASSERT_EQUAL(0, static_cast<int>(pool->vol_list->flags));
        const ImgPtr vol(pool->get_img_info(pool.get(), 1));
        CPPUNIT_ASSERT(vol != nullptr);
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(size), vol->size);

        std::string content(size, '\0');
        CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(size),
            tsk_img_read(vol.get(), 0, &content[0], size));
        // Where byte `at` of the volume is on the physical volume.
        const auto pv_offset = [&content](uint32_t at) {
            return static_cast<uint32_t>(le(content, at, 4));
        };
        CPPUNIT_ASSERT_EQUAL(uint32_t(0), pv_offset(0));
        CPPUNIT_ASSERT_EQUAL(uint32_t(1532), pv_offset(1532));
        CPPUNIT_ASSERT_EQUAL(area1, pv_offset(1536));          // unit 1
        CPPUNIT_ASSERT_EQUAL(uint32_t(1536), pv_offset(3072)); // unit 2
        CPPUNIT_ASSERT_EQUAL(area1 + 3072 + 100, pv_offset(5 * 1536 + 100));
        CPPUNIT_ASSERT_EQUAL(area1 + area1 - 4, pv_offset(size - 4));
        for (uint32_t u = 0; u < size / unit; ++u) {
            const uint32_t area = u % 2 == 0 ? 0 : area1;
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                std::to_string(u), area + u / 2 * unit, pv_offset(u * unit));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(std::to_string(u),
                area + u / 2 * unit + unit - 4, pv_offset(u * unit + unit - 4));
        }

        // Reads that start and end inside units, through tsk_img_read's
        // cache (whose 64 KiB blocks don't divide into units) and past it.
        const struct {
            uint32_t at;
            size_t len;
        } reads[] = {{1535, 2}, {1000, 3000}, {65536 - 7, 20}, {7777, 65000},
            {100, 300000}, {size - 1537, 1537}};
        for (const auto &r : reads) {
            const ImgPtr again(pool->get_img_info(pool.get(), 1));
            std::string got(r.len, '\0');
            const std::string what =
                "at " + std::to_string(r.at) + " len " + std::to_string(r.len);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(what, static_cast<ssize_t>(r.len),
                tsk_img_read(again.get(), r.at, &got[0], r.len));
            CPPUNIT_ASSERT_MESSAGE(what, got == content.substr(r.at, r.len));
        }
    }

    // Volumes that are listed but flagged: a segment type that is not
    // linear or striped, segments that can't be mapped, or sizes too large
    // for an image offset.
    void segments_that_cannot_be_opened()
    {
        const std::string text =
            metadata_text(read_file(pooltest::data_path("lvm/wrapped.img")));
        const struct {
            const char *what;
            const char *from;
            const char *to;
            bool openable;
        } cases[] = {
            {"linear by name", "type = \"striped\"", "type = \"linear\"", true},
            {"another type", "type = \"striped\"", "type = \"raid1\"", false},
            {"a type with a flag", "type = \"striped\"",
                "type = \"striped+NEW\"", false},
            {"no segments", "segment_count = 1", "segment_count = 0", false},
            {"does not start at extent 0", "start_extent = 0",
                "start_extent = 1", false},
            {"past the end of the physical volume", "\"pv0\", 0", "\"pv0\", 1",
                false},
            {"far past the end", "\"pv0\", 0", "\"pv0\", 18446744073709551615",
                false},
            {"on a physical volume the metadata doesn't have", "\"pv0\", 0",
                "\"pv7\", 0", false},
            {"two stripes on the member",
                "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 2\nstripe_size = 128\n\nstripes = [\n\"pv0\", "
                "0, "
                "\"pv0\", 4",
                true},
            {"one stripe with a stripe size that would not fit (ignored)",
                "stripe_count = 1\n", "stripe_count = 1\nstripe_size = 3\n",
                true},
            {"no stripes", "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 0\n\nstripes = [\n", false},
            {"the second stripe past the end of the physical volume",
                "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 2\nstripe_size = 128\n\nstripes = [\n\"pv0\", "
                "0, "
                "\"pv0\", 5",
                false},
            {"the second stripe on a physical volume the metadata doesn't have",
                "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 2\nstripe_size = 128\n\nstripes = [\n\"pv0\", "
                "0, "
                "\"pv7\", 4",
                false},
            {"areas that don't divide into stripe units",
                "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 2\nstripe_size = 3\n\nstripes = [\n\"pv0\", 0, "
                "\"pv0\", 4",
                false},
            // 2^55 sectors: a stripe unit is 2^64 bytes.
            {"stripe size in bytes overflows",
                "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 2\nstripe_size = 36028797018963968\n\nstripes "
                "= "
                "[\n\"pv0\", 0, \"pv0\", 4",
                false},
            {"two stripes with no stripe size",
                "stripe_count = 1\n\nstripes = [\n\"pv0\", 0",
                "stripe_count = 2\n\nstripes = [\n\"pv0\", 0, \"pv0\", 4",
                false},
            {"extents that don't divide into the stripes",
                "extent_count = 8\n\ntype = \"striped\"\nstripe_count = "
                "1\n\nstripes = [\n\"pv0\", 0",
                "extent_count = 7\n\ntype = \"striped\"\nstripe_count = "
                "2\nstripe_size = 128\n\nstripes = [\n\"pv0\", 0, \"pv0\", 4",
                false},
            {"hidden", ", \"VISIBLE\"]", "]", true},
        };
        for (const auto &c : cases) {
            int flags = -1;
            int volumes = -1;
            CPPUNIT_ASSERT_MESSAGE(c.what,
                opens_with_text(
                    c.what, replaced(text, c.from, c.to), &flags, &volumes));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(c.what, 1, volumes);
            int want = c.openable ? 0 : TSK_POOL_VOLUME_FLAG_NOT_OPENABLE;
            if (std::string(c.what) == "hidden") {
                want |= TSK_POOL_VOLUME_FLAG_HIDDEN;
            }
            CPPUNIT_ASSERT_EQUAL_MESSAGE(c.what, want, flags);
        }
        // Sizes that parse but whose bytes have no image offset (TSK_OFF_T,
        // at most 2^63 - 1): the volume is listed and flagged. The fixture
        // has extent_size 2048, pe_start 2048 and one volume of one segment
        // of 8 extents on extents 0-7. Each case trips one of the checks.
        const std::string one_segment =
            "segment_count = 1\n\nsegment1 {\nstart_extent = 0\n"
            "extent_count = 8\n";
        const std::string two_segments =
            "segment_count = 2\n\nsegment2 {\nstart_extent = 8\n"
            "extent_count = 8\n\ntype = \"striped\"\nstripe_count = 1\n\n"
            "stripes = [\n\"pv0\", 0\n]\n}\n\nsegment1 {\nstart_extent = 0\n"
            "extent_count = 8\n";
        const struct {
            const char *what;
            std::vector<std::pair<std::string, std::string>> changes;
        } huge[] = {
            // 2^55 sectors: an extent is 2^64 bytes.
            {"extent in bytes overflows",
                {{"extent_size = 2048", "extent_size = 36028797018963968"}}},
            // 2^55 sectors: the first extent is at byte 2^64.
            {"pe_start in bytes overflows",
                {{"pe_start = 2048", "pe_start = 36028797018963968"}}},
            // 2^54 sectors: the first extent is at byte 2^63.
            {"pe_start past the largest offset",
                {{"pe_start = 2048", "pe_start = 18014398509481984"}}},
            // Extents of 2^59 bytes, the first at byte 2^62: the volume
            // (2^62 bytes) has offsets, its last extent on the physical
            // volume doesn't.
            {"segment end past the largest offset",
                {{"extent_size = 2048", "extent_size = 1125899906842624"},
                    {"pe_start = 2048", "pe_start = 9007199254740992"}}},
            // Extents of 2^59 bytes, two segments of 8 on the same extents:
            // each segment's extents have offsets, the volume (2^63 bytes)
            // doesn't.
            {"volume past the largest offset",
                {{"extent_size = 2048", "extent_size = 1125899906842624"},
                    {one_segment, two_segments}}},
        };
        for (const auto &c : huge) {
            std::string changed = text;
            for (const auto &change : c.changes) {
                changed = replaced(changed, change.first, change.second);
            }
            int flags = -1;
            CPPUNIT_ASSERT_MESSAGE(
                c.what, opens_with_text(c.what, changed, &flags));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                c.what, int(TSK_POOL_VOLUME_FLAG_NOT_OPENABLE), flags);
        }
        // The control: the two segments with the fixture's extent size.
        int flags = -1;
        CPPUNIT_ASSERT(opens_with_text(
            "two segments", replaced(text, one_segment, two_segments), &flags));
        CPPUNIT_ASSERT_EQUAL(0, flags);

        // A volume group with no logical volumes: an empty list.
        int volumes = -1;
        CPPUNIT_ASSERT(opens_with_text("no volumes",
            text.substr(0, text.find("logical_volumes {")) + "}\n", nullptr,
            &volumes));
        CPPUNIT_ASSERT_EQUAL(0, volumes);
    }

    // A physical volume whose metadata doesn't list it (its label has
    // another UUID): the volume group is listed, with nothing openable.
    void member_unknown_to_the_metadata()
    {
        std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
        image[LABEL + 32] = image[LABEL + 32] == 'x' ? 'y' : 'x';
        put_le32(image, LABEL + 16, lvm_crc(image, LABEL + 20, 492));
        const ChangedImage changed("other-uuid.img", image);
        const ImgPtr img = open_path(changed.path());
        const PoolPtr pool(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT(pool != nullptr);
        CPPUNIT_ASSERT_EQUAL(1, pool->num_vols);
        CPPUNIT_ASSERT_EQUAL(int(TSK_POOL_VOLUME_FLAG_NOT_OPENABLE),
            static_cast<int>(pool->vol_list->flags));
    }

    // The pool type helpers know "lvm" (pstat -P lvm).
    void pool_type_names()
    {
        CPPUNIT_ASSERT_EQUAL(TSK_POOL_TYPE_LVM, tsk_pool_type_toid_utf8("lvm"));
        CPPUNIT_ASSERT_EQUAL(std::string("lvm"),
            std::string(tsk_pool_type_toname(TSK_POOL_TYPE_LVM)));
        CPPUNIT_ASSERT_EQUAL(
            TSK_POOL_TYPE_UNSUPP, tsk_pool_type_toid_utf8("lvm1"));
    }

    // No pool at all: zeros, and an image too short to hold a label.
    void not_a_pool()
    {
        const ChangedImage zeros("zeros.img", std::string(1024 * 1024, '\0'));
        const ImgPtr img = open_path(zeros.path());
        expect_no_pool("zeros", img.get(), 0);
        expect_no_pool("zeros at 4096", img.get(), 4096);
        const ChangedImage tiny("tiny.img", std::string(700, 'x'));
        const ImgPtr tiny_img = open_path(tiny.path());
        expect_no_pool("tiny", tiny_img.get(), 0);
    }

    // An APFS container (test/vm/fixtures/apfs/) is detected as APFS, as
    // before, and is not an LVM pool.
    void apfs_is_still_detected()
    {
        const ImgPtr img = open_path(pooltest::data_path("apfs/container.img"));
        for (const TSK_POOL_TYPE_ENUM type :
            {TSK_POOL_TYPE_DETECT, TSK_POOL_TYPE_APFS}) {
            const PoolPtr pool(tsk_pool_open_img_sing(img.get(), 0, type));
            CPPUNIT_ASSERT(pool != nullptr);
            CPPUNIT_ASSERT_EQUAL(TSK_POOL_TYPE_APFS, pool->ctype);
            CPPUNIT_ASSERT_EQUAL(1, pool->num_vols);
            CPPUNIT_ASSERT_EQUAL(
                std::string("tsk"), std::string(pool->vol_list->desc));
        }
        tsk_error_reset();
        const PoolPtr lvm(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT(lvm == nullptr);
        CPPUNIT_ASSERT_EQUAL(uint32_t(TSK_ERR_POOL_UNKTYPE), last_errno());
        // And an LVM physical volume is not an APFS container.
        const ImgPtr pv = open_image("wrapped.img");
        tsk_error_reset();
        const PoolPtr apfs(
            tsk_pool_open_img_sing(pv.get(), 0, TSK_POOL_TYPE_APFS));
        CPPUNIT_ASSERT(apfs == nullptr);
        CPPUNIT_ASSERT_EQUAL(uint32_t(TSK_ERR_POOL_UNKTYPE), last_errno());
    }

    // The members of a volume group of two physical volumes, opened
    // together with tsk_pool_open_img in either order (#69): one pool at
    // the first member's offset that lists every volume; each openable volume
    // (linear and striped) gives a pool image whose content hashes to
    // the record's, also the one with a segment on each member (spanning)
    // and the one on a member without a metadata area (nomda).
    void members_open_together_in_any_order()
    {
        unsigned groups = 0;
        unsigned read = 0;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            const FixtureRecord rec = record(name);
            if (rec.pvs.size() != 2) {
                continue;
            }
            ++groups;
            for (const bool reversed : {false, true}) {
                std::vector<FixturePv> pvs = rec.pvs;
                if (reversed) {
                    std::reverse(pvs.begin(), pvs.end());
                }
                const Members members(pvs);
                for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
                    const std::string what =
                        name + (reversed ? " reversed" : "") + type_name(type);
                    const PoolPtr pool = members.open(type);
                    CPPUNIT_ASSERT_MESSAGE(what, pool != nullptr);
                    read += check_group(what, pool.get(), rec);
                }
            }
        }
        CPPUNIT_ASSERT_EQUAL(3u, groups); // spanning, striped, nomda
        // spanning 3, striped 3 and nomda 2, in two orders, as two types.
        CPPUNIT_ASSERT_EQUAL(32u, read);
    }

    // Members that carry different versions of the metadata: the one with
    // the highest sequence number is used, whichever member has it and
    // wherever it is in the list. Copies of the fixture "spanning" in which
    // one member's metadata is newer (seqno 2) and names the second volume
    // differently.
    void highest_sequence_number_wins()
    {
        const FixtureRecord rec = record("spanning");
        for (const size_t newer : {size_t(0), size_t(1)}) {
            std::string image =
                read_file(pooltest::data_path("lvm/" + rec.pvs[newer].image));
            std::string text = metadata_text(image);
            text = replaced(text, "\nseqno = 1\n", "\nseqno = 2\n");
            text = replaced(text, "\nspan {\n", "\nrenamed {\n");
            set_metadata_text(image, text);
            const ChangedImage changed("newer.img", image);
            const ImgPtr newer_img = open_path(changed.path());
            const ImgPtr older_img = open_image(rec.pvs[1 - newer].image);
            for (const bool newer_first : {false, true}) {
                TSK_IMG_INFO *const imgs[] = {
                    newer_first ? newer_img.get() : older_img.get(),
                    newer_first ? older_img.get() : newer_img.get()};
                const TSK_OFF_T offsets[] = {0, 0};
                for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
                    const std::string what = "newer on pv" +
                        std::to_string(newer) +
                        (newer_first ? " first" : " last") + type_name(type);
                    tsk_error_reset();
                    const PoolPtr pool(
                        tsk_pool_open_img(2, imgs, offsets, type));
                    CPPUNIT_ASSERT_MESSAGE(what, pool != nullptr);
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, 3, pool->num_vols);
                    const TSK_POOL_VOLUME_INFO *vol = pool->vol_list->next;
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(
                        what, std::string("renamed"), std::string(vol->desc));
                    // Both members are present, whichever metadata is used.
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(
                        what, 0, static_cast<int>(vol->flags));
                    const ImgPtr vol_img(
                        pool->get_img_info(pool.get(), vol->block));
                    CPPUNIT_ASSERT_MESSAGE(what, vol_img != nullptr);
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, rec.lvs[1].sha256,
                        sha256_of(
                            vol_img.get(), pool->img_offset, rec.lvs[1].size));
                }
            }
        }
    }

    // A member whose own metadata is older and of the same volume group,
    // but which the newest metadata no longer lists (its physical volume
    // was taken out of the group while it was away): the pool opens from
    // the newest metadata, and the volumes it had are on a physical volume
    // that is not there. A copy of spanning-pv0 with seqno 2, in which pv1
    // has another identifier.
    void member_the_newest_metadata_no_longer_lists()
    {
        const FixtureRecord rec = record("spanning");
        std::string image =
            read_file(pooltest::data_path("lvm/" + rec.pvs[0].image));
        std::string text = metadata_text(image);
        text = replaced(text, "\nseqno = 1\n", "\nseqno = 2\n");
        std::string other = rec.pvs[1].uuid;
        other[0] = other[0] == 'x' ? 'y' : 'x';
        text = replaced(text, rec.pvs[1].uuid, other);
        set_metadata_text(image, text);
        const ChangedImage changed("newer.img", image);
        const ImgPtr newer_img = open_path(changed.path());
        const ImgPtr older_img = open_image(rec.pvs[1].image);
        const TSK_OFF_T offsets[] = {0, 0};
        for (const bool newer_first : {false, true}) {
            TSK_IMG_INFO *const imgs[] = {
                newer_first ? newer_img.get() : older_img.get(),
                newer_first ? older_img.get() : newer_img.get()};
            tsk_error_reset();
            const PoolPtr pool(
                tsk_pool_open_img(2, imgs, offsets, TSK_POOL_TYPE_LVM));
            CPPUNIT_ASSERT(pool != nullptr);
            CPPUNIT_ASSERT_EQUAL(3, pool->num_vols);
            // onpv0 is readable; span and onpv1 need the one not there.
            const TSK_POOL_VOLUME_INFO *vol = pool->vol_list;
            CPPUNIT_ASSERT_EQUAL(0, static_cast<int>(vol->flags));
            CPPUNIT_ASSERT_EQUAL(rec.lvs[0].sha256,
                sha256_of(ImgPtr(pool->get_img_info(pool.get(), 1)).get(),
                    pool->img_offset, rec.lvs[0].size));
            for (vol = vol->next; vol != nullptr; vol = vol->next) {
                CPPUNIT_ASSERT_EQUAL(
                    static_cast<int>(TSK_POOL_VOLUME_FLAG_NOT_OPENABLE),
                    static_cast<int>(vol->flags));
            }
        }
    }

    // The same physical volume given twice is no pool.
    void duplicated_member_is_no_pool()
    {
        for (const char *const name : {"spanning", "nomda", "wrapped"}) {
            const FixtureRecord rec = record(name);
            for (const FixturePv &pv : rec.pvs) {
                const Members twice({pv, pv});
                twice.expect_no_pool(std::string(name) + " twice " + pv.name);
            }
        }
        // Also next to the other member, which would make the group whole.
        const FixtureRecord rec = record("spanning");
        const Members three({rec.pvs[0], rec.pvs[1], rec.pvs[0]});
        three.expect_no_pool("spanning pv0 pv1 pv0");
    }

    // Members of two different volume groups are no pool: with metadata
    // each, in either order; and a member without a metadata area next to
    // the metadata of a volume group that is not its own.
    void members_of_different_volume_groups_are_no_pool()
    {
        const FixturePv spanning = record("spanning").pvs[0];
        const FixturePv striped = record("striped").pvs[1];
        const FixturePv nomda = record("nomda").pvs[1];
        CPPUNIT_ASSERT(!nomda.has_mda);
        Members({spanning, striped}).expect_no_pool("spanning striped");
        Members({striped, spanning}).expect_no_pool("striped spanning");
        Members({spanning, nomda}).expect_no_pool("spanning nomda");
        Members({nomda, spanning}).expect_no_pool("nomda spanning");
    }

    // A member that is not an LVM physical volume makes the open fail,
    // wherever it is in the list.
    void member_that_is_no_physical_volume()
    {
        const FixtureRecord rec = record("spanning");
        const ChangedImage zeros("zeros.img", std::string(1 << 20, '\0'));
        const ImgPtr none = open_path(zeros.path());
        const ImgPtr pv0 = open_image(rec.pvs[0].image);
        const ImgPtr pv1 = open_image(rec.pvs[1].image);
        const TSK_OFF_T offsets[] = {0, 0, 0};
        for (unsigned at = 0; at < 3; ++at) {
            std::vector<TSK_IMG_INFO *> imgs = {pv0.get(), pv1.get()};
            imgs.insert(imgs.begin() + at, none.get());
            for (const TSK_POOL_TYPE_ENUM type : BOTH_TYPES) {
                tsk_error_reset();
                const PoolPtr pool(
                    tsk_pool_open_img(3, imgs.data(), offsets, type));
                CPPUNIT_ASSERT_MESSAGE(std::to_string(at), pool == nullptr);
                CPPUNIT_ASSERT_EQUAL_MESSAGE(
                    std::to_string(at), no_pool_errno(type), last_errno());
            }
        }
    }

    // Two volume groups on one disk, their members four partitions out of
    // order (changed_image.h, lvm_disk): tsk_pool_open with the partitions
    // of one group, each member at its own offset in the one image. The
    // pool is at the first partition given.
    void members_in_partitions_of_one_disk()
    {
        const pooltest::LvmDisk disk;
        const ImgPtr img = open_path(disk.path());
        const std::unique_ptr<TSK_VS_INFO, VsCloser> vs(
            tsk_vs_open(img.get(), 0, TSK_VS_TYPE_DOS));
        CPPUNIT_ASSERT(vs != nullptr);
        struct Group {
            const char *fixture;
            std::vector<unsigned> partitions; // of pv0, pv1
        };
        const Group groups[] = {{"spanning", {2, 0}}, {"nomda", {3, 1}}};
        unsigned read = 0;
        for (const Group &group : groups) {
            const FixtureRecord rec = record(group.fixture);
            for (const bool reversed : {false, true}) {
                std::vector<const TSK_VS_PART_INFO *> parts;
                parts.reserve(group.partitions.size());
                for (const unsigned n : group.partitions) {
                    parts.push_back(disk.partition(vs.get(), n));
                }
                if (reversed) {
                    std::reverse(parts.begin(), parts.end());
                }
                const std::string what =
                    std::string(group.fixture) + (reversed ? " reversed" : "");
                tsk_error_reset();
                const PoolPtr pool(
                    tsk_pool_open(2, parts.data(), TSK_POOL_TYPE_DETECT));
                CPPUNIT_ASSERT_MESSAGE(what, pool != nullptr);
                CPPUNIT_ASSERT_EQUAL_MESSAGE(
                    what, uint64_t(parts[0]->start) * 512, pool->img_offset);
                read += check_group(what, pool.get(), rec);
            }
        }
        CPPUNIT_ASSERT_EQUAL(10u, read); // spanning 3, nomda 2, two orders
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(LvmOpenTest);
