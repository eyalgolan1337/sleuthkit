/*
 * The LVM Fixture image records (lvm_fixture.h): the reader on hand-made
 * records, and every committed record with the images make check unpacked.
 */
#include "lvm_fixture.h"
#include "pool_test_data.h"

#include <cppunit/extensions/HelperMacros.h>

#include <sys/stat.h>

#include <set>
#include <sstream>
#include <string>

using pooltest::FixtureRecord;

namespace {

const char GOOD[] =
    "#tsk-lvm-fixture v1\n"
    "# a comment\n"
    "vg\ttsk_x\tAbCdEf-0123-4567-89ab-cdef-ABCD-012345\t2048\t24\n"
    "pv\tpv0\tx-pv0.img\t0\t9437184\tid0000-0000-0000-0000-0000-0000-000000\t8"
    "\tmda\n"
    "pv\tpv1\tx-pv1.img\t2097152\t17825792\tid1111-1111-1111-1111-1111-1111-"
    "111111\t16\tno-mda\n"
    "lv\t0\tdata\t8388608\tlinear\tvisible\topenable\t"
    "5ea75afea854d4b51b618c591d09096999f79310855e2c6d9b591aa25ab7f22e\t"
    "x-data.manifest\t0+8:pv0@0\n"
    "lv\t1\tpool_tmeta\t1048576\tlinear\thidden\topenable\t"
    "30e14955ebf1352266dc2ff8067e68104607e750abb9d3b36582b8af909fcb58\t-\t"
    "0+1:pv1@9\n"
    "lv\t2\tthin\t33554432\tthin\tvisible\tnot-openable\t-\t-\t-\n"
    "image\tx-pv0.img\t9437184\t"
    "7152d05040d075b06430441a09fe1d9eb330976e710936a156c8c8fe38b0fd94\n"
    "image\tx-pv1.img\t19922944\t"
    "7152d05040d075b06430441a09fe1d9eb330976e710936a156c8c8fe38b0fd94\n";

bool
read(const std::string &text, FixtureRecord &rec, std::string &error)
{
    std::istringstream in(text);
    return pooltest::read_fixture_record(in, rec, error);
}

bool
rejects(const std::string &text)
{
    FixtureRecord rec;
    std::string error;
    const bool ok = read(text, rec, error);
    CPPUNIT_ASSERT_MESSAGE(
        "an error message is expected", ok || !error.empty());
    return !ok;
}

std::string
replace(std::string text, const std::string &from, const std::string &to)
{
    const size_t at = text.find(from);
    CPPUNIT_ASSERT_MESSAGE(from, at != std::string::npos);
    return text.replace(at, from.size(), to);
}

uint64_t
file_size(const std::string &path)
{
    struct stat st;
    CPPUNIT_ASSERT_MESSAGE(path, stat(path.c_str(), &st) == 0);
    return static_cast<uint64_t>(st.st_size);
}

} // namespace

class LvmFixtureRecordTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(LvmFixtureRecordTest);
    CPPUNIT_TEST(reads_every_field);
    CPPUNIT_TEST(rejects_malformed_records);
    CPPUNIT_TEST(committed_records_and_images);
    CPPUNIT_TEST_SUITE_END();

  public:
    void reads_every_field()
    {
        FixtureRecord rec;
        std::string error;
        CPPUNIT_ASSERT_MESSAGE(error, read(GOOD, rec, error));
        CPPUNIT_ASSERT_EQUAL(std::string("tsk_x"), rec.vg);
        CPPUNIT_ASSERT_EQUAL(
            std::string("AbCdEf-0123-4567-89ab-cdef-ABCD-012345"), rec.vg_uuid);
        CPPUNIT_ASSERT_EQUAL(uint64_t(2048), rec.extent_sectors);
        CPPUNIT_ASSERT_EQUAL(uint64_t(24), rec.extents);

        CPPUNIT_ASSERT_EQUAL(size_t(2), rec.pvs.size());
        CPPUNIT_ASSERT_EQUAL(std::string("pv1"), rec.pvs[1].name);
        CPPUNIT_ASSERT_EQUAL(std::string("x-pv1.img"), rec.pvs[1].image);
        CPPUNIT_ASSERT_EQUAL(uint64_t(2097152), rec.pvs[1].offset);
        CPPUNIT_ASSERT_EQUAL(uint64_t(17825792), rec.pvs[1].size);
        CPPUNIT_ASSERT_EQUAL(uint64_t(16), rec.pvs[1].pe_count);
        CPPUNIT_ASSERT(rec.pvs[0].has_mda);
        CPPUNIT_ASSERT(!rec.pvs[1].has_mda);

        CPPUNIT_ASSERT_EQUAL(size_t(3), rec.lvs.size());
        const pooltest::FixtureLv &data = rec.lvs[0];
        CPPUNIT_ASSERT_EQUAL(0u, data.index);
        CPPUNIT_ASSERT_EQUAL(std::string("data"), data.name);
        CPPUNIT_ASSERT_EQUAL(uint64_t(8388608), data.size);
        CPPUNIT_ASSERT_EQUAL(std::string("linear"), data.type);
        CPPUNIT_ASSERT(data.visible && data.openable);
        CPPUNIT_ASSERT_EQUAL(size_t(64), data.sha256.size());
        CPPUNIT_ASSERT_EQUAL(std::string("x-data.manifest"), data.manifest);
        CPPUNIT_ASSERT_EQUAL(std::string("0+8:pv0@0"), data.segments);
        CPPUNIT_ASSERT(!rec.lvs[1].visible && rec.lvs[1].openable);
        CPPUNIT_ASSERT(rec.lvs[1].manifest.empty());
        CPPUNIT_ASSERT(rec.lvs[2].visible && !rec.lvs[2].openable);
        CPPUNIT_ASSERT(rec.lvs[2].sha256.empty());
        CPPUNIT_ASSERT(rec.lvs[2].segments.empty());

        CPPUNIT_ASSERT_EQUAL(size_t(2), rec.images.size());
        CPPUNIT_ASSERT_EQUAL(uint64_t(19922944), rec.images[1].size);
    }

    void rejects_malformed_records()
    {
        CPPUNIT_ASSERT(rejects(""));
        CPPUNIT_ASSERT(rejects(replace(GOOD, "#tsk-lvm-fixture v1", "#v2")));
        CPPUNIT_ASSERT(rejects(replace(GOOD, "\t2048\t", "\t20x8\t")));
        CPPUNIT_ASSERT(rejects(replace(GOOD, "\tmda\n", "\tmaybe\n")));
        CPPUNIT_ASSERT(
            rejects(replace(GOOD, "\tvisible\topenable", "\tvisible")));
        CPPUNIT_ASSERT(rejects(replace(GOOD, "\thidden\t", "\tshown\t")));
        CPPUNIT_ASSERT(
            rejects(replace(GOOD, "\tnot-openable\t", "\tclosed\t")));
        CPPUNIT_ASSERT(rejects(replace(GOOD, "lv\t1\t", "lv\t5\t"))); // order
        CPPUNIT_ASSERT(rejects(replace(GOOD, "image\t", "volume\t")));
        // A pv line naming an image without an image line.
        CPPUNIT_ASSERT(
            rejects(replace(GOOD, "\tx-pv1.img\t2097152", "\ty.img\t2097152")));
        // No volume group.
        CPPUNIT_ASSERT(rejects(replace(GOOD, "vg\ttsk_x", "# vg\ttsk_x")));
    }

    // Every committed record reads, and make check unpacked its images at
    // their recorded sizes: the open tests (lvm_open_test.cpp) and later
    // steps read them.
    void committed_records_and_images()
    {
        std::set<std::string> names;
        for (const std::string &name : pooltest::lvm_fixture_names()) {
            FixtureRecord rec;
            std::string error;
            const std::string path =
                pooltest::data_path("lvm/" + name + ".volumes");
            CPPUNIT_ASSERT_MESSAGE(
                error, pooltest::read_fixture_record(path, rec, error));
            CPPUNIT_ASSERT_MESSAGE(name, !rec.pvs.empty() && !rec.lvs.empty());
            for (const pooltest::FixtureImage &img : rec.images) {
                CPPUNIT_ASSERT_EQUAL_MESSAGE(img.name, img.size,
                    file_size(pooltest::data_path("lvm/" + img.name)));
            }
            for (const pooltest::FixtureLv &lv : rec.lvs) {
                if (!lv.manifest.empty()) {
                    file_size(pooltest::data_path("lvm/" + lv.manifest));
                }
            }
            names.insert(rec.vg);
        }
        // Each fixture has its own volume group name, so the Validation VM
        // can attach them one after another without clashes.
        CPPUNIT_ASSERT_EQUAL(
            pooltest::lvm_fixture_names().size(), names.size());
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(LvmFixtureRecordTest);
