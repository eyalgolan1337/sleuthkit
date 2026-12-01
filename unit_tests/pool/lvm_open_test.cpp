/*
 * Opening the LVM Fixture images through the pool API (tsk/libtsk.h only).
 *
 * Step 1 of #6 (#65): libtsk has no LVM pool in this build (the devcontainer
 * configures without libbfio, so without libvslvm), so every open fails as an
 * unsupported pool type, autodetected or asked for, with one member or with
 * all of a volume group's. Step 2 (#66) adds the native LVM pool and turns
 * these into tests of the volume list.
 */
#include "lvm_fixture.h"
#include "pool_test_data.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <memory>
#include <string>
#include <vector>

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

// Opens the pool of the given members (all in images of the fixture) and
// checks today's result: NULL, with TSK_ERR_POOL_UNSUPTYPE.
void
expect_unsupported(const std::string &what, const std::vector<FixturePv> &pvs,
    TSK_POOL_TYPE_ENUM type)
{
    std::vector<ImgPtr> images;
    std::vector<TSK_IMG_INFO *> imgs;
    std::vector<TSK_OFF_T> offsets;
    for (const FixturePv &pv : pvs) {
        images.push_back(open_image(pv.image));
        imgs.push_back(images.back().get());
        offsets.push_back(static_cast<TSK_OFF_T>(pv.offset));
    }
    tsk_error_reset();
    const TSK_POOL_INFO *pool = imgs.size() == 1
        ? tsk_pool_open_img_sing(imgs[0], offsets[0], type)
        : tsk_pool_open_img(
              static_cast<int>(imgs.size()), imgs.data(), offsets.data(), type);
    if (pool != nullptr) {
        tsk_pool_close(pool);
        CPPUNIT_FAIL(what + ": the pool opened");
    }
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, uint32_t(TSK_ERR_POOL_UNSUPTYPE),
        static_cast<uint32_t>(tsk_error_get_errno()));
}

} // namespace

class LvmOpenTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(LvmOpenTest);
    CPPUNIT_TEST(each_member_is_no_pool_yet);
    CPPUNIT_TEST(all_members_together_are_no_pool_yet);
    CPPUNIT_TEST_SUITE_END();

  public:
    // Each physical volume at its pool offset (0 on a whole disk, 2 MiB in
    // the fixture "partition"), autodetected and as TSK_POOL_TYPE_LVM.
    void each_member_is_no_pool_yet()
    {
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            for (const FixturePv &pv : record(name).pvs) {
                const std::string what = name + "/" + pv.name;
                expect_unsupported(
                    what + " detect", {pv}, TSK_POOL_TYPE_DETECT);
                expect_unsupported(what + " lvm", {pv}, TSK_POOL_TYPE_LVM);
            }
        }
    }

    // The members of a volume group of two physical volumes, opened
    // together with tsk_pool_open_img.
    void all_members_together_are_no_pool_yet()
    {
        unsigned groups = 0;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            const FixtureRecord rec = record(name);
            if (rec.pvs.size() < 2) {
                continue;
            }
            ++groups;
            expect_unsupported(name + " detect", rec.pvs, TSK_POOL_TYPE_DETECT);
            expect_unsupported(name + " lvm", rec.pvs, TSK_POOL_TYPE_LVM);
        }
        CPPUNIT_ASSERT_EQUAL(3u, groups); // spanning, striped, nomda
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(LvmOpenTest);
