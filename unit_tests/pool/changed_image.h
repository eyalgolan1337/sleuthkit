/*
 * Changed copies of Fixture images for the pool unit tests: read a Fixture
 * image whole, change it in memory, write it to the test data directory for
 * the length of a test.
 */
#ifndef TSK_UNIT_TESTS_POOL_CHANGED_IMAGE_H
#define TSK_UNIT_TESTS_POOL_CHANGED_IMAGE_H

#include "pool_test_data.h"

#include <cppunit/extensions/HelperMacros.h>

#include <unistd.h>

#include <fstream>
#include <sstream>
#include <string>

namespace pooltest {

inline std::string
read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    CPPUNIT_ASSERT_MESSAGE(path, in.good());
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// A changed copy of a Fixture image, in the test data directory until the
// test ends.
class ChangedImage {
  public:
    ChangedImage(const std::string &name, const std::string &content)
        : path_(data_path("lvm/changed-" + name))
    {
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        CPPUNIT_ASSERT_MESSAGE(path_, out.good());
    }
    ~ChangedImage()
    {
        unlink(path_.c_str());
    }
    ChangedImage(const ChangedImage &) = delete;
    ChangedImage &operator=(const ChangedImage &) = delete;

    const std::string &path() const
    {
        return path_;
    }

  private:
    std::string path_;
};

} // namespace pooltest

#endif
