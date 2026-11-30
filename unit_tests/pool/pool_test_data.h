/*
 * Where the pool unit tests find their data. make check makes it before the
 * tests run (Makefile.am, check_DATA), in the build directory, which the
 * Makefile passes as POOL_TEST_DATA_DIR; so test_pool runs from any
 * directory.
 */
#ifndef TSK_UNIT_TESTS_POOL_TEST_DATA_H
#define TSK_UNIT_TESTS_POOL_TEST_DATA_H

#include <string>

#ifndef POOL_TEST_DATA_DIR
#define POOL_TEST_DATA_DIR "."
#endif

namespace pooltest {

// A file in the test data directory, e.g. data_path("lvm/single.img").
inline std::string
data_path(const std::string &name)
{
    return std::string(POOL_TEST_DATA_DIR) + "/" + name;
}

} // namespace pooltest

#endif
