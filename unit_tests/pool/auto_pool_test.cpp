/*
 * TskAuto::findFilesInPool on pools it does not walk: an LVM pool, which it
 * reports as an unsupported pool type, and any pool the subclass skips or
 * stops at. In each case it closes the pool it opened; valgrind on test_pool
 * shows that (no read of the closed pool, nothing left allocated).
 */
#include "pool_test_data.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <memory>
#include <string>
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
open_image(const std::string &name)
{
    const std::string path = pooltest::data_path(name);
    const char *const paths[] = {path.c_str()};
    return ImgPtr(tsk_img_open_utf8(1, paths, TSK_IMG_TYPE_RAW, 0));
}

// Answers filterPool with a fixed value and counts what the walk reaches.
class PoolWalker : public TskAuto {
  public:
    explicit PoolWalker(TSK_FILTER_ENUM pool_answer)
        : m_pool_answer(pool_answer)
    {}

    TSK_RETVAL_ENUM
    processFile(TSK_FS_FILE *, const char *) override
    {
        ++files;
        return TSK_OK;
    }

    TSK_FILTER_ENUM
    filterPool(const TSK_POOL_INFO *pool) override
    {
        ++pools;
        pool_type = pool->ctype;
        return m_pool_answer;
    }

    TSK_FILTER_ENUM
    filterPoolVol(const TSK_POOL_VOLUME_INFO *) override
    {
        ++volumes;
        return TSK_FILTER_CONT;
    }

    unsigned files = 0;
    unsigned pools = 0;
    unsigned volumes = 0;
    TSK_POOL_TYPE_ENUM pool_type = TSK_POOL_TYPE_UNSUPP;

  private:
    TSK_FILTER_ENUM m_pool_answer;
};

} // namespace

class AutoPoolTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(AutoPoolTest);
    CPPUNIT_TEST(lvm_pool_is_an_unsupported_type);
    CPPUNIT_TEST(skipped_pool);
    CPPUNIT_TEST(stop_at_the_pool);
    CPPUNIT_TEST_SUITE_END();

  public:
    void lvm_pool_is_an_unsupported_type()
    {
        const ImgPtr img = open_image("lvm/single.img");
        CPPUNIT_ASSERT(img != nullptr);
        PoolWalker walker(TSK_FILTER_CONT);
        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(0), walker.openImageHandle(img.get()));

        CPPUNIT_ASSERT_EQUAL(
            static_cast<uint8_t>(TSK_ERR), walker.findFilesInPool(0));
        CPPUNIT_ASSERT_EQUAL(1u, walker.pools);
        CPPUNIT_ASSERT_EQUAL(TSK_POOL_TYPE_LVM, walker.pool_type);
        CPPUNIT_ASSERT_EQUAL(0u, walker.volumes);
        CPPUNIT_ASSERT_EQUAL(0u, walker.files);

        const std::vector<TskAuto::error_record> errors = walker.getErrorList();
        CPPUNIT_ASSERT_EQUAL(static_cast<size_t>(1), errors.size());
        CPPUNIT_ASSERT_EQUAL(
            static_cast<int>(TSK_ERR_POOL_UNSUPTYPE), errors[0].code);
        CPPUNIT_ASSERT_EQUAL(
            std::to_string(static_cast<int>(TSK_POOL_TYPE_LVM)),
            errors[0].msg1);
    }

    void skipped_pool()
    {
        for (const char *const name :
            {"lvm/single.img", "apfs/container.img"}) {
            const ImgPtr img = open_image(name);
            CPPUNIT_ASSERT_MESSAGE(name, img != nullptr);
            PoolWalker walker(TSK_FILTER_SKIP);
            walker.openImageHandle(img.get());

            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                name, static_cast<uint8_t>(TSK_OK), walker.findFilesInPool(0));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, 1u, walker.pools);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, 0u, walker.volumes);
            CPPUNIT_ASSERT_MESSAGE(name, walker.getErrorList().empty());
        }
    }

    void stop_at_the_pool()
    {
        for (const char *const name :
            {"lvm/single.img", "apfs/container.img"}) {
            const ImgPtr img = open_image(name);
            CPPUNIT_ASSERT_MESSAGE(name, img != nullptr);
            PoolWalker walker(TSK_FILTER_STOP);
            walker.openImageHandle(img.get());

            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, static_cast<uint8_t>(TSK_STOP),
                walker.findFilesInPool(0));
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, 1u, walker.pools);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(name, 0u, walker.volumes);
            CPPUNIT_ASSERT_MESSAGE(name, walker.getErrorList().empty());
        }
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(AutoPoolTest);
