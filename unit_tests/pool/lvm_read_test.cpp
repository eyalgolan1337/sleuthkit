/*
 * Reading LVM logical volumes (#67) through the pool API (tsk/libtsk.h
 * only): the pool image of every openable volume that lies on the physical
 * volume the pool was opened from, against the Fixture record's content
 * hash; reads at and across segment boundaries, within and across stripe
 * units of striped volumes (#70), at the end and outside the volume; the file systems on the volumes, walked by the validation setup's
 * harness (tsk_fs_open_img on the pool image at img_offset, autodetected)
 * against their Manifests.
 *
 * Byte 0 of a volume is at pool->img_offset in its pool image, and the pool
 * image is img_offset plus the volume's size long (docs/llm/vs-and-pool.md,
 * "From pool volume to image to file system").
 */
#include "changed_image.h"
#include "compare.h"
#include "harness.h"
#include "lvm_fixture.h"
#include "pool_test_data.h"
#include "sha256.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <algorithm>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using pooltest::FixtureLv;
using pooltest::FixturePv;
using pooltest::FixtureRecord;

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
open_image(const std::string &name)
{
    const std::string path = pooltest::data_path("lvm/" + name);
    ImgPtr img(tsk_img_open_utf8_sing(path.c_str(), TSK_IMG_TYPE_RAW, 0));
    CPPUNIT_ASSERT_MESSAGE(path, img != nullptr);
    return img;
}

PoolPtr
open_pool(TSK_IMG_INFO *img, const FixturePv &pv)
{
    tsk_error_reset();
    PoolPtr pool(tsk_pool_open_img_sing(
        img, static_cast<TSK_OFF_T>(pv.offset), TSK_POOL_TYPE_LVM));
    CPPUNIT_ASSERT_MESSAGE(pv.image, pool != nullptr);
    return pool;
}

// A volume the pool of `pv` alone can read: openable, with every segment
// on `pv`.
bool
readable_from(const FixtureLv &lv, const FixturePv &pv)
{
    return lv.openable && !pooltest::uses_another_pv(lv, pv.name);
}

// The SHA-256 of `len` bytes at `off` of the image, read with tsk_img_read
// in pieces of `piece` bytes; fails if a read comes back short.
std::string
sha256_of(TSK_IMG_INFO *img, TSK_OFF_T off, uint64_t len, size_t piece)
{
    tskval::Sha256 h;
    std::vector<char> buf(piece);
    uint64_t done = 0;
    while (done < len) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(piece, len - done));
        const ssize_t n = tsk_img_read(
            img, off + static_cast<TSK_OFF_T>(done), buf.data(), want);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            "read at " + std::to_string(off + static_cast<TSK_OFF_T>(done)),
            static_cast<ssize_t>(want), n);
        h.update(buf.data(), want);
        done += want;
    }
    return h.hex_digest();
}

uint32_t
last_errno()
{
    return static_cast<uint32_t>(tsk_error_get_errno());
}

// A pool volume of a Fixture image, its content read whole (and checked
// against the record's hash), and a way to read it again through a new
// pool image each time, so that every read goes through the pool image's
// read callback, not tsk_img_read's cache of an earlier one. The pool has
// every physical volume of the fixture as a member, in the record's order;
// `path` and `shift` replace the first one's image and move it within it.
class Volume {
  public:
    Volume(const std::string &name, unsigned index,
        const std::string &path = "", uint64_t shift = 0)
        : rec_(record(name)), lv_(rec_.lvs.at(index))
    {
        std::vector<TSK_IMG_INFO *> imgs;
        std::vector<TSK_OFF_T> offsets;
        for (const FixturePv &pv : rec_.pvs) {
            const bool first = imgs_.empty();
            const std::string file = first && !path.empty()
                ? path
                : pooltest::data_path("lvm/" + pv.image);
            imgs_.emplace_back(
                tsk_img_open_utf8_sing(file.c_str(), TSK_IMG_TYPE_RAW, 0));
            CPPUNIT_ASSERT_MESSAGE(file, imgs_.back() != nullptr);
            imgs.push_back(imgs_.back().get());
            offsets.push_back(
                static_cast<TSK_OFF_T>(pv.offset + (first ? shift : 0)));
        }
        tsk_error_reset();
        pool_.reset(tsk_pool_open_img(static_cast<int>(imgs.size()),
            imgs.data(), offsets.data(), TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT_MESSAGE(name, pool_ != nullptr);
        const ImgPtr vol = open();
        content_.resize(static_cast<size_t>(lv_.size));
        CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(lv_.size),
            tsk_img_read(vol.get(), start(), &content_[0], content_.size()));
        tskval::Sha256 h;
        h.update(content_.data(), content_.size());
        CPPUNIT_ASSERT_EQUAL_MESSAGE(name, lv_.sha256, h.hex_digest());
    }

    ImgPtr open() const
    {
        tsk_error_reset();
        ImgPtr vol(pool_->get_img_info(pool_.get(), lv_.index + 1));
        CPPUNIT_ASSERT(vol != nullptr);
        return vol;
    }

    // Where byte 0 of the volume is in its pool image.
    TSK_OFF_T start() const
    {
        return static_cast<TSK_OFF_T>(pool_->img_offset);
    }

    uint64_t size() const
    {
        return lv_.size;
    }

    // `len` bytes at byte `at` of the volume (relative to start()), read
    // through a new pool image: the result of tsk_img_read and what it read.
    ssize_t read(TSK_OFF_T at, size_t len, std::string &got) const
    {
        const ImgPtr vol = open();
        got.assign(len, '\0');
        tsk_error_reset();
        const ssize_t n = tsk_img_read(vol.get(), start() + at, &got[0], len);
        got.resize(n > 0 ? static_cast<size_t>(n) : 0);
        return n;
    }

    // Reads `len` bytes at byte `at` of the volume and expects them all,
    // equal to the volume's content there.
    void expect(TSK_OFF_T at, size_t len) const
    {
        const std::string what =
            "at " + std::to_string(at) + " len " + std::to_string(len);
        std::string got;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what, static_cast<ssize_t>(len), read(at, len, got));
        CPPUNIT_ASSERT_MESSAGE(
            what, got == content_.substr(static_cast<size_t>(at), len));
    }

    // Reads `len` bytes at byte `at` and expects only what is left of the
    // volume from there.
    void expect_short(TSK_OFF_T at, size_t len) const
    {
        const std::string what =
            "at " + std::to_string(at) + " len " + std::to_string(len);
        const size_t left =
            static_cast<size_t>(lv_.size) - static_cast<size_t>(at);
        CPPUNIT_ASSERT_MESSAGE(what, left < len);
        std::string got;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what, static_cast<ssize_t>(left), read(at, len, got));
        CPPUNIT_ASSERT_MESSAGE(
            what, got == content_.substr(static_cast<size_t>(at)));
    }

    // Reads `len` bytes at byte `at` and expects the read to fail with
    // TSK_ERR_IMG_READ_OFF.
    void expect_fail(TSK_OFF_T at, size_t len) const
    {
        const std::string what =
            "at " + std::to_string(at) + " len " + std::to_string(len);
        std::string got;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(what, ssize_t(-1), read(at, len, got));
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            what, uint32_t(TSK_ERR_IMG_READ_OFF), last_errno());
    }

  private:
    FixtureRecord rec_;
    FixtureLv lv_;
    std::vector<ImgPtr> imgs_;
    PoolPtr pool_;
    std::string content_;
};

// The differences from a volume's Manifest that its walk tolerates, in the
// Known failure list's format; the partition column is <fixture>-<volume>.
// The volume "xfs" of the fixture "single" is the XFS Fixture image v5,
// whose Manifest has a crtime of 0 that the harness reads as none (#50, as
// in the XFS unit tests: unit_tests/fs/xfs_fixture_data.h).
const char KNOWN_FAILURES[] =
    "unit single-xfs /times/epoch crtime crtime 0 reads as none (#50)\n";

const TSK_OFF_T MiB = 1024 * 1024;

// tsk_img_read reads at most this much through its cache; a longer read
// goes straight to the pool image's read callback.
const size_t PAST_CACHE = 128 * 1024;

} // namespace

class LvmReadTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(LvmReadTest);
    CPPUNIT_TEST(each_volume_reads_to_its_hash);
    CPPUNIT_TEST(reads_at_and_across_segment_boundaries);
    CPPUNIT_TEST(reads_within_and_across_stripe_units);
    CPPUNIT_TEST(reads_across_linear_and_striped_segments);
    CPPUNIT_TEST(reads_at_the_end_and_outside_the_volume);
    CPPUNIT_TEST(pool_at_an_unaligned_offset);
    CPPUNIT_TEST(each_file_system_walks_to_its_manifest);
    CPPUNIT_TEST_SUITE_END();

  public:
    // Every openable volume of every Fixture image, from each physical volume
    // that holds all of it and has a metadata area: a pool image of type
    // TSK_IMG_TYPE_POOL, img_offset plus the volume's size long, whose bytes
    // from img_offset hash to the record's. Read in 1 MiB pieces (past
    // tsk_img_read's cache) and in 4 KiB pieces (through it).
    void each_volume_reads_to_its_hash()
    {
        unsigned read = 0;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            const FixtureRecord rec = record(name);
            for (const FixturePv &pv : rec.pvs) {
                if (!pv.has_mda) {
                    continue;
                }
                const ImgPtr img = open_image(pv.image);
                const PoolPtr pool = open_pool(img.get(), pv);
                for (const FixtureLv &lv : rec.lvs) {
                    if (!readable_from(lv, pv)) {
                        continue;
                    }
                    const std::string what =
                        name + "/" + pv.name + " " + lv.name;
                    tsk_error_reset();
                    const ImgPtr vol(
                        pool->get_img_info(pool.get(), lv.index + 1));
                    CPPUNIT_ASSERT_MESSAGE(
                        what + ": " + (tsk_error_get() ? tsk_error_get() : ""),
                        vol != nullptr);
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(
                        what, TSK_IMG_TYPE_POOL, vol->itype);
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(what,
                        static_cast<TSK_OFF_T>(pv.offset + lv.size), vol->size);
                    const TSK_OFF_T start = pool->img_offset;
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(what + " 1 MiB", lv.sha256,
                        sha256_of(vol.get(), start, lv.size, 1 << 20));
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(what + " 4 KiB", lv.sha256,
                        sha256_of(vol.get(), start, lv.size, 4096));
                    ++read;
                }
            }
        }
        // single 2, segments 1, spanning 1 from each member, hidden 4
        // (data and three hidden ones), partition 1, nomda 1, wrapped 1,
        // stale 2.
        CPPUNIT_ASSERT_EQUAL(14u, read);
    }

    // The fixture "segments": four segments of 4 MiB, out of order on the
    // physical volume and with gaps between them (0+4:pv0@16, 4+4:pv0@2,
    // 8+4:pv0@20, 12+4:pv0@8, extents of 1 MiB). Reads that start, end or
    // cross a segment boundary, or an extent boundary inside a segment,
    // through tsk_img_read's cache and past it, unaligned too.
    void reads_at_and_across_segment_boundaries()
    {
        const Volume v("segments", 0);
        for (const TSK_OFF_T boundary : {4 * MiB, 8 * MiB, 12 * MiB}) {
            v.expect(boundary, 512);
            v.expect(boundary - 512, 512);
            v.expect(boundary - 1, 2);
            v.expect(boundary - 100, 200);
            v.expect(boundary - 3, 7);
            v.expect(boundary - 1000, PAST_CACHE);
            v.expect(boundary - 4 * MiB + 17, 4 * MiB);
        }
        v.expect(MiB - 1, 2); // an extent boundary inside a segment
        // Across all four segments, unaligned, in one read.
        v.expect(3 * MiB + 5, 10 * MiB);
        v.expect(0, static_cast<size_t>(v.size()));
    }

    // The striped volumes of the fixture "striped", from both members: two
    // stripes of 4 KiB (stripe4k, 8 MiB) and of 64 KiB (stripe64k, 16 MiB),
    // each stripe's area on another member. Reads that start or end inside
    // a stripe unit, are inside one, cross one boundary or several, cross
    // an extent boundary, through tsk_img_read's cache and past it; the last
    // byte and a short read at the end.
    void reads_within_and_across_stripe_units()
    {
        const struct {
            unsigned index;
            TSK_OFF_T unit;
        } volumes[] = {{1, 4096}, {0, 64 * 1024}};
        for (const auto &vol : volumes) {
            const Volume v("striped", vol.index);
            const TSK_OFF_T unit = vol.unit;
            const size_t u = static_cast<size_t>(unit);
            v.expect(0, 1);
            v.expect(100, 200);         // inside the first unit
            v.expect(unit - 1, 2);      // across the first unit boundary
            v.expect(unit - 512, 1024); // sector-aligned, across it
            v.expect(unit, u);          // exactly the second unit
            v.expect(2 * unit - 3, 7);  // from the second stripe's unit back
                                        // to the first stripe's
            v.expect(3 * unit - 5, u + 10); // across three units
            v.expect(5 * unit + 7, 5 * u + 3);
            v.expect(MiB - 1, 2); // an extent boundary
            v.expect(1000, PAST_CACHE);
            v.expect(3 * MiB + 17, 3 * u + 4 * static_cast<size_t>(MiB));
            v.expect(0, static_cast<size_t>(v.size()));
            const TSK_OFF_T end = static_cast<TSK_OFF_T>(v.size());
            v.expect(end - 1, 1);
            v.expect(end - unit - 1, u + 1);
            v.expect_short(end - 3, 7);
            v.expect_short(end - unit - 9, PAST_CACHE);
        }
    }

    // The fixture "striped"'s volume mixed, from both members: a linear
    // segment of 4 MiB on pv0, a striped one of 8 MiB (two stripes of
    // 128 KiB, the first on pv1), a linear one of 4 MiB on pv1. Reads that
    // start, end or cross the boundaries between them, and one across all
    // three.
    void reads_across_linear_and_striped_segments()
    {
        const Volume v("striped", 2);
        const size_t unit = 128 * 1024;
        for (const TSK_OFF_T boundary : {4 * MiB, 12 * MiB}) {
            v.expect(boundary, 1);
            v.expect(boundary - 1, 2);
            v.expect(boundary - 512, 512);
            v.expect(boundary - 3, 7);
            v.expect(boundary - 1000, PAST_CACHE);
            v.expect(
                boundary - static_cast<TSK_OFF_T>(unit) - 5, 2 * unit + 10);
        }
        v.expect(4 * MiB - 3, 8 * static_cast<size_t>(MiB) + 6);
        v.expect(0, static_cast<size_t>(v.size()));
    }

    // The fixture "partition": the physical volume at 2 MiB, one volume of
    // 8 MiB. The last byte, reads that run past the end (short), and reads
    // past the end and below img_offset (failed, TSK_ERR_IMG_READ_OFF).
    // Below img_offset the lengths are multiples of 512: tsk_img_read turns
    // a failed read of another length into success (docs/llm/base-and-img.md,
    // "Known defects and traps", tsk_img_read_no_cache).
    void reads_at_the_end_and_outside_the_volume()
    {
        const Volume v("partition", 0);
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(2 * MiB), v.start());
        const TSK_OFF_T end = static_cast<TSK_OFF_T>(v.size());
        v.expect(end - 1, 1);
        v.expect(end - 512, 512);
        v.expect_short(end - 1, 2);
        v.expect_short(end - 1000, 4096);
        v.expect_short(end - 1000, PAST_CACHE);
        v.expect_short(0, static_cast<size_t>(v.size()) + PAST_CACHE);

        v.expect_fail(end, 1);
        v.expect_fail(end, PAST_CACHE);
        v.expect_fail(end + 3 * MiB, 512);
        v.expect_fail(-1, 512);
        v.expect_fail(-512, 512);
        v.expect_fail(-512, PAST_CACHE);
        v.expect_fail(-v.start(), 512);
    }

    // A physical volume at an offset that is not a multiple of 512 (the
    // fixture "wrapped" moved by 1000 bytes): tsk_img_read fills its cache
    // from 512-byte boundaries, below the volume, and falls back to reading
    // without the cache; the volume still reads right.
    void pool_at_an_unaligned_offset()
    {
        const std::string original =
            pooltest::read_file(pooltest::data_path("lvm/wrapped.img"));
        const pooltest::ChangedImage moved(
            "moved.img", std::string(1000, 'x') + original);
        const Volume v("wrapped", 0, moved.path(), 1000);
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(1000), v.start());
        v.expect(0, 1);
        v.expect(0, 512);
        v.expect(511, 2);
        v.expect(MiB - 3, 4096);
        v.expect(static_cast<TSK_OFF_T>(v.size()) - 1, 1);
        v.expect_short(static_cast<TSK_OFF_T>(v.size()) - 10, 4096);
        v.expect_fail(-1, 512);
    }

    // The file system of every visible volume that a member can read and
    // that has a Manifest (XFS and ext4): the harness opens the pool at the
    // physical volume's offset (autodetected), the volume's pool image, and
    // the file system in it at img_offset (autodetected), walks it and
    // closes them in reverse order (file system, pool image, pool, image).
    // The walk matches the Manifest under the Strict rules.
    void each_file_system_walks_to_its_manifest()
    {
        unsigned walked = 0;
        size_t known_seen = 0;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            const FixtureRecord rec = record(name);
            for (const FixturePv &pv : rec.pvs) {
                if (!pv.has_mda) {
                    continue;
                }
                for (const FixtureLv &lv : rec.lvs) {
                    if (!readable_from(lv, pv) || !lv.visible ||
                        lv.manifest.empty()) {
                        continue;
                    }
                    const std::string what =
                        name + "/" + pv.name + " " + lv.name;
                    tskval::HarnessOptions opts;
                    opts.images.push_back(
                        pooltest::data_path("lvm/" + pv.image));
                    opts.offsets.push_back(pv.offset);
                    opts.pool_volume = lv.index + 1;
                    std::stringstream out;
                    std::ostringstream err;
                    const int rc = tskval::run_harness(opts, out, err);
                    CPPUNIT_ASSERT_EQUAL_MESSAGE(
                        what + "\n" + err.str(), int(tskval::HARNESS_OK), rc);

                    tskval::Manifest walk;
                    tskval::Manifest expected;
                    std::string error;
                    const std::string what_ = what + ": ";
                    bool ok = tskval::read_manifest(out, walk, error);
                    CPPUNIT_ASSERT_MESSAGE(what_ + error, ok);
                    std::ifstream in(pooltest::data_path("lvm/" + lv.manifest));
                    ok = tskval::read_manifest(in, expected, error);
                    CPPUNIT_ASSERT_MESSAGE(what_ + error, ok);
                    CPPUNIT_ASSERT_MESSAGE(what, !expected.entries.empty());

                    tskval::CompareOptions options;
                    options.mode = tskval::Mode::Strict;
                    options.check = "unit";
                    options.partition = name + "-" + lv.name;
                    std::istringstream known(KNOWN_FAILURES);
                    ok = tskval::read_known_failures(
                        known, options.known_failures, error);
                    CPPUNIT_ASSERT_MESSAGE(error, ok);
                    const tskval::CompareResult result =
                        tskval::compare_manifests(expected, walk, options);
                    std::ostringstream report;
                    tskval::write_report(report, result);
                    CPPUNIT_ASSERT_MESSAGE(what + "\n" + report.str(),
                        result.verdict() == tskval::Verdict::Pass);
                    known_seen += result.known;
                    ++walked;
                }
            }
        }
        // single 2 (xfs, ext4), segments 1, spanning 1 from each member,
        // hidden 1, partition 1, nomda 1, wrapped 1, stale 2.
        CPPUNIT_ASSERT_EQUAL(11u, walked);
        CPPUNIT_ASSERT_EQUAL(size_t(1), known_seen);
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(LvmReadTest);
