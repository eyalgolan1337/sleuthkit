/*
 * TskFsLocation and TskFsHandle (#88): file systems that a TskAuto walk
 * finds (in LVM pool volumes, partitions, a whole disk), captured in
 * filterFs or processFile and opened again after the walk, compared with
 * the Manifests of the LVM Fixture images; the offset form against
 * TskFsInfo::open; a volume number that names another volume by then; the
 * file systems fromFs refuses; and the holder's moves and reopens, whose
 * closes valgrind on test_pool checks.
 */
#include "changed_image.h"
#include "compare.h"
#include "harness.h"
#include "lvm_patch.h"
#include "manifest.h"
#include "pool_test_data.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using pooltest::ImgPtr;
using pooltest::open_path;

// Takes the location of every file system the walk reaches, in filterFs
// (and then skips its files) or at the first file processFile gets of it.
// fromFs's failures are kept as their TSK error codes.
class Capturer : public TskAuto {
  public:
    explicit Capturer(bool in_process_file = false)
        : m_in_process_file(in_process_file)
    {}

    uint8_t handleError() override
    {
        return 0;
    }

    TSK_FILTER_ENUM
    filterFs(TSK_FS_INFO *fs) override
    {
        if (m_in_process_file) {
            m_take_next = true;
            return TSK_FILTER_CONT;
        }
        take(fs);
        return TSK_FILTER_SKIP;
    }

    TSK_RETVAL_ENUM
    processFile(TSK_FS_FILE *file, const char *) override
    {
        if (m_take_next) {
            m_take_next = false;
            take(file->fs_info);
        }
        return TSK_OK;
    }

    std::vector<TskFsLocation> locations;
    std::vector<uint32_t> failures;

  private:
    void take(const TSK_FS_INFO *fs)
    {
        TskFsLocation loc;
        if (TskFsLocation::fromFs(fs, loc) == 0) {
            locations.push_back(loc);
        }
        else {
            failures.push_back(pooltest::last_errno());
        }
    }

    bool m_in_process_file;
    bool m_take_next = false;
};

// The locations of the file systems a walk of the whole image finds.
std::vector<TskFsLocation>
capture(TSK_IMG_INFO *img, bool in_process_file = false)
{
    Capturer walker(in_process_file);
    CPPUNIT_ASSERT_EQUAL(uint8_t(0), walker.openImageHandle(img));
    walker.findFilesInImg();
    CPPUNIT_ASSERT_MESSAGE("fromFs failed", walker.failures.empty());
    return walker.locations;
}

// The differences from a Manifest that a walk tolerates, as in
// auto_pool_test.cpp: the XFS Fixture image v5's crtime of 0 (#50).
const char KNOWN_FAILURES[] =
    "unit single-xfs /times/epoch crtime crtime 0 reads as none (#50)\n";

// Compares the open file system of `handle`, walked through TskFsInfo
// (tskval::write_fs_manifest), with a Manifest in the test data directory
// under the Strict rules (Known failures: KNOWN_FAILURES, partition
// `partition`).
void expect_walk(const tskval::Manifest &walk, const std::string &manifest,
    const std::string &partition);

void
expect_manifest(TskFsHandle &handle, const std::string &manifest,
    const std::string &partition)
{
    std::stringstream out;
    std::ostringstream err;
    const int rc = tskval::write_fs_manifest(handle.fs(), out, err);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(
        manifest + "\n" + err.str(), int(tskval::HARNESS_OK), rc);
    tskval::Manifest walk;
    std::string error;
    CPPUNIT_ASSERT_MESSAGE(error, tskval::read_manifest(out, walk, error));
    expect_walk(walk, manifest, partition);
}

// Compares a walk's Manifest with one in the test data directory, as
// expect_manifest does.
void
expect_walk(const tskval::Manifest &walk, const std::string &manifest,
    const std::string &partition)
{
    std::string error;
    tskval::Manifest expected;
    std::ifstream in(pooltest::data_path(manifest));
    CPPUNIT_ASSERT_MESSAGE(
        manifest + ": " + error, tskval::read_manifest(in, expected, error));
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
    CPPUNIT_ASSERT_MESSAGE(manifest + "\n" + report.str(),
        result.verdict() == tskval::Verdict::Pass);
}

// Runs the harness's reopen mode on a whole image for one pool volume.
int
run_reopen_harness(const std::string &image, uint64_t volume,
    tskval::Manifest &walk, std::string &err_text)
{
    tskval::HarnessOptions opts;
    opts.images.push_back(image);
    opts.auto_walk = true;
    opts.reopen = true;
    opts.pool_volume = volume;
    std::stringstream out;
    std::ostringstream err;
    const int rc = tskval::run_harness(opts, out, err);
    err_text = err.str();
    std::string error;
    CPPUNIT_ASSERT_MESSAGE(
        image + ": " + error, tskval::read_manifest(out, walk, error));
    return rc;
}

// Opens a location on the image and compares it with a Manifest.
void
expect_reopens(TSK_IMG_INFO *img, const TskFsLocation &loc,
    const std::string &manifest, const std::string &partition = "")
{
    TskFsHandle handle;
    CPPUNIT_ASSERT_EQUAL_MESSAGE(manifest, uint8_t(0), handle.open(img, loc));
    CPPUNIT_ASSERT_EQUAL(loc.getFsType(), handle.fs().getFsType());
    expect_manifest(handle, manifest, partition);
}

// The identifier of a logical volume in a fixture's metadata text: the
// first `id = "..."` after the line "<name> {".
std::string
lv_id(const std::string &image_path, const std::string &name)
{
    const std::string text =
        pooltest::metadata_text(pooltest::read_file(image_path));
    const size_t section = text.find("\n" + name + " {\n");
    CPPUNIT_ASSERT_MESSAGE(name, section != std::string::npos);
    const size_t start = text.find("id = \"", section) + 6;
    return text.substr(start, text.find('"', start) - start);
}

void
check_pool_location(const TskFsLocation &loc, TSK_DADDR_T volume,
    const std::string &name, const std::vector<TSK_OFF_T> &members,
    TSK_FS_TYPE_ENUM type)
{
    CPPUNIT_ASSERT_MESSAGE(name, loc.isPoolVolume());
    CPPUNIT_ASSERT_EQUAL_MESSAGE(name, volume, loc.getVolumeNumber());
    CPPUNIT_ASSERT_EQUAL(name, loc.getVolumeName());
    CPPUNIT_ASSERT_MESSAGE(name, loc.getMemberOffsets() == members);
    // The file system starts at the pool's offset: the first member's.
    CPPUNIT_ASSERT_EQUAL_MESSAGE(name, members.at(0), loc.getOffset());
    CPPUNIT_ASSERT_EQUAL_MESSAGE(name, type, loc.getFsType());
}

// The bytes of a pool volume of a Fixture image: the ext4 volume (2) of
// "single", for example.
std::string
volume_content(const std::string &image, TSK_DADDR_T volume)
{
    const ImgPtr img = open_path(pooltest::data_path(image));
    const pooltest::PoolPtr pool(
        tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
    CPPUNIT_ASSERT_MESSAGE(image, pool != nullptr);
    const ImgPtr vol(pool->get_img_info(pool.get(), volume));
    CPPUNIT_ASSERT_MESSAGE(image, vol != nullptr);
    std::string content(
        static_cast<size_t>(vol->size - TSK_OFF_T(pool->img_offset)), '\0');
    CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(content.size()),
        tsk_img_read(vol.get(), TSK_OFF_T(pool->img_offset), &content[0],
            content.size()));
    return content;
}

// A disk with a DOS partition table and one partition at 1 MiB holding a
// plain file system, no LVM: the ext4 file system of "single"'s volume
// "ext4" (Manifest single-ext4.manifest). In the test data directory until
// the test ends.
class PlainDisk {
  public:
    static TSK_OFF_T offset()
    {
        return 1 << 20;
    }

    PlainDisk()
        : image_("plain-disk.img",
              pooltest::dos_disk_of(
                  {{volume_content("lvm/single.img", 2), offset()}}))
    {}

    const std::string &path() const
    {
        return image_.path();
    }

  private:
    pooltest::ChangedImage image_;
};

// The metadata text without the section "<name> { ... }" (a logical
// volume's), braces matched.
std::string
without_section(const std::string &text, const std::string &name)
{
    const size_t start = text.find("\n" + name + " {\n");
    CPPUNIT_ASSERT_MESSAGE(name, start != std::string::npos);
    size_t at = text.find('{', start);
    unsigned depth = 0;
    for (; at < text.size(); ++at) {
        if (text[at] == '{') {
            ++depth;
        }
        else if (text[at] == '}' && --depth == 0) {
            break;
        }
    }
    CPPUNIT_ASSERT_MESSAGE(name, at < text.size());
    return text.substr(0, start + 1) + text.substr(at + 2);
}

// Takes the locations of "single"'s volumes, changes a copy's metadata
// text with `change`, and opens the location of volume `volume` on the
// copy: TSK_ERR_POOL_GENPOOL, second string "Block: N", nothing open.
void
expect_stale(TSK_DADDR_T volume,
    const std::function<std::string(const std::string &)> &change)
{
    const std::string path = pooltest::data_path("lvm/single.img");
    const ImgPtr img = open_path(path);
    const std::vector<TskFsLocation> locs = capture(img.get());
    CPPUNIT_ASSERT_EQUAL(size_t(2), locs.size());
    const TskFsLocation &loc = locs.at(volume - 1);
    CPPUNIT_ASSERT_EQUAL(volume, loc.getVolumeNumber());

    std::string content = pooltest::read_file(path);
    pooltest::set_metadata_text(
        content, change(pooltest::metadata_text(content)));
    const pooltest::ChangedImage changed("single.img", content);
    const ImgPtr changed_img = open_path(changed.path());
    // The copy still opens as a pool.
    const pooltest::PoolPtr pool(
        tsk_pool_open_img_sing(changed_img.get(), 0, TSK_POOL_TYPE_LVM));
    CPPUNIT_ASSERT(pool != nullptr);

    TskFsHandle handle;
    CPPUNIT_ASSERT_EQUAL(uint8_t(1), handle.open(changed_img.get(), loc));
    CPPUNIT_ASSERT_EQUAL(
        uint32_t(TSK_ERR_POOL_GENPOOL), pooltest::last_errno());
    CPPUNIT_ASSERT_EQUAL("Block: " + std::to_string(volume),
        std::string(tsk_error_get_errstr2()));
    CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_ENUM(0), handle.fs().getFsType());
    // The unchanged image still has it.
    CPPUNIT_ASSERT_EQUAL(uint8_t(0), handle.open(img.get(), loc));
}

// An image opened with tsk_img_open_external, as an application with its
// own reader does: its callbacks read a raw image of TSK's.
struct ExternalImage {
    TSK_IMG_INFO info; // first: TSK's pointer is a pointer to this struct
    TSK_IMG_INFO *raw;
};

ssize_t
external_read(TSK_IMG_INFO *img, TSK_OFF_T off, char *buf, size_t len)
{
    return tsk_img_read(
        reinterpret_cast<ExternalImage *>(img)->raw, off, buf, len);
}

void
external_close(TSK_IMG_INFO *img)
{
    ExternalImage *const ext = reinterpret_cast<ExternalImage *>(img);
    tsk_img_close(ext->raw);
    delete ext;
}

void
external_stat(TSK_IMG_INFO *, FILE *)
{}

ImgPtr
open_external(const std::string &path)
{
    ImgPtr raw = open_path(path);
    ExternalImage *const ext = new ExternalImage();
    ext->raw = raw.release();
    ImgPtr img(tsk_img_open_external(ext, ext->raw->size, ext->raw->sector_size,
        external_read, external_close, external_stat));
    CPPUNIT_ASSERT_MESSAGE(path, img != nullptr);
    CPPUNIT_ASSERT_EQUAL(TSK_IMG_TYPE_EXTERNAL, img->itype);
    return img;
}

// A pool volume's location made again from its accessors' values alone.
TskFsLocation
rebuilt(const TskFsLocation &loc)
{
    TskFsLocation out;
    CPPUNIT_ASSERT_EQUAL(uint8_t(0),
        TskFsLocation::fromPoolVolume(loc.getMemberOffsets(),
            loc.getVolumeNumber(), loc.getVolumeName(), loc.getVolumeId(),
            loc.getFsType(), out));
    return out;
}

} // namespace

class FsLocationTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(FsLocationTest);
    CPPUNIT_TEST(volumes_of_a_whole_disk_reopen_after_the_walk);
    CPPUNIT_TEST(captured_in_process_file);
    CPPUNIT_TEST(physical_volume_in_a_partition);
    CPPUNIT_TEST(volume_groups_of_several_members);
    CPPUNIT_TEST(striped_volumes);
    CPPUNIT_TEST(file_system_in_a_partition);
    CPPUNIT_TEST(file_system_on_a_whole_disk);
    CPPUNIT_TEST(offset_form_opens_as_tsk_fs_info);
    CPPUNIT_TEST(volume_number_now_names_a_volume_of_another_name);
    CPPUNIT_TEST(volume_number_now_names_a_volume_of_another_id);
    CPPUNIT_TEST(volume_number_now_names_no_volume);
    CPPUNIT_TEST(file_system_that_no_longer_opens);
    CPPUNIT_TEST(from_fs_refuses_null);
    CPPUNIT_TEST(from_fs_refuses_an_apfs_volume);
    CPPUNIT_TEST(rebuilt_locations_open_on_an_image_opened_again);
    CPPUNIT_TEST(rebuilt_location_of_another_volume);
    CPPUNIT_TEST(from_pool_volume_refuses_no_members_and_volume_0);
    CPPUNIT_TEST(handle_moves_and_reopens);
    CPPUNIT_TEST(harness_reopen_matches_each_manifest);
    CPPUNIT_TEST(harness_reopen_of_a_volume_it_cannot_open);
    CPPUNIT_TEST_SUITE_END();

  public:
    // The fixture "single": a physical volume on a whole disk, an XFS and
    // an ext4 volume. Both are captured in filterFs and open again, with
    // the content of their Manifests, after the walk has closed its pool.
    void volumes_of_a_whole_disk_reopen_after_the_walk()
    {
        const std::string path = pooltest::data_path("lvm/single.img");
        const ImgPtr img = open_path(path);
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(2), locs.size());
        check_pool_location(locs[0], 1, "xfs", {0}, TSK_FS_TYPE_XFS);
        check_pool_location(locs[1], 2, "ext4", {0}, TSK_FS_TYPE_EXT4);
        CPPUNIT_ASSERT_EQUAL(lv_id(path, "xfs"), locs[0].getVolumeId());
        CPPUNIT_ASSERT_EQUAL(lv_id(path, "ext4"), locs[1].getVolumeId());
        expect_reopens(
            img.get(), locs[0], "lvm/../xfs/v5.manifest", "single-xfs");
        expect_reopens(img.get(), locs[1], "lvm/single-ext4.manifest");
    }

    // The same locations, taken from the TSK_FS_INFO of the first file
    // processFile gets of each file system.
    void captured_in_process_file()
    {
        const std::string path = pooltest::data_path("lvm/single.img");
        const ImgPtr img = open_path(path);
        const std::vector<TskFsLocation> locs = capture(img.get(), true);
        CPPUNIT_ASSERT_EQUAL(size_t(2), locs.size());
        check_pool_location(locs[0], 1, "xfs", {0}, TSK_FS_TYPE_XFS);
        check_pool_location(locs[1], 2, "ext4", {0}, TSK_FS_TYPE_EXT4);
        expect_reopens(img.get(), locs[1], "lvm/single-ext4.manifest");
    }

    // The fixture "partition": a physical volume in a GPT partition at
    // 2 MiB, a non-zero pool offset.
    void physical_volume_in_a_partition()
    {
        const ImgPtr img = open_path(pooltest::data_path("lvm/partition.img"));
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(1), locs.size());
        check_pool_location(locs[0], 1, "inpart", {2 << 20}, TSK_FS_TYPE_EXT4);
        expect_reopens(img.get(), locs[0], "lvm/partition-inpart.manifest");
    }

    // LvmDisk (changed_image.h): two volume groups of two members each in
    // four partitions. Each group's members are recorded in the order
    // TskAuto put them together, the partition it was found at first:
    // spanning at its pv1 (1 MiB) then pv0 (27 MiB); nomda at its pv0
    // (44 MiB, the member with metadata) then pv1 (18 MiB). The volume
    // "span" lies on both members.
    void volume_groups_of_several_members()
    {
        const pooltest::LvmDisk disk;
        const ImgPtr img = open_path(disk.path());
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(5), locs.size());
        const std::vector<TSK_OFF_T> spanning = {1 << 20, TSK_OFF_T(27) << 20};
        const std::vector<TSK_OFF_T> nomda = {
            TSK_OFF_T(44) << 20, TSK_OFF_T(18) << 20};
        const struct {
            TSK_DADDR_T volume;
            const char *name;
            const std::vector<TSK_OFF_T> &members;
            const char *manifest;
        } expected[] = {
            {1, "onpv0", spanning, "lvm/spanning-onpv0.manifest"},
            {2, "span", spanning, "lvm/spanning-span.manifest"},
            {3, "onpv1", spanning, "lvm/spanning-onpv1.manifest"},
            {1, "onpv0", nomda, "lvm/nomda-onpv0.manifest"},
            {2, "onpv1", nomda, "lvm/nomda-onpv1.manifest"},
        };
        for (size_t i = 0; i < locs.size(); ++i) {
            check_pool_location(locs[i], expected[i].volume, expected[i].name,
                expected[i].members, TSK_FS_TYPE_EXT4);
            expect_reopens(img.get(), locs[i], expected[i].manifest);
        }
    }

    // StripedDisk: the fixture "striped" in two partitions, pv1 first. Two
    // striped volumes and one whose striped segment lies between linear
    // ones.
    void striped_volumes()
    {
        const pooltest::StripedDisk disk;
        const ImgPtr img = open_path(disk.path());
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(3), locs.size());
        const std::vector<TSK_OFF_T> members = {1 << 20, TSK_OFF_T(23) << 20};
        const char *const names[] = {"stripe64k", "stripe4k", "mixed"};
        for (size_t i = 0; i < locs.size(); ++i) {
            check_pool_location(
                locs[i], i + 1, names[i], members, TSK_FS_TYPE_EXT4);
            expect_reopens(img.get(), locs[i],
                std::string("lvm/striped-") + names[i] + ".manifest");
        }
    }

    // A file system in a plain partition: not a pool volume, its offset
    // and type, opened there again.
    void file_system_in_a_partition()
    {
        const PlainDisk disk;
        const ImgPtr img = open_path(disk.path());
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(1), locs.size());
        const TskFsLocation &loc = locs[0];
        CPPUNIT_ASSERT(!loc.isPoolVolume());
        CPPUNIT_ASSERT_EQUAL(PlainDisk::offset(), loc.getOffset());
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_EXT4, loc.getFsType());
        CPPUNIT_ASSERT(loc.getMemberOffsets().empty());
        CPPUNIT_ASSERT_EQUAL(TSK_DADDR_T(0), loc.getVolumeNumber());
        CPPUNIT_ASSERT(loc.getVolumeName().empty());
        CPPUNIT_ASSERT(loc.getVolumeId().empty());
        expect_reopens(img.get(), loc, "lvm/single-ext4.manifest");
    }

    // A file system on a whole disk (no volume system, no LVM): offset 0.
    void file_system_on_a_whole_disk()
    {
        const pooltest::ChangedImage disk(
            "whole-ext4.img", volume_content("lvm/single.img", 2));
        const ImgPtr img = open_path(disk.path());
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(1), locs.size());
        CPPUNIT_ASSERT(!locs[0].isPoolVolume());
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(0), locs[0].getOffset());
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_EXT4, locs[0].getFsType());
        expect_reopens(img.get(), locs[0], "lvm/single-ext4.manifest");
    }

    // TskFsHandle::open(img, offset, type) gives what TskFsInfo::open gives
    // on the same image: the same file system where there is one, the same
    // error where there is none (the partition table at offset 0), and
    // tsk_fs_open_img's error for no image.
    void offset_form_opens_as_tsk_fs_info()
    {
        const PlainDisk disk;
        const ImgPtr img = open_path(disk.path());
        TskImgInfo wrapped;
        CPPUNIT_ASSERT_EQUAL(
            uint8_t(0), wrapped.open(disk.path().c_str(), TSK_IMG_TYPE_RAW, 0));
        const TSK_FS_TYPE_ENUM types[] = {TSK_FS_TYPE_DETECT, TSK_FS_TYPE_EXT4};
        for (const TSK_FS_TYPE_ENUM type : types) {
            TskFsInfo expected;
            CPPUNIT_ASSERT_EQUAL(
                uint8_t(0), expected.open(&wrapped, PlainDisk::offset(), type));
            TskFsHandle handle;
            CPPUNIT_ASSERT_EQUAL(
                uint8_t(0), handle.open(img.get(), PlainDisk::offset(), type));
            CPPUNIT_ASSERT_EQUAL(expected.getFsType(), handle.fs().getFsType());
            CPPUNIT_ASSERT_EQUAL(expected.getOffset(), handle.fs().getOffset());
            CPPUNIT_ASSERT_EQUAL(
                expected.getBlockCount(), handle.fs().getBlockCount());
            CPPUNIT_ASSERT_EQUAL(
                expected.getRootINum(), handle.fs().getRootINum());
            expect_manifest(handle, "lvm/single-ext4.manifest", "");
        }

        TskFsInfo expected;
        CPPUNIT_ASSERT_EQUAL(
            uint8_t(1), expected.open(&wrapped, 0, TSK_FS_TYPE_DETECT));
        const uint32_t expected_errno = pooltest::last_errno();
        CPPUNIT_ASSERT(expected_errno != 0);
        TskFsHandle handle;
        CPPUNIT_ASSERT_EQUAL(
            uint8_t(1), handle.open(img.get(), 0, TSK_FS_TYPE_DETECT));
        CPPUNIT_ASSERT_EQUAL(expected_errno, pooltest::last_errno());

        CPPUNIT_ASSERT(
            tsk_fs_open_img(nullptr, 0, TSK_FS_TYPE_DETECT) == nullptr);
        const uint32_t null_errno = pooltest::last_errno();
        CPPUNIT_ASSERT_EQUAL(
            uint8_t(1), handle.open(nullptr, 0, TSK_FS_TYPE_DETECT));
        CPPUNIT_ASSERT_EQUAL(null_errno, pooltest::last_errno());
        CPPUNIT_ASSERT_EQUAL(uint32_t(TSK_ERR_FS_ARG), null_errno);
    }

    // A volume that was renamed since the location was taken (a changed
    // copy of "single" whose volume 1 is "xfz"): its number names another
    // volume, which open() does not open.
    void volume_number_now_names_a_volume_of_another_name()
    {
        expect_stale(1, [](const std::string &text) {
            return pooltest::replaced(text, "\nxfs {\n", "\nxfz {\n");
        });
    }

    // The same with the name kept and another identifier.
    void volume_number_now_names_a_volume_of_another_id()
    {
        const std::string id =
            lv_id(pooltest::data_path("lvm/single.img"), "ext4");
        expect_stale(2, [&id](const std::string &text) {
            std::string other = id;
            other[0] = other[0] == 'A' ? 'B' : 'A';
            return pooltest::replaced(text, id, other);
        });
    }

    // Volume 2 removed since: its number names no volume.
    void volume_number_now_names_no_volume()
    {
        expect_stale(2, [](const std::string &text) {
            return without_section(text, "ext4");
        });
    }

    // The volume is the same, but its file system no longer opens as the
    // recorded type (its XFS superblock's magic cleared): open() fails with
    // the error the file system open gives, and leaves nothing open.
    void file_system_that_no_longer_opens()
    {
        const std::string path = pooltest::data_path("lvm/single.img");
        const ImgPtr img = open_path(path);
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(2), locs.size());

        std::string content = pooltest::read_file(path);
        const size_t magic = content.find("XFSB", pooltest::MDA_SIZE);
        CPPUNIT_ASSERT(magic != std::string::npos);
        content.replace(magic, 4, 4, '\0');
        const pooltest::ChangedImage changed("single.img", content);
        const ImgPtr changed_img = open_path(changed.path());

        // What the C API says of that volume.
        const pooltest::PoolPtr pool(
            tsk_pool_open_img_sing(changed_img.get(), 0, TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT(pool != nullptr);
        const ImgPtr vol(pool->get_img_info(pool.get(), 1));
        CPPUNIT_ASSERT(vol != nullptr);
        CPPUNIT_ASSERT(
            tsk_fs_open_img(vol.get(), 0, TSK_FS_TYPE_XFS) == nullptr);
        const uint32_t expected = pooltest::last_errno();
        CPPUNIT_ASSERT(expected != 0);

        TskFsHandle handle;
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), handle.open(img.get(), locs[0]));
        CPPUNIT_ASSERT_EQUAL(
            uint8_t(1), handle.open(changed_img.get(), locs[0]));
        CPPUNIT_ASSERT_EQUAL(expected, pooltest::last_errno());
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_ENUM(0), handle.fs().getFsType());
        // The other volume still opens on the changed copy.
        expect_reopens(changed_img.get(), locs[1], "lvm/single-ext4.manifest");
    }

    void from_fs_refuses_null()
    {
        TskFsLocation loc;
        CPPUNIT_ASSERT(TskFsLocation::fromFs(nullptr, loc) == 1);
        CPPUNIT_ASSERT_EQUAL(uint32_t(TSK_ERR_FS_ARG), pooltest::last_errno());
        CPPUNIT_ASSERT(!loc.isPoolVolume());
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(0), loc.getOffset());
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_DETECT, loc.getFsType());
    }

    // A file system in an APFS container's volume: not an LVM pool.
    void from_fs_refuses_an_apfs_volume()
    {
        const ImgPtr img = open_path(pooltest::data_path("apfs/container.img"));
        Capturer walker;
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), walker.openImageHandle(img.get()));
        walker.findFilesInImg();
        CPPUNIT_ASSERT(walker.locations.empty());
        CPPUNIT_ASSERT(!walker.failures.empty());
        for (const uint32_t code : walker.failures) {
            CPPUNIT_ASSERT_EQUAL(uint32_t(TSK_ERR_POOL_UNSUPTYPE), code);
        }
    }

    // What an application that saves locations does: takes them in a walk,
    // closes the image, makes them again from the saved values and opens
    // them on the image opened anew, with tsk_img_open_external and with
    // TSK's own open. LvmDisk's groups have two members each, in an order
    // that is not the disk's for one of them.
    void rebuilt_locations_open_on_an_image_opened_again()
    {
        const pooltest::LvmDisk disk;
        std::vector<TskFsLocation> saved;
        {
            const ImgPtr img = open_external(disk.path());
            for (const TskFsLocation &loc : capture(img.get())) {
                saved.push_back(rebuilt(loc));
            }
        }
        const char *const manifests[] = {"lvm/spanning-onpv0.manifest",
            "lvm/spanning-span.manifest", "lvm/spanning-onpv1.manifest",
            "lvm/nomda-onpv0.manifest", "lvm/nomda-onpv1.manifest"};
        CPPUNIT_ASSERT_EQUAL(size_t(5), saved.size());
        check_pool_location(saved[3], 1, "onpv0",
            {TSK_OFF_T(44) << 20, TSK_OFF_T(18) << 20}, TSK_FS_TYPE_EXT4);
        const ImgPtr external = open_external(disk.path());
        const ImgPtr raw = open_path(disk.path());
        for (size_t i = 0; i < saved.size(); ++i) {
            expect_reopens(external.get(), saved[i], manifests[i]);
            expect_reopens(raw.get(), saved[i], manifests[i]);
        }
    }

    // A rebuilt location is checked like a captured one: volume 1's number
    // with volume 2's name and identifier does not open.
    void rebuilt_location_of_another_volume()
    {
        const ImgPtr img = open_path(pooltest::data_path("lvm/single.img"));
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(2), locs.size());
        TskFsLocation wrong;
        CPPUNIT_ASSERT_EQUAL(uint8_t(0),
            TskFsLocation::fromPoolVolume(locs[1].getMemberOffsets(), 1,
                locs[1].getVolumeName(), locs[1].getVolumeId(),
                locs[1].getFsType(), wrong));
        TskFsHandle handle;
        CPPUNIT_ASSERT_EQUAL(uint8_t(1), handle.open(img.get(), wrong));
        CPPUNIT_ASSERT_EQUAL(
            uint32_t(TSK_ERR_POOL_GENPOOL), pooltest::last_errno());
    }

    // Values that are no pool volume's (those of a plain partition's
    // location): an error, and the output left as it was.
    void from_pool_volume_refuses_no_members_and_volume_0()
    {
        TskFsLocation loc;
        CPPUNIT_ASSERT_EQUAL(uint8_t(0),
            TskFsLocation::fromPoolVolume(
                {4096}, 3, "name", "id", TSK_FS_TYPE_XFS, loc));
        CPPUNIT_ASSERT_EQUAL(uint8_t(1),
            TskFsLocation::fromPoolVolume(
                {}, 1, "other", "other", TSK_FS_TYPE_EXT4, loc));
        CPPUNIT_ASSERT_EQUAL(
            uint32_t(TSK_ERR_POOL_ARG), pooltest::last_errno());
        tsk_error_reset();
        CPPUNIT_ASSERT_EQUAL(uint8_t(1),
            TskFsLocation::fromPoolVolume(
                {0}, 0, "other", "other", TSK_FS_TYPE_EXT4, loc));
        CPPUNIT_ASSERT_EQUAL(
            uint32_t(TSK_ERR_POOL_ARG), pooltest::last_errno());
        check_pool_location(loc, 3, "name", {4096}, TSK_FS_TYPE_XFS);
        CPPUNIT_ASSERT_EQUAL(std::string("id"), loc.getVolumeId());
    }

    // A handle before an open has no file system; moved, the file system
    // goes with it; open() on an open handle closes what it had first; a
    // failed open() leaves nothing open. valgrind on test_pool checks that
    // every pool, pool image and file system is closed once.
    void handle_moves_and_reopens()
    {
        const ImgPtr img = open_path(pooltest::data_path("lvm/single.img"));
        const std::vector<TskFsLocation> locs = capture(img.get());
        CPPUNIT_ASSERT_EQUAL(size_t(2), locs.size());

        TskFsHandle first;
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_ENUM(0), first.fs().getFsType());
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), first.open(img.get(), locs[0]));
        TskFsHandle second(std::move(first));
        // A moved-from holder is usable: fs() holds no file system.
        // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_ENUM(0), first.fs().getFsType());
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_XFS, second.fs().getFsType());
        expect_manifest(second, "lvm/../xfs/v5.manifest", "single-xfs");

        // Reopened on another volume, then moved onto an open handle.
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), second.open(img.get(), locs[1]));
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_EXT4, second.fs().getFsType());
        TskFsHandle third;
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), third.open(img.get(), locs[0]));
        third = std::move(second);
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_EXT4, third.fs().getFsType());
        expect_manifest(third, "lvm/single-ext4.manifest", "");

        // A failed open (no file system at offset 4096) closes it.
        CPPUNIT_ASSERT_EQUAL(
            uint8_t(1), third.open(img.get(), 4096, TSK_FS_TYPE_EXT4));
        CPPUNIT_ASSERT_EQUAL(TSK_FS_TYPE_ENUM(0), third.fs().getFsType());

        // TskFsFile takes the holder's TskFsInfo.
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), third.open(img.get(), locs[1]));
        TskFsFile none;
        TskFsFile root;
        CPPUNIT_ASSERT_EQUAL(uint8_t(0),
            root.open(&third.fs(), &none, third.fs().getRootINum()));
    }

    // The harness's mode for the VM check (tsk-harness --auto --reopen
    // --pool-volume N): on "single" and on StripedDisk, each volume's
    // Manifest.
    void harness_reopen_matches_each_manifest()
    {
        const pooltest::StripedDisk striped;
        const struct {
            std::string image;
            uint64_t volume;
            const char *manifest;
            const char *partition;
        } cases[] = {
            {pooltest::data_path("lvm/single.img"), 1, "lvm/../xfs/v5.manifest",
                "single-xfs"},
            {pooltest::data_path("lvm/single.img"), 2,
                "lvm/single-ext4.manifest", ""},
            {striped.path(), 1, "lvm/striped-stripe64k.manifest", ""},
            {striped.path(), 3, "lvm/striped-mixed.manifest", ""},
        };
        for (const auto &c : cases) {
            tskval::Manifest walk;
            std::string err;
            const int rc = run_reopen_harness(c.image, c.volume, walk, err);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(c.manifest + std::string("\n") + err,
                int(tskval::HARNESS_OK), rc);
            CPPUNIT_ASSERT_MESSAGE(err,
                err.find("opening the file system "
                         "again") != std::string::npos);
            expect_walk(walk, c.manifest, c.partition);
        }
    }

    // A pool volume with no file system TskAuto walks (the fixture
    // "hidden"'s volume 2, a thin pool, which cannot be opened): an !error
    // Manifest, as the TskAuto walk mode writes.
    void harness_reopen_of_a_volume_it_cannot_open()
    {
        tskval::Manifest walk;
        std::string err;
        const int rc = run_reopen_harness(
            pooltest::data_path("lvm/hidden.img"), 2, walk, err);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(err, int(tskval::HARNESS_INCOMPLETE), rc);
        CPPUNIT_ASSERT_EQUAL(std::string("auto-volume"), walk.error_code);
    }
};

CPPUNIT_TEST_SUITE_REGISTRATION(FsLocationTest);
