/*
 * TskAuto on pools (#68): the walk of an LVM physical volume's visible
 * volumes, found on a whole disk and in a partition by findFilesInImg, with
 * the subclass's filters, the volumes it cannot walk and the errors it
 * registers; and pools the subclass skips or stops at (LVM, APFS), which
 * findFilesInPool closes. valgrind on test_pool shows the closes (no read of
 * a closed pool, nothing left allocated). And the validation setup's
 * harness in its TskAuto mode (tsk-harness --auto) over every Fixture image,
 * compared with the Manifests of the volumes it walks.
 */
#include "changed_image.h"
#include "compare.h"
#include "harness.h"
#include "lvm_fixture.h"
#include "lvm_patch.h"
#include "manifest.h"
#include "pool_test_data.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

struct ImgCloser {
    void operator()(TSK_IMG_INFO *img) const
    {
        tsk_img_close(img);
    }
};
using ImgPtr = std::unique_ptr<TSK_IMG_INFO, ImgCloser>;

ImgPtr
open_path(const std::string &path)
{
    const char *const paths[] = {path.c_str()};
    return ImgPtr(tsk_img_open_utf8(1, paths, TSK_IMG_TYPE_RAW, 0));
}

ImgPtr
open_image(const std::string &name)
{
    return open_path(pooltest::data_path(name));
}

using Paths = std::set<std::string>;

// The paths of a Manifest in the test data directory, the root left out
// (processFile is not called for it).
Paths
manifest_paths(const std::string &name)
{
    std::ifstream in(pooltest::data_path(name));
    tskval::Manifest m;
    std::string error;
    const bool read = tskval::read_manifest(in, m, error);
    CPPUNIT_ASSERT_MESSAGE(name + ": " + error, read);
    Paths paths;
    for (const tskval::Entry &e : m.entries) {
        if (e.path != "/") {
            paths.insert(e.path);
        }
    }
    CPPUNIT_ASSERT_MESSAGE(name, !paths.empty());
    return paths;
}

// Answers filterPool with a fixed value and filterPoolVol with CONT, or with
// a given answer for one volume index, and records what the walk reaches:
// the volumes passed to filterPoolVol, and per volume index the paths of the
// allocated names passed to processFile (TSK's virtual entries and . and ..
// left out, as the harness does).
class PoolWalker : public TskAuto {
  public:
    explicit PoolWalker(TSK_FILTER_ENUM pool_answer = TSK_FILTER_CONT)
        : m_pool_answer(pool_answer)
    {
        setFileFilterFlags(TSK_FS_DIR_WALK_FLAG_ALLOC);
    }

    void answer_volume(int index, TSK_FILTER_ENUM answer)
    {
        m_vol_index = index;
        m_vol_answer = answer;
    }

    // processFile answers TSK_STOP for the first file, after asking every
    // walk to stop (setStopProcessing) if `everything`.
    void stop_at_first_file(bool everything)
    {
        m_stop_at_file = true;
        m_stop_everything = everything;
    }

    // handleError asks every walk to stop (setStopProcessing).
    void stop_on_error()
    {
        m_stop_on_error = true;
    }

    uint8_t handleError() override
    {
        if (m_stop_on_error) {
            setStopProcessing();
        }
        return 0;
    }

    TSK_RETVAL_ENUM
    processFile(TSK_FS_FILE *file, const char *path) override
    {
        ++files;
        if (m_stop_at_file && file_systems.size() == 1 && files == 1) {
            if (m_stop_everything) {
                setStopProcessing();
            }
            return TSK_STOP;
        }
        const TSK_FS_NAME *name = file->name;
        if (name == nullptr || name->name == nullptr ||
            TSK_FS_ISDOT(name->name) ||
            name->meta_addr == TSK_FS_ORPHANDIR_INUM(file->fs_info) ||
            name->type == TSK_FS_NAME_TYPE_VIRT ||
            name->type == TSK_FS_NAME_TYPE_VIRT_DIR) {
            return TSK_OK;
        }
        paths[current].insert("/" + std::string(path) + name->name);
        pool_paths[{pool_offsets.back(), current}].insert(
            "/" + std::string(path) + name->name);
        return TSK_OK;
    }

    // filterVol answers SKIP for the volume that starts at this sector.
    void skip_partition_at(uint64_t sector)
    {
        m_skip_sector = sector;
        m_skip_partition = true;
    }

    TSK_FILTER_ENUM
    filterVol(const TSK_VS_PART_INFO *part) override
    {
        return m_skip_partition && part->start == m_skip_sector
            ? TSK_FILTER_SKIP
            : TSK_FILTER_CONT;
    }

    TSK_FILTER_ENUM
    filterPool(const TSK_POOL_INFO *pool) override
    {
        ++pools;
        pool_type = pool->ctype;
        pool_offsets.push_back(pool->img_offset);
        return m_pool_answer;
    }

    TSK_FILTER_ENUM
    filterPoolVol(const TSK_POOL_VOLUME_INFO *vol) override
    {
        current = static_cast<int>(vol->index);
        volumes.push_back(current);
        return current == m_vol_index ? m_vol_answer : TSK_FILTER_CONT;
    }

    TSK_FILTER_ENUM
    filterFs(TSK_FS_INFO *) override
    {
        file_systems.push_back(current);
        pool_file_systems.emplace_back(pool_offsets.back(), current);
        return TSK_FILTER_CONT;
    }

    unsigned files = 0;
    unsigned pools = 0;
    TSK_POOL_TYPE_ENUM pool_type = TSK_POOL_TYPE_UNSUPP;
    int current = -1; // the volume index last passed to filterPoolVol
    std::vector<int> volumes;
    std::vector<int> file_systems;
    std::map<int, Paths> paths;
    // The same, told apart by pool: the img_offset of each pool passed to
    // filterPool, and (that offset, volume index) of each file system and
    // of its paths.
    using PoolVolume = std::pair<uint64_t, int>;
    std::vector<uint64_t> pool_offsets;
    std::vector<PoolVolume> pool_file_systems;
    std::map<PoolVolume, Paths> pool_paths;

  private:
    TSK_FILTER_ENUM m_pool_answer;
    bool m_skip_partition = false;
    uint64_t m_skip_sector = 0;
    int m_vol_index = -1;
    TSK_FILTER_ENUM m_vol_answer = TSK_FILTER_CONT;
    bool m_stop_at_file = false;
    bool m_stop_everything = false;
    bool m_stop_on_error = false;
};

// A subclass with no filter of its own for pools and pool volumes: it has
// TskAuto's answers for them. Records, per file system in the order of
// filterFs, the paths passed to processFile (chosen as PoolWalker does).
class DefaultWalker : public TskAuto {
  public:
    DefaultWalker()
    {
        setFileFilterFlags(TSK_FS_DIR_WALK_FLAG_ALLOC);
    }

    uint8_t handleError() override
    {
        return 0;
    }

    TSK_RETVAL_ENUM
    processFile(TSK_FS_FILE *file, const char *path) override
    {
        const TSK_FS_NAME *name = file->name;
        if (name == nullptr || name->name == nullptr ||
            TSK_FS_ISDOT(name->name) ||
            name->meta_addr == TSK_FS_ORPHANDIR_INUM(file->fs_info) ||
            name->type == TSK_FS_NAME_TYPE_VIRT ||
            name->type == TSK_FS_NAME_TYPE_VIRT_DIR) {
            return TSK_OK;
        }
        paths.back().insert("/" + std::string(path) + name->name);
        return TSK_OK;
    }

    TSK_FILTER_ENUM
    filterFs(TSK_FS_INFO *fs) override
    {
        types.push_back(fs->ftype);
        paths.emplace_back();
        return TSK_FILTER_CONT;
    }

    std::vector<TSK_FS_TYPE_ENUM> types;
    std::vector<Paths> paths;
};

// Opens the image for the walker.
void
attach(PoolWalker &walker, const ImgPtr &img, const std::string &what)
{
    CPPUNIT_ASSERT_MESSAGE(what, img != nullptr);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(
        what, static_cast<uint8_t>(0), walker.openImageHandle(img.get()));
}

// Checks one registered error: its TSK error code and second message.
void
check_error(const TskAuto::error_record &rec, int code, const std::string &msg2)
{
    CPPUNIT_ASSERT_EQUAL(code, rec.code);
    CPPUNIT_ASSERT_EQUAL(msg2, rec.msg2);
}

std::string
errors_text(PoolWalker &walker)
{
    std::string text;
    for (TskAuto::error_record rec : walker.getErrorList()) {
        text += TskAuto::errorRecordToString(rec) + "\n";
    }
    return text;
}

// The differences from a volume's Manifest that a walk tolerates, as in
// lvm_read_test.cpp: the XFS Fixture image v5's crtime of 0 (#50).
const char KNOWN_FAILURES[] =
    "unit single-xfs /times/epoch crtime crtime 0 reads as none (#50)\n";

// Runs the harness's TskAuto walk of a whole image for one pool volume.
int
run_auto_harness(const std::string &image, uint64_t pool_volume,
    tskval::Manifest &walk, std::string &err_text)
{
    tskval::HarnessOptions opts;
    opts.images.push_back(image);
    opts.auto_walk = true;
    opts.pool_volume = pool_volume;
    std::stringstream out;
    std::ostringstream err;
    const int rc = tskval::run_harness(opts, out, err);
    err_text = err.str();
    std::string error;
    const bool read = tskval::read_manifest(out, walk, error);
    CPPUNIT_ASSERT_MESSAGE(image + ": " + error, read);
    return rc;
}

// Runs the harness's TskAuto walk of `image` for the pool volume of `lv`
// and compares the file system it walked there with lv's Manifest under the
// Strict rules (Known failures: KNOWN_FAILURES, partition `partition`).
// Returns the number of Known failures the comparison met.
size_t
expect_auto_walk(const std::string &what, const std::string &image,
    const pooltest::FixtureLv &lv, const std::string &partition)
{
    tskval::Manifest walk;
    std::string err;
    const int rc = run_auto_harness(image, lv.index + 1, walk, err);
    const std::string what_nl = what + "\n";
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what_nl + err, int(tskval::HARNESS_OK), rc);

    tskval::Manifest expected;
    std::string error;
    std::ifstream in(pooltest::data_path("lvm/" + lv.manifest));
    const bool parsed = tskval::read_manifest(in, expected, error);
    const std::string what_ = what + ": ";
    CPPUNIT_ASSERT_MESSAGE(what_ + error, parsed);
    tskval::CompareOptions options;
    options.mode = tskval::Mode::Strict;
    options.check = "unit";
    options.partition = partition;
    std::istringstream known(KNOWN_FAILURES);
    CPPUNIT_ASSERT_MESSAGE(error,
        tskval::read_known_failures(known, options.known_failures, error));
    const tskval::CompareResult result =
        tskval::compare_manifests(expected, walk, options);
    std::ostringstream report;
    tskval::write_report(report, result);
    CPPUNIT_ASSERT_MESSAGE(
        what + "\n" + report.str(), result.verdict() == tskval::Verdict::Pass);
    return result.known;
}

} // namespace

// The walk of the two volume groups of LvmDisk (changed_image.h), whose
// pools are at the given offsets: every volume's file system once, in each
// pool's volume order, with the paths of its Manifest.
void
check_disk_volumes(PoolWalker &walker, uint64_t spanning, uint64_t nomda)
{
    using PoolVolume = PoolWalker::PoolVolume;
    const std::vector<std::pair<PoolVolume, const char *>> expected = {
        {{spanning, 0}, "lvm/spanning-onpv0.manifest"},
        {{spanning, 1}, "lvm/spanning-span.manifest"},
        {{spanning, 2}, "lvm/spanning-onpv1.manifest"},
        {{nomda, 0}, "lvm/nomda-onpv0.manifest"},
        {{nomda, 1}, "lvm/nomda-onpv1.manifest"},
    };
    std::vector<PoolVolume> volumes;
    for (const auto &e : expected) {
        volumes.push_back(e.first);
        CPPUNIT_ASSERT_MESSAGE(
            e.second, walker.pool_paths[e.first] == manifest_paths(e.second));
    }
    CPPUNIT_ASSERT(walker.pool_file_systems == volumes);
    CPPUNIT_ASSERT_EQUAL(expected.size(), walker.pool_paths.size());
}

class AutoPoolTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(AutoPoolTest);
    CPPUNIT_TEST(whole_disk_walks_every_volume);
    CPPUNIT_TEST(physical_volume_in_a_partition);
    CPPUNIT_TEST(hidden_volumes_are_not_walked);
    CPPUNIT_TEST(volume_on_a_missing_member_is_one_error);
    CPPUNIT_TEST(walk_goes_on_after_volumes_it_cannot_open);
    CPPUNIT_TEST(volume_without_a_file_system_is_one_error);
    CPPUNIT_TEST(skipped_volume);
    CPPUNIT_TEST(skipped_volume_that_cannot_be_opened);
    CPPUNIT_TEST(stop_at_a_volume);
    CPPUNIT_TEST(stop_in_process_file);
    CPPUNIT_TEST(stop_processing_in_process_file);
    CPPUNIT_TEST(stop_processing_on_an_error);
    CPPUNIT_TEST(stop_processing_on_a_volume_without_a_file_system);
    CPPUNIT_TEST(apfs_container_walked_as_before);
    CPPUNIT_TEST(harness_auto_walk_matches_each_manifest);
    CPPUNIT_TEST(harness_auto_walk_of_striped_volumes);
    CPPUNIT_TEST(harness_auto_walk_of_a_volume_it_cannot_open);
    CPPUNIT_TEST(harness_lists_pool_volumes);
    CPPUNIT_TEST(volume_groups_of_one_disk_are_each_walked_once);
    CPPUNIT_TEST(volume_group_whose_first_partition_is_skipped);
    CPPUNIT_TEST(damaged_physical_volume_is_an_error_and_the_walk_goes_on);
    CPPUNIT_TEST(volume_groups_are_walked_again_by_a_second_walk);
    CPPUNIT_TEST(skipped_volume_group_is_offered_from_each_member);
    CPPUNIT_TEST(find_files_in_pool_opens_one_member);
    CPPUNIT_TEST(skipped_pool);
    CPPUNIT_TEST(stop_at_the_pool);
    CPPUNIT_TEST(default_filters_walk_an_lvm_pool);
    CPPUNIT_TEST(default_filters_walk_an_lvm_pool_in_a_partition);
    CPPUNIT_TEST(default_filters_walk_an_apfs_container);
    CPPUNIT_TEST(default_pool_filters_answer_cont);
    CPPUNIT_TEST_SUITE_END();

  public:
    // A physical volume on a whole disk (no volume system): findFilesInImg
    // finds the pool and walks the file system of each volume, XFS and ext4,
    // with no error.
    void whole_disk_walks_every_volume()
    {
        PoolWalker walker;
        const ImgPtr img = open_image("lvm/single.img");
        attach(walker, img, "single");

        CPPUNIT_ASSERT_EQUAL_MESSAGE(errors_text(walker),
            static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT_EQUAL(1u, walker.pools);
        CPPUNIT_ASSERT_EQUAL(TSK_POOL_TYPE_LVM, walker.pool_type);
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.paths[0] == manifest_paths("xfs/v5.manifest"));
        CPPUNIT_ASSERT(
            walker.paths[1] == manifest_paths("lvm/single-ext4.manifest"));
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // A physical volume in a GPT partition at 2 MiB: findFilesInImg walks
    // the volume system, finds the pool in the partition and walks its
    // volume; the unallocated areas around it are no error.
    void physical_volume_in_a_partition()
    {
        PoolWalker walker;
        const ImgPtr img = open_image("lvm/partition.img");
        attach(walker, img, "partition");

        CPPUNIT_ASSERT_EQUAL_MESSAGE(errors_text(walker),
            static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT_EQUAL(1u, walker.pools);
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
        CPPUNIT_ASSERT(
            walker.paths[0] == manifest_paths("lvm/partition-inpart.manifest"));
    }

    // hidden: the visible volumes are data, the thin pool and the thin
    // volume; the hidden ones (lvol0_pmspare, pool_tmeta, pool_tdata) are
    // neither filtered nor walked. The thin pool and the thin volume cannot
    // be opened: one error each (the pool image's TSK_ERR_POOL_GENPOOL, with
    // the volume's -B number), and data is walked.
    void hidden_volumes_are_not_walked()
    {
        PoolWalker walker;
        const ImgPtr img = open_image("lvm/hidden.img");
        attach(walker, img, "hidden");

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(1), walker.findFilesInImg());
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1, 2}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
        CPPUNIT_ASSERT(
            walker.paths[0] == manifest_paths("lvm/hidden-data.manifest"));
        CPPUNIT_ASSERT_EQUAL(static_cast<size_t>(1), walker.paths.size());

        const std::vector<TskAuto::error_record> errors = walker.getErrorList();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<size_t>(2), errors.size());
        check_error(errors[0], TSK_ERR_POOL_GENPOOL, "Block: 2");
        check_error(errors[1], TSK_ERR_POOL_GENPOOL, "Block: 3");
    }

    // nomda-pv0 alone: onpv0 is walked; onpv1 lies on the missing member
    // and is one error.
    void volume_on_a_missing_member_is_one_error()
    {
        PoolWalker walker;
        const ImgPtr img = open_image("lvm/nomda-pv0.img");
        attach(walker, img, "nomda-pv0");

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(1), walker.findFilesInImg());
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
        CPPUNIT_ASSERT(
            walker.paths[0] == manifest_paths("lvm/nomda-onpv0.manifest"));

        const std::vector<TskAuto::error_record> errors = walker.getErrorList();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<size_t>(1), errors.size());
        check_error(errors[0], TSK_ERR_POOL_GENPOOL, "Block: 2");
    }

    // spanning-pv1 alone: onpv0 and span come first and cannot be opened
    // from it; onpv1, after them, is still walked.
    void walk_goes_on_after_volumes_it_cannot_open()
    {
        PoolWalker walker;
        const ImgPtr img = open_image("lvm/spanning-pv1.img");
        attach(walker, img, "spanning-pv1");

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(1), walker.findFilesInImg());
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1, 2}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({2}));
        CPPUNIT_ASSERT(
            walker.paths[2] == manifest_paths("lvm/spanning-onpv1.manifest"));

        const std::vector<TskAuto::error_record> errors = walker.getErrorList();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<size_t>(2), errors.size());
        check_error(errors[0], TSK_ERR_POOL_GENPOOL, "Block: 1");
        check_error(errors[1], TSK_ERR_POOL_GENPOOL, "Block: 2");
    }

    // A copy of stale whose first volume (extent 0 of pv0, at 1 MiB) has
    // its first 64 KiB zeroed, so it holds no file system (as a swap volume
    // holds none TSK walks): one error (the file system open's), and the
    // second volume is still walked.
    void volume_without_a_file_system_is_one_error()
    {
        std::string content =
            pooltest::read_file(pooltest::data_path("lvm/stale.img"));
        content.replace(1024 * 1024, 64 * 1024, 64 * 1024, '\0');
        const pooltest::ChangedImage changed("nofs-stale.img", content);

        PoolWalker walker;
        const ImgPtr img = open_path(changed.path());
        attach(walker, img, "nofs-stale");

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(1), walker.findFilesInImg());
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({1}));
        CPPUNIT_ASSERT(
            walker.paths[1] == manifest_paths("lvm/stale-second.manifest"));

        const std::vector<TskAuto::error_record> errors = walker.getErrorList();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<size_t>(1), errors.size());
        check_error(errors[0], TSK_ERR_FS_UNKTYPE, "Block: 1");
    }

    // filterPoolVol SKIP for the XFS volume of single: only ext4 is walked.
    void skipped_volume()
    {
        PoolWalker walker;
        walker.answer_volume(0, TSK_FILTER_SKIP);
        const ImgPtr img = open_image("lvm/single.img");
        attach(walker, img, "single");

        CPPUNIT_ASSERT_EQUAL_MESSAGE(errors_text(walker),
            static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({1}));
        CPPUNIT_ASSERT(
            walker.paths[1] == manifest_paths("lvm/single-ext4.manifest"));
        CPPUNIT_ASSERT_EQUAL(static_cast<size_t>(1), walker.paths.size());
    }

    // A skipped volume is not opened, so one that cannot be is no error.
    void skipped_volume_that_cannot_be_opened()
    {
        PoolWalker walker;
        walker.answer_volume(1, TSK_FILTER_SKIP);
        const ImgPtr img = open_image("lvm/nomda-pv0.img");
        attach(walker, img, "nomda-pv0");

        CPPUNIT_ASSERT_EQUAL_MESSAGE(errors_text(walker),
            static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
    }

    // filterPoolVol STOP for the first volume of single: nothing is walked,
    // the next volume is not filtered, findFilesInPool returns TSK_STOP.
    void stop_at_a_volume()
    {
        PoolWalker walker;
        walker.answer_volume(0, TSK_FILTER_STOP);
        const ImgPtr img = open_image("lvm/single.img");
        attach(walker, img, "single");

        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(TSK_STOP), walker.findFilesInPool(0));
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0}));
        CPPUNIT_ASSERT(walker.file_systems.empty());
        CPPUNIT_ASSERT_EQUAL(0u, walker.files);
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // processFile answers TSK_STOP for the first file of single's first
    // volume: as for partitions, that ends the walk of that file system
    // only, and the next volume is walked.
    void stop_in_process_file()
    {
        PoolWalker walker;
        walker.stop_at_first_file(false);
        const ImgPtr img = open_image("lvm/single.img");
        attach(walker, img, "single");

        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(TSK_OK), walker.findFilesInPool(0));
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.paths[0].empty());
        CPPUNIT_ASSERT(
            walker.paths[1] == manifest_paths("lvm/single-ext4.manifest"));
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // processFile calls setStopProcessing and answers TSK_STOP for the
    // first file: the walk of single ends there; the second volume is not
    // filtered, and findFilesInPool returns TSK_STOP.
    void stop_processing_in_process_file()
    {
        PoolWalker walker;
        walker.stop_at_first_file(true);
        const ImgPtr img = open_image("lvm/single.img");
        attach(walker, img, "single");

        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(TSK_STOP), walker.findFilesInPool(0));
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
        CPPUNIT_ASSERT_EQUAL(1u, walker.files);
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // handleError calls setStopProcessing: on hidden, data is walked, the
    // thin pool cannot be opened and its error stops the walk there; the
    // thin volume is not filtered, and findFilesInPool returns TSK_STOP.
    void stop_processing_on_an_error()
    {
        PoolWalker walker;
        walker.stop_on_error();
        const ImgPtr img = open_image("lvm/hidden.img");
        attach(walker, img, "hidden");

        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(TSK_STOP), walker.findFilesInPool(0));
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0, 1}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
        CPPUNIT_ASSERT_EQUAL(
            static_cast<size_t>(1), walker.getErrorList().size());
    }

    // The same when the error is a volume without a file system (the
    // changed copy of stale): its error stops the walk before the second.
    void stop_processing_on_a_volume_without_a_file_system()
    {
        std::string content =
            pooltest::read_file(pooltest::data_path("lvm/stale.img"));
        content.replace(1024 * 1024, 64 * 1024, 64 * 1024, '\0');
        const pooltest::ChangedImage changed("nofs-stop-stale.img", content);

        PoolWalker walker;
        walker.stop_on_error();
        const ImgPtr img = open_path(changed.path());
        attach(walker, img, "nofs-stop-stale");

        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(TSK_STOP), walker.findFilesInPool(0));
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0}));
        CPPUNIT_ASSERT(walker.file_systems.empty());
        CPPUNIT_ASSERT_EQUAL(
            static_cast<size_t>(1), walker.getErrorList().size());
    }

    // The APFS container (one empty volume) is walked as before: its volume
    // is filtered and its file system opened, with no error.
    void apfs_container_walked_as_before()
    {
        PoolWalker walker;
        const ImgPtr img = open_image("apfs/container.img");
        attach(walker, img, "container");

        CPPUNIT_ASSERT_EQUAL_MESSAGE(errors_text(walker),
            static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT_EQUAL(TSK_POOL_TYPE_APFS, walker.pool_type);
        CPPUNIT_ASSERT(walker.volumes == std::vector<int>({0}));
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({0}));
    }

    // tsk-harness --auto over each Fixture image, for each visible volume
    // with a Manifest that lies on a physical volume with a metadata area in
    // that image: TskAuto walks the whole image and the file system it
    // finds in that volume matches the Manifest under the Strict rules.
    void harness_auto_walk_matches_each_manifest()
    {
        unsigned walked = 0;
        size_t known_seen = 0;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            pooltest::FixtureRecord rec;
            std::string error;
            const bool read = pooltest::read_fixture_record(
                pooltest::data_path("lvm/" + name + ".volumes"), rec, error);
            const std::string name_ = name + ": ";
            CPPUNIT_ASSERT_MESSAGE(name_ + error, read);
            for (const pooltest::FixturePv &pv : rec.pvs) {
                for (const pooltest::FixtureLv &lv : rec.lvs) {
                    if (!pv.has_mda || !lv.visible || !lv.openable ||
                        lv.manifest.empty() ||
                        pooltest::uses_another_pv(lv, pv.name)) {
                        continue;
                    }
                    std::ostringstream label;
                    label << name << "/" << pv.image << " " << lv.name
                          << " (pool volume " << lv.index + 1 << ")";
                    known_seen += expect_auto_walk(label.str(),
                        pooltest::data_path("lvm/" + pv.image), lv,
                        name + "-" + lv.name);
                    ++walked;
                }
            }
        }
        // single 2 (xfs, ext4), segments 1, spanning 1 on each image,
        // hidden 1, partition 1, nomda 1 (pv1 has no metadata area), wrapped
        // 1, stale 2.
        CPPUNIT_ASSERT_EQUAL(11u, walked);
        CPPUNIT_ASSERT_EQUAL(size_t(1), known_seen);
    }

    // tsk-harness --auto over StripedDisk (both physical volumes of the
    // fixture "striped" in two partitions of one disk): TskAuto opens the
    // volume group as one pool, and the file system of each striped volume
    // (two stripes of 64 KiB, of 4 KiB, and the volume mixing linear and
    // striped segments) matches its Manifest under the Strict rules.
    void harness_auto_walk_of_striped_volumes()
    {
        const pooltest::StripedDisk disk;
        pooltest::FixtureRecord rec;
        std::string error;
        CPPUNIT_ASSERT_MESSAGE(error,
            pooltest::read_fixture_record(
                pooltest::data_path("lvm/striped.volumes"), rec, error));
        CPPUNIT_ASSERT_EQUAL(size_t(3), rec.lvs.size());
        for (const pooltest::FixtureLv &lv : rec.lvs) {
            CPPUNIT_ASSERT_EQUAL(size_t(0),
                expect_auto_walk("striped disk " + lv.name, disk.path(), lv,
                    "striped-" + lv.name));
        }
    }

    // tsk-harness --list-pool-volumes (the VM's pool volume flags check,
    // #70) on StripedDisk: with both partitions as members every striped
    // volume is openable; with only the first (striped-pv1), each one needs
    // the missing member and is not. And on hidden: the hidden volumes, and
    // the thin pool and thin volume flagged as not openable.
    void harness_lists_pool_volumes()
    {
        const pooltest::StripedDisk disk;
        const struct {
            std::vector<unsigned> partitions;
            const char *list;
        } cases[] = {
            {{1, 2},
                "1\tstripe64k\tvisible\topenable\n"
                "2\tstripe4k\tvisible\topenable\n"
                "3\tmixed\tvisible\topenable\n"},
            {{2, 1},
                "1\tstripe64k\tvisible\topenable\n"
                "2\tstripe4k\tvisible\topenable\n"
                "3\tmixed\tvisible\topenable\n"},
            {{1},
                "1\tstripe64k\tvisible\tnot-openable\n"
                "2\tstripe4k\tvisible\tnot-openable\n"
                "3\tmixed\tvisible\tnot-openable\n"},
        };
        for (const auto &c : cases) {
            tskval::HarnessOptions opts;
            opts.images.push_back(disk.path());
            opts.partitions = c.partitions;
            opts.list_pool_volumes = true;
            std::ostringstream out;
            std::ostringstream err;
            CPPUNIT_ASSERT_EQUAL_MESSAGE(err.str(), int(tskval::HARNESS_OK),
                tskval::run_harness(opts, out, err));
            CPPUNIT_ASSERT_EQUAL(
                std::string(tskval::POOL_VOLUMES_HEADER) + "\n" + c.list,
                out.str());
        }

        tskval::HarnessOptions opts;
        opts.images.push_back(pooltest::data_path("lvm/hidden.img"));
        opts.list_pool_volumes = true;
        std::ostringstream out;
        std::ostringstream err;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(err.str(), int(tskval::HARNESS_OK),
            tskval::run_harness(opts, out, err));
        CPPUNIT_ASSERT_EQUAL(std::string(tskval::POOL_VOLUMES_HEADER) +
                "\n"
                "1\tdata\tvisible\topenable\n"
                "2\tpool\tvisible\tnot-openable\n"
                "3\tthin\tvisible\tnot-openable\n"
                "4\tlvol0_pmspare\thidden\topenable\n"
                "5\tpool_tmeta\thidden\topenable\n"
                "6\tpool_tdata\thidden\topenable\n",
            out.str());

        // No pool there: the !error Manifest of the other modes.
        tskval::HarnessOptions none;
        none.images.push_back(disk.path());
        none.list_pool_volumes = true;
        std::ostringstream none_out;
        CPPUNIT_ASSERT_EQUAL(int(tskval::HARNESS_INCOMPLETE),
            tskval::run_harness(none, none_out, err));
        CPPUNIT_ASSERT_MESSAGE(none_out.str(),
            none_out.str().find("!error\tpool-open\t") != std::string::npos);
    }

    // tsk-harness --auto for the thin pool of hidden: TskAuto cannot open
    // it, so the Manifest is !error auto-volume, naming TskAuto's error.
    void harness_auto_walk_of_a_volume_it_cannot_open()
    {
        tskval::Manifest walk;
        std::string err;
        const int rc = run_auto_harness(
            pooltest::data_path("lvm/hidden.img"), 2, walk, err);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(err, int(tskval::HARNESS_INCOMPLETE), rc);
        CPPUNIT_ASSERT(walk.has_error);
        CPPUNIT_ASSERT_EQUAL(std::string("auto-volume"), walk.error_code);
        CPPUNIT_ASSERT_MESSAGE(walk.error_detail,
            walk.error_detail.find("Block: 2") != std::string::npos);
    }

    // Two volume groups in four partitions of one disk (LvmDisk): each
    // group is one pool, at its first partition that holds metadata, with
    // both its physical volumes as members, so every volume is walked, the
    // one spanning both too, and each once. The partition of the member
    // without a metadata area is no error.
    void volume_groups_of_one_disk_are_each_walked_once()
    {
        const pooltest::LvmDisk disk;
        PoolWalker walker;
        const ImgPtr img = open_path(disk.path());
        attach(walker, img, "disk");

        const uint8_t rc = walker.findFilesInImg();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<uint8_t>(0), rc);
        CPPUNIT_ASSERT(walker.getErrorList().empty());
        const uint64_t spanning = pooltest::LvmDisk::offset(0);
        const uint64_t nomda = pooltest::LvmDisk::offset(3);
        CPPUNIT_ASSERT(
            walker.pool_offsets == std::vector<uint64_t>({spanning, nomda}));
        check_disk_volumes(walker, spanning, nomda);
    }

    // The subclass skips the first partition (filterVol): its volume group
    // is walked from its other member's partition instead, whole.
    void volume_group_whose_first_partition_is_skipped()
    {
        const pooltest::LvmDisk disk;
        PoolWalker walker;
        walker.skip_partition_at(pooltest::LvmDisk::offset(0) / 512);
        const ImgPtr img = open_path(disk.path());
        attach(walker, img, "disk");

        const uint8_t rc = walker.findFilesInImg();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<uint8_t>(0), rc);
        const uint64_t spanning = pooltest::LvmDisk::offset(2);
        const uint64_t nomda = pooltest::LvmDisk::offset(3);
        CPPUNIT_ASSERT(
            walker.pool_offsets == std::vector<uint64_t>({spanning, nomda}));
        check_disk_volumes(walker, spanning, nomda);
    }

    // A disk with a damaged physical volume (#71): what cannot be read is
    // registered as errors, and the walk goes on with the rest of the disk.
    void damaged_physical_volume_is_an_error_and_the_walk_goes_on()
    {
        using PoolVolume = PoolWalker::PoolVolume;
        const uint64_t spanning = pooltest::LvmDisk::offset(0);
        const uint64_t nomda = pooltest::LvmDisk::offset(3);
        // One byte of the metadata text changed: its checksum is wrong.
        const auto damage_text = [](std::string &pv) {
            pv[pooltest::MDA + pooltest::raw_location(pv).offset + 20] ^= 0x01;
        };
        {
            // The text of nomda-pv0, the only copy of its volume group's
            // metadata: neither of the group's partitions is a pool, and
            // none holds a file system. The other group is walked whole.
            const pooltest::LvmDisk disk(
                [&damage_text](unsigned n, std::string &pv) {
                    if (n == 3) {
                        damage_text(pv);
                    }
                });
            PoolWalker walker;
            const ImgPtr img = open_path(disk.path());
            attach(walker, img, "damaged metadata");
            CPPUNIT_ASSERT_EQUAL(
                static_cast<uint8_t>(1), walker.findFilesInImg());
            const std::vector<TskAuto::error_record> errors =
                walker.getErrorList();
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                errors_text(walker), size_t(2), errors.size());
            for (const TskAuto::error_record &rec : errors) {
                CPPUNIT_ASSERT_EQUAL(int(TSK_ERR_FS_UNKTYPE), rec.code);
            }
            CPPUNIT_ASSERT(
                walker.pool_offsets == std::vector<uint64_t>({spanning}));
            CPPUNIT_ASSERT(walker.pool_file_systems ==
                std::vector<PoolVolume>(
                    {{spanning, 0}, {spanning, 1}, {spanning, 2}}));
            CPPUNIT_ASSERT(walker.pool_paths[PoolVolume(spanning, 1)] ==
                manifest_paths("lvm/spanning-span.manifest"));
        }
        {
            // The label of spanning-pv1 (the first partition): it is no
            // physical volume, and holds no file system. Its group is
            // walked from the other member: the volume on that one is
            // read, the two that need the damaged one are an error each.
            // The other group is walked whole.
            const pooltest::LvmDisk disk([](unsigned n, std::string &pv) {
                if (n == 0) {
                    pv[pooltest::LABEL + 70] ^= 0x01;
                }
            });
            PoolWalker walker;
            const ImgPtr img = open_path(disk.path());
            attach(walker, img, "damaged label");
            CPPUNIT_ASSERT_EQUAL(
                static_cast<uint8_t>(1), walker.findFilesInImg());
            const std::vector<TskAuto::error_record> errors =
                walker.getErrorList();
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                errors_text(walker), size_t(3), errors.size());
            CPPUNIT_ASSERT_EQUAL(int(TSK_ERR_FS_UNKTYPE), errors[0].code);
            check_error(errors[1], TSK_ERR_POOL_GENPOOL, "Block: 2");
            check_error(errors[2], TSK_ERR_POOL_GENPOOL, "Block: 3");
            const uint64_t other = pooltest::LvmDisk::offset(2);
            CPPUNIT_ASSERT(
                walker.pool_offsets == std::vector<uint64_t>({other, nomda}));
            CPPUNIT_ASSERT(walker.pool_file_systems ==
                std::vector<PoolVolume>({{other, 0}, {nomda, 0}, {nomda, 1}}));
            CPPUNIT_ASSERT(walker.pool_paths[PoolVolume(other, 0)] ==
                manifest_paths("lvm/spanning-onpv0.manifest"));
            CPPUNIT_ASSERT(walker.pool_paths[PoolVolume(nomda, 1)] ==
                manifest_paths("lvm/nomda-onpv1.manifest"));
        }
        {
            // The text of spanning-pv1, its label whole: a member like one
            // without a metadata area. Nothing is lost.
            const pooltest::LvmDisk disk(
                [&damage_text](unsigned n, std::string &pv) {
                    if (n == 0) {
                        damage_text(pv);
                    }
                });
            PoolWalker walker;
            const ImgPtr img = open_path(disk.path());
            attach(walker, img, "damaged copy");
            const uint8_t rc = walker.findFilesInImg();
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                errors_text(walker), static_cast<uint8_t>(0), rc);
            // The group is found from the member that has the metadata.
            const uint64_t other = pooltest::LvmDisk::offset(2);
            CPPUNIT_ASSERT(
                walker.pool_offsets == std::vector<uint64_t>({other, nomda}));
            check_disk_volumes(walker, other, nomda);
        }
    }

    // A second walk of the same open image walks every volume group again,
    // each once.
    void volume_groups_are_walked_again_by_a_second_walk()
    {
        const pooltest::LvmDisk disk;
        PoolWalker walker;
        const ImgPtr img = open_path(disk.path());
        attach(walker, img, "disk");
        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(0), walker.findFilesInImg());
        const uint64_t spanning = pooltest::LvmDisk::offset(0);
        const uint64_t nomda = pooltest::LvmDisk::offset(3);
        CPPUNIT_ASSERT(walker.pool_offsets ==
            std::vector<uint64_t>({spanning, nomda, spanning, nomda}));
        CPPUNIT_ASSERT_EQUAL(size_t(10), walker.pool_file_systems.size());
    }

    // A subclass that skips every pool (filterPool) is asked about a volume
    // group from each of its partitions that hold metadata: nothing records
    // a group that was not walked.
    void skipped_volume_group_is_offered_from_each_member()
    {
        const pooltest::LvmDisk disk;
        PoolWalker walker(TSK_FILTER_SKIP);
        const ImgPtr img = open_path(disk.path());
        attach(walker, img, "disk");

        const uint8_t rc = walker.findFilesInImg();
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            errors_text(walker), static_cast<uint8_t>(0), rc);
        CPPUNIT_ASSERT(walker.pool_offsets ==
            std::vector<uint64_t>({pooltest::LvmDisk::offset(0),
                pooltest::LvmDisk::offset(2), pooltest::LvmDisk::offset(3)}));
        CPPUNIT_ASSERT(walker.volumes.empty());
        CPPUNIT_ASSERT(walker.file_systems.empty());
    }

    // findFilesInPool at one partition, called directly, has no volume
    // system to look for the other members in: the pool of that physical
    // volume alone, as before #69.
    void find_files_in_pool_opens_one_member()
    {
        const pooltest::LvmDisk disk;
        PoolWalker walker;
        const ImgPtr img = open_path(disk.path());
        attach(walker, img, "disk");

        const TSK_OFF_T start =
            static_cast<TSK_OFF_T>(pooltest::LvmDisk::offset(0));
        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(TSK_OK),
            walker.findFilesInPool(start, TSK_POOL_TYPE_LVM));
        // spanning-pv1 alone: onpv1 only.
        CPPUNIT_ASSERT(walker.file_systems == std::vector<int>({2}));
        CPPUNIT_ASSERT_EQUAL(size_t(2), walker.getErrorList().size());
    }

    void skipped_pool()
    {
        for (const char *const name :
            {"lvm/single.img", "apfs/container.img"}) {
            PoolWalker walker(TSK_FILTER_SKIP);
            const ImgPtr img = open_image(name);
            attach(walker, img, name);

            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                name, static_cast<uint8_t>(TSK_OK), walker.findFilesInPool(0));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, 1u, walker.pools);
            CPPUNIT_ASSERT_MESSAGE(name, walker.volumes.empty());
            CPPUNIT_ASSERT_MESSAGE(name, walker.getErrorList().empty());
        }
    }

    void stop_at_the_pool()
    {
        for (const char *const name :
            {"lvm/single.img", "apfs/container.img"}) {
            PoolWalker walker(TSK_FILTER_STOP);
            const ImgPtr img = open_image(name);
            attach(walker, img, name);

            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, static_cast<uint8_t>(TSK_STOP),
                walker.findFilesInPool(0));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, 1u, walker.pools);
            CPPUNIT_ASSERT_MESSAGE(name, walker.volumes.empty());
            CPPUNIT_ASSERT_MESSAGE(name, walker.getErrorList().empty());
        }
    }

    // TskAuto's own filterPool and filterPoolVol let the walk go on: a
    // subclass that overrides neither gets the file systems of both volumes
    // of single, as it gets a partition's.
    void default_filters_walk_an_lvm_pool()
    {
        DefaultWalker walker;
        const ImgPtr img = open_image("lvm/single.img");
        CPPUNIT_ASSERT(img != nullptr);
        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(0), walker.openImageHandle(img.get()));

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT_EQUAL(size_t(2), walker.paths.size());
        CPPUNIT_ASSERT(walker.paths[0] == manifest_paths("xfs/v5.manifest"));
        CPPUNIT_ASSERT(
            walker.paths[1] == manifest_paths("lvm/single-ext4.manifest"));
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // The same through a volume system (the GPT partition of partition).
    void default_filters_walk_an_lvm_pool_in_a_partition()
    {
        DefaultWalker walker;
        const ImgPtr img = open_image("lvm/partition.img");
        CPPUNIT_ASSERT(img != nullptr);
        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(0), walker.openImageHandle(img.get()));

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT_EQUAL(size_t(1), walker.paths.size());
        CPPUNIT_ASSERT(
            walker.paths[0] == manifest_paths("lvm/partition-inpart.manifest"));
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // And for APFS: the container's volume is opened.
    void default_filters_walk_an_apfs_container()
    {
        DefaultWalker walker;
        const ImgPtr img = open_image("apfs/container.img");
        CPPUNIT_ASSERT(img != nullptr);
        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(0), walker.openImageHandle(img.get()));

        CPPUNIT_ASSERT_EQUAL(static_cast<uint8_t>(0), walker.findFilesInImg());
        CPPUNIT_ASSERT(
            walker.types == std::vector<TSK_FS_TYPE_ENUM>({TSK_FS_TYPE_APFS}));
        CPPUNIT_ASSERT(walker.getErrorList().empty());
    }

    // The answers themselves (the arguments are not read).
    void default_pool_filters_answer_cont()
    {
        DefaultWalker walker;
        CPPUNIT_ASSERT_EQUAL(TSK_FILTER_CONT, walker.filterPool(nullptr));
        CPPUNIT_ASSERT_EQUAL(TSK_FILTER_CONT, walker.filterPoolVol(nullptr));
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(AutoPoolTest);
