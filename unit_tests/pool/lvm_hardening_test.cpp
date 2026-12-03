/*
 * The native LVM pool on damaged and hostile input (#71), through the pool
 * API (tsk/libtsk.h only), on changed copies of the fixture "wrapped": a
 * label or a metadata area header that points outside, an image or a text
 * cut short, absurd counts, more metadata than is kept in memory, segments
 * that overlap or leave gaps, names and identifiers used twice, and
 * metadata changed at random. Each case either is no pool (a TSK error) or
 * opens with the volumes it makes doubtful flagged as not openable; none
 * may crash, hang or read out of bounds (run test_pool under valgrind to
 * see the last). And allocations that fail anywhere in an open: no
 * exception leaves the C entry points.
 */
#include "alloc_hook.h"
#include "changed_image.h"
#include "lvm_fixture.h"
#include "lvm_patch.h"
#include "pool_test_data.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <climits>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using pooltest::ChangedImage;
using pooltest::fix_header_crc;
using pooltest::fix_label_crc;
using pooltest::ImgPtr;
using pooltest::LABEL;
using pooltest::LABEL_MDA_OFFSET;
using pooltest::LABEL_MDA_SIZE;
using pooltest::last_errno;
using pooltest::MDA;
using pooltest::MDA_SIZE;
using pooltest::metadata_text;
using pooltest::open_path;
using pooltest::PoolPtr;
using pooltest::put_le32;
using pooltest::put_le64;
using pooltest::read_file;
using pooltest::replaced;
using pooltest::set_metadata_text;
using pooltest::small_pv;

namespace {

const int NOT_OPENABLE = TSK_POOL_VOLUME_FLAG_NOT_OPENABLE;

// The physical volume of the fixture "wrapped", as its label names it and
// as the metadata writes it; its extents are 1 MiB and start at 1 MiB.
const char PV0_ID[] = "iEc0iV-4XaB-ghCJ-tWOn-JD9o-yzLP-eyEikM";
const char OTHER_PV_ID[] = "other0-pvpv-pvpv-pvpv-pvpv-pvpv-pvpvpv";
const size_t PE_START = 1 << 20;
const size_t EXTENT = 1 << 20;

// --- Metadata text put together by hand, as lvm2 writes it.

std::string
pv_section(const std::string &name, const std::string &id, uint64_t pe_count)
{
    return name + " {\nid = \"" + id +
        "\"\ndevice = \"/dev/loop0\"\n\nstatus = [\"ALLOCATABLE\"]\n"
        "flags = []\ndev_size = 18432\npe_start = 2048\npe_count = " +
        std::to_string(pe_count) + "\n}\n";
}

using Areas = std::vector<std::pair<std::string, uint64_t>>;

// Segment `n` (from 1): `count` extents from logical extent `start`, on the
// areas (physical volume, first extent) given.
std::string
segment(unsigned n, uint64_t start, uint64_t count, const Areas &areas,
    const std::string &stripe_size = "")
{
    std::string s = "segment" + std::to_string(n) +
        " {\nstart_extent = " + std::to_string(start) +
        "\nextent_count = " + std::to_string(count) +
        "\n\ntype = \"striped\"\nstripe_count = " +
        std::to_string(areas.size()) + "\n";
    if (!stripe_size.empty()) {
        s += "stripe_size = " + stripe_size + "\n";
    }
    s += "\nstripes = [\n";
    for (size_t i = 0; i < areas.size(); ++i) {
        s += (i != 0 ? ",\n\"" : "\"") + areas[i].first + "\", " +
            std::to_string(areas[i].second);
    }
    return s + "\n]\n}\n";
}

std::string
lv_id(unsigned n)
{
    char id[64];
    snprintf(id, sizeof(id), "lv%04u-aaaa-bbbb-cccc-dddd-eeee-ffffff", n);
    return id;
}

std::string
lv_section(const std::string &name, const std::string &id,
    const std::vector<std::string> &segments)
{
    std::string s = name + " {\nid = \"" + id +
        "\"\nstatus = [\"READ\", \"WRITE\", \"VISIBLE\"]\nflags = []\n"
        "segment_count = " +
        std::to_string(segments.size()) + "\n\n";
    for (const std::string &seg : segments) {
        s += seg;
    }
    return s + "}\n";
}

// A volume of one linear segment of `count` extents at extent `at` of pv0.
std::string
linear_lv(const std::string &name, unsigned id, uint64_t at, uint64_t count)
{
    return lv_section(name, lv_id(id), {segment(1, 0, count, {{"pv0", at}})});
}

std::string
vg_text(const std::string &pvs, const std::string &lvs)
{
    return "tsk_hard {\nid = \"2Fz3Ot-INBV-Mcxg-ewf9-RlIT-9R6M-Wl4iLc\"\n"
           "seqno = 1\nformat = \"lvm2\"\n"
           "status = [\"RESIZEABLE\", \"READ\", \"WRITE\"]\nflags = []\n"
           "extent_size = 2048\nmax_lv = 0\nmax_pv = 0\n"
           "metadata_copies = 0\n\nphysical_volumes {\n\n" +
        pvs + "}\n\nlogical_volumes {\n\n" + lvs +
        "}\n\n}\ncontents = \"Text Format Volume Group\"\nversion = 1\n";
}

// The volume group with pv0 alone, of 8 extents.
std::string
vg_on_pv0(const std::string &lvs)
{
    return vg_text(pv_section("pv0", PV0_ID, 8), lvs);
}

// --- Opening what was changed.

// What an open gave: the volumes' names and flags, in order.
struct Opened {
    bool opened = false;
    uint64_t num_blocks = 0;
    std::vector<std::string> names;
    std::vector<int> flags;
};

// Uses an open pool the way a caller does: the volume list, get_img_info
// for every volume (an image exactly for the volumes not flagged, or NULL
// with a TSK error), a read at the start and at the end of each image
// (which may fail: the image may hold none of the extents), poolstat.
Opened
use_pool(const std::string &what, const TSK_POOL_INFO *pool)
{
    Opened result;
    result.opened = true;
    result.num_blocks = pool->num_blocks;
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, TSK_POOL_TYPE_LVM, pool->ctype);
    int count = 0;
    char buf[4096];
    for (const TSK_POOL_VOLUME_INFO *vol = pool->vol_list; vol != nullptr;
        vol = vol->next) {
        CPPUNIT_ASSERT_EQUAL_MESSAGE(what, count, vol->index);
        CPPUNIT_ASSERT_MESSAGE(what, vol->desc != nullptr);
        result.names.push_back(vol->desc);
        result.flags.push_back(static_cast<int>(vol->flags));
        tsk_error_reset();
        const ImgPtr img(pool->get_img_info(pool, vol->block));
        if ((vol->flags & TSK_POOL_VOLUME_FLAG_NOT_OPENABLE) != 0) {
            CPPUNIT_ASSERT_MESSAGE(what, img == nullptr);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(
                what, uint32_t(TSK_ERR_POOL_GENPOOL), last_errno());
        }
        else {
            CPPUNIT_ASSERT_MESSAGE(what, img != nullptr);
            const TSK_OFF_T start = static_cast<TSK_OFF_T>(pool->img_offset);
            CPPUNIT_ASSERT_MESSAGE(what, img->size >= start);
            CPPUNIT_ASSERT_EQUAL_MESSAGE(what, vol->num_blocks,
                static_cast<uint64_t>(img->size - start) / 512);
            const ssize_t first =
                tsk_img_read(img.get(), start, buf, sizeof(buf));
            CPPUNIT_ASSERT_MESSAGE(
                what, first <= static_cast<ssize_t>(sizeof(buf)));
            if (img->size - start >= TSK_OFF_T(sizeof(buf))) {
                const ssize_t last = tsk_img_read(img.get(),
                    img->size - TSK_OFF_T(sizeof(buf)), buf, sizeof(buf));
                CPPUNIT_ASSERT_MESSAGE(
                    what, last <= static_cast<ssize_t>(sizeof(buf)));
            }
        }
        ++count;
    }
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, pool->num_vols, count);
    FILE *out = fopen("/dev/null", "w");
    CPPUNIT_ASSERT(out != nullptr);
    const uint8_t rc = pool->poolstat(pool, out);
    fclose(out);
    CPPUNIT_ASSERT_EQUAL_MESSAGE(what, 0, static_cast<int>(rc));
    tsk_error_reset();
    return result;
}

// Opens the physical volume `image` (at offset 0) as an LVM pool and, if it
// opens, uses it. If it does not, the open set the error of "no pool", and
// detection finds none either.
Opened
open_pv(const std::string &what, const std::string &image)
{
    const ChangedImage changed("hard.img", image);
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
        return Opened();
    }
    return use_pool(what, pool.get());
}

// The same for a short physical volume whose metadata is `text`.
Opened
open_text(const std::string &what, const std::string &text)
{
    return open_pv(what, small_pv(text));
}

void
expect_no_pool(const std::string &what, const std::string &image)
{
    CPPUNIT_ASSERT_MESSAGE(what, !open_pv(what, image).opened);
}

// The flags of the volumes of `text`, which must open.
std::vector<int>
flags_of(const std::string &what, const std::string &text)
{
    const Opened o = open_text(what, text);
    CPPUNIT_ASSERT_MESSAGE(what, o.opened);
    return o.flags;
}

std::string
wrapped_text()
{
    return metadata_text(read_file(pooltest::data_path("lvm/wrapped.img")));
}

// A sequence of numbers that is the same in every run.
class Sequence {
  public:
    explicit Sequence(uint64_t seed) : state_(seed) {}

    // A number below `n` (n > 0).
    size_t below(size_t n)
    {
        state_ = state_ * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<size_t>((state_ >> 33) % n);
    }

  private:
    uint64_t state_;
};

} // namespace

class LvmHardeningTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(LvmHardeningTest);
    CPPUNIT_TEST(hand_made_metadata_opens);
    CPPUNIT_TEST(label_that_points_outside);
    CPPUNIT_TEST(metadata_area_header_that_points_outside);
    CPPUNIT_TEST(image_cut_short);
    CPPUNIT_TEST(metadata_text_cut_short);
    CPPUNIT_TEST(absurd_counts);
    CPPUNIT_TEST(more_metadata_than_is_kept);
    CPPUNIT_TEST(segments_that_overlap);
    CPPUNIT_TEST(segments_that_do_not_cover_the_volume);
    CPPUNIT_TEST(names_and_identifiers_used_twice);
    CPPUNIT_TEST(damaged_volume_leaves_the_others);
    CPPUNIT_TEST(number_of_members_that_is_none);
    CPPUNIT_TEST(metadata_text_changed_at_random);
    CPPUNIT_TEST(label_and_header_changed_at_random);
    CPPUNIT_TEST(allocation_that_fails_in_an_open);
    CPPUNIT_TEST_SUITE_END();

  public:
    // The controls: the text builders give metadata that opens, and a
    // volume on it reads the extents its segments name.
    void hand_made_metadata_opens()
    {
        const std::string text = vg_on_pv0(linear_lv("first", 1, 0, 4) +
            lv_section("second", lv_id(2),
                {segment(1, 0, 2, {{"pv0", 6}}),
                    segment(2, 2, 2, {{"pv0", 4}, {"pv0", 5}}, "128")}));
        const Opened o = open_text("small", text);
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT_EQUAL(uint64_t(8 * 2048), o.num_blocks);
        CPPUNIT_ASSERT(
            o.names == std::vector<std::string>({"first", "second"}));
        CPPUNIT_ASSERT(o.flags == std::vector<int>({0, 0}));

        // On the whole image, every 4-byte word of the extents holding its
        // own offset from the first extent.
        std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
        set_metadata_text(image, text);
        for (uint32_t off = 0; off < 8 * EXTENT; off += 4) {
            put_le32(image, PE_START + off, off);
        }
        const ChangedImage changed("hand-made.img", image);
        const ImgPtr img = open_path(changed.path());
        const PoolPtr pool(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT(pool != nullptr);
        const ImgPtr second(pool->get_img_info(pool.get(), 2));
        CPPUNIT_ASSERT(second != nullptr);
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(4 * EXTENT), second->size);
        const auto word_at = [&second](TSK_OFF_T at) {
            char b[4];
            CPPUNIT_ASSERT_EQUAL(
                ssize_t(4), tsk_img_read(second.get(), at, b, 4));
            return static_cast<uint32_t>(pooltest::le(std::string(b, 4), 0, 4));
        };
        CPPUNIT_ASSERT_EQUAL(uint32_t(6 * EXTENT), word_at(0));
        CPPUNIT_ASSERT_EQUAL(uint32_t(4 * EXTENT), word_at(2 * EXTENT));
        CPPUNIT_ASSERT_EQUAL(uint32_t(5 * EXTENT), word_at(2 * EXTENT + 65536));
        CPPUNIT_ASSERT_EQUAL(uint32_t(6 * EXTENT - 4), word_at(4 * EXTENT - 4));
    }

    // A label whose physical volume header, or whose lists of areas, are
    // not where a label has them, and one whose metadata area is outside
    // the image.
    void label_that_points_outside()
    {
        const std::string base = small_pv(wrapped_text());
        CPPUNIT_ASSERT(open_pv("control", base).opened);
        const auto with_label = [&base](size_t at, size_t bytes, uint64_t v) {
            std::string image = base;
            for (size_t i = 0; i < bytes; ++i) {
                image[at + i] = static_cast<char>(v >> (8 * i));
            }
            fix_label_crc(image);
            return image;
        };
        // The metadata area's offset.
        for (const uint64_t offset : {uint64_t(base.size()),
                 uint64_t(base.size()) - 100, uint64_t(PE_START),
                 uint64_t(1) << 40, uint64_t(1) << 62, uint64_t(1) << 63,
                 (uint64_t(1) << 63) - 512, ~uint64_t(0) - 4095, ~uint64_t(0),
                 uint64_t(0), uint64_t(512)}) {
            expect_no_pool("metadata area at " + std::to_string(offset),
                with_label(LABEL_MDA_OFFSET, 8, offset));
        }
        // The area's size in the label is not what bounds a read: the
        // area's own header is.
        for (const uint64_t size : {uint64_t(0), uint64_t(1), ~uint64_t(0)}) {
            CPPUNIT_ASSERT_MESSAGE(std::to_string(size),
                open_pv("area size", with_label(LABEL_MDA_SIZE, 8, size))
                    .opened);
        }
        // The offset of the physical volume header in the label's sector.
        for (const uint32_t at : {0u, 8u, 31u, 440u, 472u, 473u, 480u, 511u,
                 512u, 513u, 4096u, 0x7fffffffu, 0x80000000u, 0xffffffffu}) {
            expect_no_pool("header at " + std::to_string(at),
                with_label(LABEL + 20, 4, at));
        }
        // The sector the label says it is in.
        for (const uint64_t sector :
            {uint64_t(0), uint64_t(2), (uint64_t(1) << 32) + 1, ~uint64_t(0)}) {
            expect_no_pool("label sector " + std::to_string(sector),
                with_label(LABEL + 8, 8, sector));
        }
        // Lists of areas that never end: the data areas', the metadata
        // areas'.
        for (const size_t from : {LABEL + 72, LABEL + 120}) {
            std::string image = base;
            for (size_t i = from; i < LABEL + 512; ++i) {
                image[i] = 1;
            }
            fix_label_crc(image);
            expect_no_pool("list from " + std::to_string(from), image);
        }
        // As many metadata areas as the sector holds, all the same one.
        std::string many = base;
        for (size_t at = LABEL_MDA_OFFSET; at + 32 <= LABEL + 512; at += 16) {
            put_le64(many, at, MDA);
            put_le64(many, at + 8, MDA_SIZE);
        }
        put_le64(many, LABEL + 512 - 16, 0);
        put_le64(many, LABEL + 512 - 8, 0);
        fix_label_crc(many);
        CPPUNIT_ASSERT(open_pv("many areas", many).opened);
    }

    // A metadata area header whose own place, size, or location of the
    // committed text are outside the area.
    void metadata_area_header_that_points_outside()
    {
        const std::string text = wrapped_text();
        const std::string base = small_pv(text);
        const auto with_header = [&base](size_t at, size_t bytes, uint64_t v) {
            std::string image = base;
            for (size_t i = 0; i < bytes; ++i) {
                image[MDA + at + i] = static_cast<char>(v >> (8 * i));
            }
            fix_header_crc(image);
            return image;
        };
        const uint64_t all = ~uint64_t(0);
        const struct {
            const char *what;
            size_t at;
            size_t bytes;
            uint64_t value;
            bool opens;
        } cases[] = {
            {"another magic", 4, 1, 'x', false},
            {"version 0", 20, 4, 0, false},
            {"version 2", 20, 4, 2, false},
            {"the area's offset is 0", 24, 8, 0, false},
            {"the area's offset is another", 24, 8, 8192, false},
            {"the area's offset is the largest", 24, 8, all, false},
            {"area of no size", 32, 8, 0, false},
            {"area that is its header only", 32, 8, 512, false},
            {"area that ends in the text", 32, 8, 512 + 100, false},
            {"area that ends right after the text", 32, 8, 512 + text.size(),
                true},
            // The text is where it was; nothing else of the area is read.
            {"area far larger than the image", 32, 8, uint64_t(1) << 62, true},
            {"area whose end has no offset", 32, 8, all - 4000, false},
            {"area of the largest size", 32, 8, all, false},
            {"text in the header", 40, 8, 0, false},
            {"text in the header's last byte", 40, 8, 511, false},
            {"text at the end of the area", 40, 8, MDA_SIZE, false},
            // The text then wraps to after the header: its first byte is
            // not in the image.
            {"text in the area's last byte", 40, 8, MDA_SIZE - 1, false},
            {"text past the area", 40, 8, MDA_SIZE + 512, false},
            {"text at the largest offset", 40, 8, all, false},
            {"text at 2^63", 40, 8, uint64_t(1) << 63, false},
            {"text of no size", 48, 8, 0, false},
            {"text one byte longer", 48, 8, text.size() + 1, false},
            {"text one byte shorter", 48, 8, text.size() - 1, false},
            {"text as large as the area", 48, 8, MDA_SIZE, false},
            {"text larger than the area", 48, 8, MDA_SIZE + 1, false},
            {"text of 4 GiB", 48, 8, uint64_t(1) << 32, false},
            {"text of the largest size", 48, 8, all, false},
            {"text marked as ignored", 60, 4, 1, false},
        };
        for (const auto &c : cases) {
            CPPUNIT_ASSERT_EQUAL_MESSAGE(c.what, c.opens,
                open_pv(c.what, with_header(c.at, c.bytes, c.value)).opened);
        }
        // More text than is ever read (64 MiB), in an area that says it is
        // large enough: nothing is allocated for it.
        std::string large = base;
        put_le64(large, MDA + 32, uint64_t(1) << 40);
        put_le64(large, MDA + 48, (uint64_t(64) << 20) + 1);
        fix_header_crc(large);
        expect_no_pool("text over the limit", large);
        put_le64(large, MDA + 48, uint64_t(1) << 39);
        fix_header_crc(large);
        expect_no_pool("text of half a terabyte", large);
    }

    // An image that ends early: in the label, in the metadata area, in the
    // text (no pool), or in the extents (the pool opens, and reads give
    // what is there).
    void image_cut_short()
    {
        std::string image = read_file(pooltest::data_path("lvm/wrapped.img"));
        const std::string text = metadata_text(image);
        set_metadata_text(image, text);
        const size_t text_end = MDA + 512 + text.size();
        for (const size_t size : {size_t(1), size_t(100), LABEL, LABEL + 511,
                 LABEL + 512, MDA, MDA + 100, MDA + 511, MDA + 512,
                 MDA + 512 + 100, text_end - 1}) {
            expect_no_pool(
                "cut at " + std::to_string(size), image.substr(0, size));
        }
        // With all of the text, and none of the extents.
        const Opened o = open_pv("no extents", image.substr(0, text_end));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT(o.flags == std::vector<int>({0}));

        // Half of the second extent is the last of the image.
        const size_t cut = PE_START + EXTENT + EXTENT / 2;
        const ChangedImage changed("cut.img", image.substr(0, cut));
        const ImgPtr img = open_path(changed.path());
        const PoolPtr pool(
            tsk_pool_open_img_sing(img.get(), 0, TSK_POOL_TYPE_LVM));
        CPPUNIT_ASSERT(pool != nullptr);
        const ImgPtr vol(pool->get_img_info(pool.get(), 1));
        CPPUNIT_ASSERT(vol != nullptr);
        CPPUNIT_ASSERT_EQUAL(TSK_OFF_T(8 * EXTENT), vol->size);
        std::vector<char> buf(EXTENT);
        CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(EXTENT),
            tsk_img_read(vol.get(), 0, buf.data(), EXTENT));
        CPPUNIT_ASSERT(
            std::string(buf.data(), EXTENT) == image.substr(PE_START, EXTENT));
        // Across the end of the image: the bytes before it.
        const ssize_t across =
            tsk_img_read(vol.get(), EXTENT, buf.data(), EXTENT);
        CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(EXTENT / 2), across);
        CPPUNIT_ASSERT(std::string(buf.data(), EXTENT / 2) ==
            image.substr(PE_START + EXTENT, EXTENT / 2));
        // Past it: an error, as for any read past the end of an image.
        tsk_error_reset();
        CPPUNIT_ASSERT_EQUAL(
            ssize_t(-1), tsk_img_read(vol.get(), 4 * EXTENT, buf.data(), 4096));
        CPPUNIT_ASSERT(last_errno() != 0);
    }

    // The metadata text cut at every length (its checksum right): no pool
    // until the volume group's section is closed.
    void metadata_text_cut_short()
    {
        std::string text = wrapped_text();
        CPPUNIT_ASSERT_EQUAL('\0', text[text.size() - 1]);
        text.erase(text.size() - 1);
        const size_t group_end = text.find("\n}\n# Generated") + 2;
        CPPUNIT_ASSERT(group_end < text.size());
        unsigned opened = 0;
        for (size_t len = 0; len <= text.size(); ++len) {
            const std::string what = "cut at " + std::to_string(len);
            const Opened o = open_text(what, text.substr(0, len));
            if (len < group_end) {
                CPPUNIT_ASSERT_MESSAGE(what, !o.opened);
            }
            else if (o.opened) {
                ++opened;
                CPPUNIT_ASSERT_MESSAGE(
                    what, o.names == std::vector<std::string>({"data"}));
                CPPUNIT_ASSERT_MESSAGE(what, o.flags == std::vector<int>({0}));
            }
            if (len == group_end || len == text.size()) {
                CPPUNIT_ASSERT_MESSAGE(what, o.opened);
            }
        }
        CPPUNIT_ASSERT(opened >= 2);
    }

    // Counts far beyond any real volume group's: they are listed, and
    // read, or are no pool; none takes long.
    void absurd_counts()
    {
        // 20000 volumes of one extent each, on their own extents.
        const unsigned many = 20000;
        std::string lvs;
        for (unsigned i = 0; i < many; ++i) {
            lvs += linear_lv("v" + std::to_string(i), i, i, 1);
        }
        Opened o = open_text(
            "many volumes", vg_text(pv_section("pv0", PV0_ID, many), lvs));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT_EQUAL(size_t(many), o.flags.size());
        CPPUNIT_ASSERT_EQUAL(uint64_t(many) * 2048, o.num_blocks);
        CPPUNIT_ASSERT_EQUAL(std::string("v19999"), o.names.back());
        CPPUNIT_ASSERT(o.flags == std::vector<int>(many, 0));

        // The same volumes, all on the same extent.
        lvs.clear();
        for (unsigned i = 0; i < many; ++i) {
            lvs += linear_lv("v" + std::to_string(i), i, 7, 1);
        }
        o = open_text("many volumes on one extent",
            vg_text(pv_section("pv0", PV0_ID, many), lvs));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT(o.flags == std::vector<int>(many, NOT_OPENABLE));

        // One volume of 50000 segments, each one extent, back to front.
        const unsigned parts = 50000;
        std::vector<std::string> segments;
        segments.reserve(parts);
        for (unsigned i = 0; i < parts; ++i) {
            segments.push_back(segment(i + 1, i, 1, {{"pv0", parts - 1 - i}}));
        }
        o = open_text("many segments",
            vg_text(pv_section("pv0", PV0_ID, parts),
                lv_section("long", lv_id(1), segments)));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT(o.flags == std::vector<int>({0}));

        // One segment of 50000 stripes of one extent each, in units of
        // 4 KiB.
        Areas areas;
        for (unsigned i = 0; i < parts; ++i) {
            areas.emplace_back("pv0", i);
        }
        o = open_text("many stripes",
            vg_text(pv_section("pv0", PV0_ID, parts),
                lv_section(
                    "wide", lv_id(1), {segment(1, 0, parts, areas, "8")})));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT(o.flags == std::vector<int>({0}));

        // Counts that the text does not bear out, and sizes that do not
        // fit 64 bits.
        const std::string one = vg_on_pv0(linear_lv("data", 1, 0, 8));
        CPPUNIT_ASSERT(open_text("one volume", one).opened);
        const struct {
            const char *what;
            const char *from;
            const char *to;
        } no_pool[] = {
            {"extents of the physical volume", "pe_count = 8",
                "pe_count = 18446744073709551615"},
            {"extent size", "extent_size = 2048",
                "extent_size = 18446744073709551615"},
        };
        for (const auto &c : no_pool) {
            CPPUNIT_ASSERT_MESSAGE(
                c.what, !open_text(c.what, replaced(one, c.from, c.to)).opened);
        }
        const struct {
            const char *what;
            const char *from;
            const char *to;
        } flagged[] = {
            // A volume that its own section does not describe is listed
            // with no segments.
            {"stripes", "stripe_count = 1", "stripe_count = 4294967297"},
            {"more stripes", "stripe_count = 1",
                "stripe_count = 18446744073709551615"},
            {"segments", "segment_count = 1", "segment_count = 4294967297"},
            {"more segments", "segment_count = 1",
                "segment_count = 18446744073709551615"},
            {"extents of the volume", "extent_count = 8",
                "extent_count = 18446744073709551615"},
            {"first extent of the area", "\"pv0\", 0",
                "\"pv0\", 18446744073709551615"},
            {"stripe size", "stripe_count = 1",
                "stripe_count = 2\nstripe_size = 18446744073709551615"},
            {"first extent of the physical volume", "pe_start = 2048",
                "pe_start = 18446744073709551615"},
            {"extents of the physical volume, 2^52", "pe_count = 8",
                "pe_count = 4503599627370496"},
        };
        for (const auto &c : flagged) {
            std::string text = replaced(one, c.from, c.to);
            if (std::string(c.what) == "stripe size") {
                text = replaced(text, "\"pv0\", 0", "\"pv0\", 0, \"pv0\", 4");
            }
            if (std::string(c.what) == "extents of the physical volume, 2^52") {
                // The control of the cases above: a huge physical volume
                // alone flags nothing.
                CPPUNIT_ASSERT_MESSAGE(
                    c.what, flags_of(c.what, text) == std::vector<int>({0}));
                continue;
            }
            CPPUNIT_ASSERT_MESSAGE(c.what,
                flags_of(c.what, text) == std::vector<int>({NOT_OPENABLE}));
        }
    }

    // Text within the size that is read, but of more assignments and
    // values than any volume group's (over a million): no pool, and the
    // memory an open holds stays bounded.
    void more_metadata_than_is_kept()
    {
        const bool measured = pooltest::alloc_hook_active();
        const size_t bound = size_t(512) << 20;
        const std::string one = vg_on_pv0(linear_lv("data", 1, 0, 8));

        std::string assignments;
        for (unsigned i = 0; i < 1100000; ++i) {
            assignments += "a=1\n";
        }
        std::string values = "a=[";
        for (unsigned i = 0; i < 2200000; ++i) {
            values += "1,";
        }
        values += "1]\n";
        std::string sections;
        for (unsigned i = 0; i < 1100000; ++i) {
            sections += "s{}";
        }
        const struct {
            const char *what;
            const std::string *extra;
        } cases[] = {{"assignments", &assignments}, {"values", &values},
            {"sections", &sections}};
        for (const auto &c : cases) {
            const std::string image = small_pv(
                replaced(one, "seqno = 1\n", "seqno = 1\n" + *c.extra));
            pooltest::alloc_peak_start();
            const Opened o = open_pv(c.what, image);
            const size_t peak = pooltest::alloc_peak_bytes();
            CPPUNIT_ASSERT_MESSAGE(c.what, !o.opened);
            if (measured) {
                // The image itself is held twice by the test.
                CPPUNIT_ASSERT_MESSAGE(
                    std::string(c.what) + ": " + std::to_string(peak),
                    peak < bound);
            }
        }
        // The control: a tenth of that opens.
        const Opened o = open_text("fewer assignments",
            replaced(one, "seqno = 1\n",
                "seqno = 1\n" +
                    assignments.substr(0, assignments.size() / 10)));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT(o.flags == std::vector<int>({0}));
    }

    // Two areas on the same extents of a physical volume: of two volumes,
    // of two segments of one, or of the stripes of one segment. No extent
    // belongs to two, so every volume that has such an area is flagged.
    void segments_that_overlap()
    {
        const int no = NOT_OPENABLE;
        // The control: three volumes side by side.
        CPPUNIT_ASSERT(
            flags_of("side by side",
                vg_on_pv0(linear_lv("a", 1, 0, 4) + linear_lv("b", 2, 4, 2) +
                    linear_lv("c", 3, 6, 2))) == std::vector<int>({0, 0, 0}));
        CPPUNIT_ASSERT(
            flags_of("the second starts in the first",
                vg_on_pv0(linear_lv("a", 1, 0, 4) + linear_lv("b", 2, 3, 2) +
                    linear_lv("c", 3, 6, 2))) == std::vector<int>({no, no, 0}));
        CPPUNIT_ASSERT(
            flags_of("the same extents, in another order",
                vg_on_pv0(linear_lv("c", 3, 6, 2) + linear_lv("b", 2, 2, 2) +
                    linear_lv("a", 1, 2, 2))) == std::vector<int>({0, no, no}));
        CPPUNIT_ASSERT(
            flags_of("one inside another",
                vg_on_pv0(linear_lv("a", 1, 0, 6) + linear_lv("b", 2, 2, 1) +
                    linear_lv("c", 3, 4, 1) + linear_lv("d", 4, 6, 2))) ==
            std::vector<int>({no, no, no, 0}));
        // On another physical volume's extents of the same numbers: no
        // overlap (the volume on the one that is not there is flagged for
        // that).
        CPPUNIT_ASSERT(flags_of("another physical volume",
                           vg_text(pv_section("pv0", PV0_ID, 8) +
                                   pv_section("pv1", OTHER_PV_ID, 8),
                               linear_lv("a", 1, 0, 4) +
                                   lv_section("b", lv_id(2),
                                       {segment(1, 0, 4, {{"pv1", 0}})}))) ==
            std::vector<int>({0, no}));
        // Two segments of one volume.
        CPPUNIT_ASSERT(
            flags_of("two segments on the same extents",
                vg_on_pv0(lv_section("a", lv_id(1),
                              {segment(1, 0, 4, {{"pv0", 0}}),
                                  segment(2, 4, 4, {{"pv0", 0}})}) +
                    linear_lv("b", 2, 4, 4))) == std::vector<int>({no, 0}));
        // Two stripes of one segment (each 4 extents).
        CPPUNIT_ASSERT(
            flags_of("two stripes on the same extents",
                vg_on_pv0(lv_section("a", lv_id(1),
                    {segment(1, 0, 8, {{"pv0", 0}, {"pv0", 2}}, "128")}))) ==
            std::vector<int>({no}));
        CPPUNIT_ASSERT(
            flags_of("two stripes side by side",
                vg_on_pv0(lv_section("a", lv_id(1),
                    {segment(1, 0, 8, {{"pv0", 4}, {"pv0", 0}}, "128")}))) ==
            std::vector<int>({0}));
        // A segment of no extents overlaps nothing, and is no segment.
        CPPUNIT_ASSERT(
            flags_of("a segment of no extents",
                vg_on_pv0(lv_section(
                              "a", lv_id(1), {segment(1, 0, 0, {{"pv0", 2}})}) +
                    linear_lv("b", 2, 0, 8))) == std::vector<int>({no, 0}));
    }

    // Segments that leave part of the volume unmapped or map part of it
    // twice, and a stripe size of zero.
    void segments_that_do_not_cover_the_volume()
    {
        const auto two = [](uint64_t second_start, uint64_t second_count,
                             const std::string &stripe_size = "") {
            Areas areas = {{"pv0", 4}};
            if (!stripe_size.empty()) {
                areas = {{"pv0", 4}, {"pv0", 6}};
            }
            return vg_on_pv0(lv_section("a", lv_id(1),
                {segment(1, 0, 4, {{"pv0", 0}}),
                    segment(
                        2, second_start, second_count, areas, stripe_size)}));
        };
        const int no = NOT_OPENABLE;
        CPPUNIT_ASSERT(flags_of("control", two(4, 4)) == std::vector<int>({0}));
        CPPUNIT_ASSERT(flags_of("a gap", two(5, 3)) == std::vector<int>({no}));
        CPPUNIT_ASSERT(flags_of("a large gap", two(uint64_t(1) << 40, 4)) ==
            std::vector<int>({no}));
        CPPUNIT_ASSERT(
            flags_of("mapped twice", two(3, 4)) == std::vector<int>({no}));
        CPPUNIT_ASSERT(
            flags_of("both from 0", two(0, 4)) == std::vector<int>({no}));
        CPPUNIT_ASSERT(flags_of("striped control", two(4, 4, "128")) ==
            std::vector<int>({0}));
        CPPUNIT_ASSERT(flags_of("stripe size 0", two(4, 4, "0")) ==
            std::vector<int>({no}));
        // The first segment is missing: the volume starts at extent 4.
        CPPUNIT_ASSERT(flags_of("no first segment",
                           vg_on_pv0(lv_section("a", lv_id(1),
                               {segment(1, 4, 4, {{"pv0", 4}})}))) ==
            std::vector<int>({no}));
    }

    // Two volumes of one name or one identifier, and two physical volumes
    // of one name or one identifier: which is meant is not known, so the
    // volumes of that name or identifier, and those on such a physical
    // volume, are flagged. The rest of the volume group is usable.
    void names_and_identifiers_used_twice()
    {
        const int no = NOT_OPENABLE;
        Opened o = open_text("volume name",
            vg_on_pv0(linear_lv("a", 1, 0, 2) + linear_lv("b", 2, 2, 2) +
                linear_lv("a", 3, 4, 2)));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT(o.names == std::vector<std::string>({"a", "b", "a"}));
        CPPUNIT_ASSERT(o.flags == std::vector<int>({no, 0, no}));

        CPPUNIT_ASSERT(
            flags_of("volume identifier",
                vg_on_pv0(linear_lv("a", 1, 0, 2) + linear_lv("b", 2, 2, 2) +
                    linear_lv("c", 2, 4, 2) + linear_lv("d", 4, 6, 2))) ==
            std::vector<int>({0, no, no, 0}));

        // pv0 is in the metadata twice; "c" is on pv1, which is not a
        // member, and stays flagged for that.
        const std::string lvs = linear_lv("a", 1, 0, 2) +
            linear_lv("b", 2, 2, 2) +
            lv_section("c", lv_id(3), {segment(1, 0, 2, {{"pv1", 0}})});
        CPPUNIT_ASSERT(flags_of("control",
                           vg_text(pv_section("pv0", PV0_ID, 8) +
                                   pv_section("pv1", OTHER_PV_ID, 8),
                               lvs)) == std::vector<int>({0, 0, no}));
        o = open_text("physical volume name",
            vg_text(pv_section("pv0", PV0_ID, 8) +
                    pv_section("pv0", OTHER_PV_ID, 8) +
                    pv_section("pv1", OTHER_PV_ID, 8),
                lvs));
        CPPUNIT_ASSERT(o.opened);
        CPPUNIT_ASSERT_EQUAL(uint64_t(24 * 2048), o.num_blocks);
        CPPUNIT_ASSERT(o.flags == std::vector<int>({no, no, no}));
        // The same with the member's own section second.
        CPPUNIT_ASSERT(flags_of("physical volume name, the member second",
                           vg_text(pv_section("pv0", OTHER_PV_ID, 8) +
                                   pv_section("pv0", PV0_ID, 8),
                               lvs)) == std::vector<int>({no, no, no}));
        // The member's identifier on two physical volumes: it is not
        // known which one the member is.
        CPPUNIT_ASSERT(flags_of("physical volume identifier",
                           vg_text(pv_section("pv0", PV0_ID, 8) +
                                   pv_section("pv1", PV0_ID, 8),
                               lvs)) == std::vector<int>({no, no, no}));
        // An identifier that two other physical volumes share is not the
        // member's concern.
        CPPUNIT_ASSERT(flags_of("other physical volumes' identifier",
                           vg_text(pv_section("pv0", PV0_ID, 8) +
                                   pv_section("pv1", OTHER_PV_ID, 8) +
                                   pv_section("pv2", OTHER_PV_ID, 8),
                               lvs)) == std::vector<int>({0, 0, no}));
    }

    // A volume whose section is not a volume's (no identifier, a segment
    // missing or without its fields, counts that are not borne out, a size
    // past 64 bits) is listed and flagged, with no size; the volumes
    // around it are read as before.
    void damaged_volume_leaves_the_others()
    {
        const std::string good = vg_on_pv0(linear_lv("a", 1, 0, 2) +
            linear_lv("b", 2, 2, 2) + linear_lv("c", 3, 4, 2));
        const std::string b = linear_lv("b", 2, 2, 2);
        const struct {
            const char *what;
            const char *from;
            const char *to;
        } cases[] = {
            {"no identifier", "id = \"", "idx = \""},
            {"no segment_count", "segment_count = 1", "segments = 1"},
            {"a segment too few", "segment_count = 1", "segment_count = 2"},
            {"no extent_count", "extent_count = 2", "extents = 2"},
            {"no type", "type = \"striped\"", "kind = \"striped\""},
            {"a stripe too few", "stripe_count = 1", "stripe_count = 2"},
            {"an area with no extent", "\"pv0\", 2", "\"pv0\""},
            {"a size past 64 bits", "extent_count = 2",
                "extent_count = 18446744073709551615"},
            {"status is a number",
                "status = [\"READ\", \"WRITE\", "
                "\"VISIBLE\"]",
                "status = 7\nsegment_count = 9"},
        };
        for (const auto &c : cases) {
            const Opened o =
                open_text(c.what, replaced(good, b, replaced(b, c.from, c.to)));
            CPPUNIT_ASSERT_MESSAGE(c.what, o.opened);
            CPPUNIT_ASSERT_MESSAGE(
                c.what, o.names == std::vector<std::string>({"a", "b", "c"}));
            const int hidden = std::string(c.what) == "status is a number"
                ? int(TSK_POOL_VOLUME_FLAG_HIDDEN)
                : 0;
            CPPUNIT_ASSERT_MESSAGE(c.what,
                o.flags == std::vector<int>({0, NOT_OPENABLE | hidden, 0}));
        }
        // What is in the place of a volume and is no section is not a list
        // of volumes at all.
        CPPUNIT_ASSERT(
            !open_text("no section", replaced(good, "b {", "b = 1\nbb {"))
                .opened);
    }

    // tsk_pool_open_img with no members, or fewer: NULL with a TSK error.
    void number_of_members_that_is_none()
    {
        const ImgPtr img = open_path(pooltest::data_path("lvm/wrapped.img"));
        TSK_IMG_INFO *const imgs[] = {img.get()};
        const TSK_OFF_T offsets[] = {0};
        for (const int count : {0, -1, -1000000, INT_MIN}) {
            for (const TSK_POOL_TYPE_ENUM type :
                {TSK_POOL_TYPE_LVM, TSK_POOL_TYPE_DETECT}) {
                tsk_error_reset();
                const TSK_POOL_INFO *pool = nullptr;
                bool threw = false;
                try {
                    pool = tsk_pool_open_img(count, imgs, offsets, type);
                }
                catch (...) {
                    threw = true;
                }
                const std::string what = std::to_string(count);
                CPPUNIT_ASSERT_MESSAGE(what, !threw);
                CPPUNIT_ASSERT_MESSAGE(what, pool == nullptr);
                CPPUNIT_ASSERT_MESSAGE(what, last_errno() != 0);
            }
        }
    }

    // The metadata text with characters replaced, pieces removed, repeated
    // and moved, numbers made huge: whatever comes of it is no pool or a
    // pool that can be used.
    void metadata_text_changed_at_random()
    {
        const std::string base = vg_text(
            pv_section("pv0", PV0_ID, 8) + pv_section("pv1", OTHER_PV_ID, 8),
            linear_lv("first", 1, 0, 2) +
                lv_section("second", lv_id(2),
                    {segment(1, 0, 2, {{"pv0", 6}}),
                        segment(2, 2, 2, {{"pv0", 2}, {"pv0", 3}}, "128")}) +
                lv_section(
                    "third", lv_id(3), {segment(1, 0, 1, {{"pv1", 0}})}));
        CPPUNIT_ASSERT(open_text("base", base).opened);
        const std::string alphabet = "{}[]=\",#\n \t'\\-0123456789ae_";
        const char *const numbers[] = {"0", "1", "18446744073709551615",
            "18446744073709551616", "9223372036854775807", "4294967296", "-1",
            "1.5", "36028797018963968"};
        Sequence seq(71);
        unsigned opened = 0;
        for (unsigned round = 0; round < 1500; ++round) {
            std::string text = base;
            const size_t changes = 1 + seq.below(3);
            for (size_t c = 0; c < changes; ++c) {
                const size_t at = seq.below(text.size());
                const size_t len = seq.below(40);
                switch (seq.below(5)) {
                case 0:
                    text[at] = alphabet[seq.below(alphabet.size())];
                    break;
                case 1:
                    text.erase(at, len);
                    break;
                case 2:
                    text.insert(at, text.substr(seq.below(text.size()), len));
                    break;
                case 3: {
                    // The number after the next " = ".
                    const size_t eq = text.find(" = ", at);
                    if (eq != std::string::npos) {
                        const size_t end = text.find('\n', eq);
                        text.replace(eq + 3, end - eq - 3,
                            numbers[seq.below(
                                sizeof(numbers) / sizeof(numbers[0]))]);
                    }
                    break;
                }
                default: {
                    // A whole line again, somewhere else.
                    const size_t start = text.rfind('\n', at);
                    const size_t end = text.find('\n', at);
                    if (start != std::string::npos &&
                        end != std::string::npos) {
                        const std::string line =
                            text.substr(start, end - start);
                        text.insert(seq.below(text.size()), line);
                    }
                    break;
                }
                }
                if (text.empty()) {
                    text = "x";
                }
            }
            if (open_text("round " + std::to_string(round), text).opened) {
                ++opened;
            }
        }
        // Both outcomes happen.
        CPPUNIT_ASSERT(opened > 50);
        CPPUNIT_ASSERT(opened < 1450);
    }

    // The same for the label's sector and the metadata area's header, the
    // checksums put right after each change.
    void label_and_header_changed_at_random()
    {
        const std::string base = small_pv(wrapped_text());
        Sequence seq(6);
        unsigned opened = 0;
        for (unsigned round = 0; round < 1500; ++round) {
            std::string image = base;
            const size_t changes = 1 + seq.below(3);
            for (size_t c = 0; c < changes; ++c) {
                // The label's fields and lists, or the header's.
                const size_t at = seq.below(2) == 0 ? LABEL + 8 + seq.below(160)
                                                    : MDA + 20 + seq.below(60);
                switch (seq.below(3)) {
                case 0:
                    image[at] = static_cast<char>(seq.below(256));
                    break;
                case 1:
                    image[at] = static_cast<char>(0xff);
                    break;
                default:
                    image[at] = static_cast<char>(
                        static_cast<unsigned char>(image[at]) ^
                        (1u << seq.below(8)));
                    break;
                }
            }
            fix_label_crc(image);
            fix_header_crc(image);
            if (open_pv("round " + std::to_string(round), image).opened) {
                ++opened;
            }
        }
        CPPUNIT_ASSERT(opened > 50);
        CPPUNIT_ASSERT(opened < 1450);
    }

    // Each allocation of an open made to fail in turn, until an open goes
    // through with none failing: the open gives a pool or NULL with a TSK
    // error, never an exception. Through each of the C functions that open
    // a pool.
    void allocation_that_fails_in_an_open()
    {
        if (!pooltest::alloc_hook_active()) {
            return; // under a tool that has its own operator new
        }
        const pooltest::FixtureRecord rec = fixture_record("partition");
        const ImgPtr img =
            open_path(pooltest::data_path("lvm/" + rec.pvs[0].image));
        const TSK_OFF_T offset = static_cast<TSK_OFF_T>(rec.pvs[0].offset);
        TSK_VS_INFO *const vs = tsk_vs_open(img.get(), 0, TSK_VS_TYPE_DETECT);
        CPPUNIT_ASSERT(vs != nullptr);
        if (vs == nullptr) {
            return;
        }
        const TSK_VS_PART_INFO *part = vs->part_list;
        while (part != nullptr &&
            static_cast<TSK_OFF_T>(part->start * vs->block_size) != offset) {
            part = part->next;
        }
        CPPUNIT_ASSERT(part != nullptr);
        TSK_IMG_INFO *const imgs[] = {img.get()};

        std::string failure;
        for (unsigned entry = 0; entry < 4 && failure.empty(); ++entry) {
            for (const TSK_POOL_TYPE_ENUM type :
                {TSK_POOL_TYPE_LVM, TSK_POOL_TYPE_DETECT}) {
                unsigned long nth = 0;
                unsigned failed_opens = 0;
                for (;; ++nth) {
                    const TSK_POOL_INFO *pool = nullptr;
                    bool threw = false;
                    tsk_error_reset();
                    pooltest::alloc_fail_at(nth);
                    try {
                        switch (entry) {
                        case 0:
                            pool =
                                tsk_pool_open_img_sing(img.get(), offset, type);
                            break;
                        case 1:
                            pool = tsk_pool_open_img(1, imgs, &offset, type);
                            break;
                        case 2:
                            pool = tsk_pool_open_sing(part, type);
                            break;
                        default:
                            pool = tsk_pool_open(1, &part, type);
                            break;
                        }
                    }
                    catch (...) {
                        threw = true;
                    }
                    const bool failed = pooltest::alloc_fail_end();
                    const uint32_t error = last_errno();
                    if (pool != nullptr) {
                        if (pool->ctype != TSK_POOL_TYPE_LVM ||
                            pool->num_vols !=
                                static_cast<int>(rec.lvs.size())) {
                            failure = "another pool";
                        }
                        tsk_pool_close(pool);
                    }
                    else if (!threw && error == 0) {
                        failure = "NULL with no error";
                    }
                    else {
                        ++failed_opens;
                    }
                    if (threw) {
                        failure = "an exception";
                    }
                    if (!failure.empty()) {
                        failure += ": entry " + std::to_string(entry) +
                            ", type " + std::to_string(type) + ", allocation " +
                            std::to_string(nth);
                        break;
                    }
                    if (!failed) {
                        break; // no allocation left to fail
                    }
                }
                // The open makes allocations, and failing one fails it.
                if (failure.empty() && (nth < 10 || failed_opens < 10)) {
                    failure = "only " + std::to_string(nth) + " allocations, " +
                        std::to_string(failed_opens) + " failed opens";
                }
            }
        }
        tsk_vs_close(vs);
        CPPUNIT_ASSERT_MESSAGE(failure, failure.empty());
    }

  private:
    static pooltest::FixtureRecord fixture_record(const std::string &name)
    {
        pooltest::FixtureRecord rec;
        std::string error;
        const bool read = pooltest::read_fixture_record(
            pooltest::data_path("lvm/" + name + ".volumes"), rec, error);
        CPPUNIT_ASSERT_MESSAGE(error, read);
        return rec;
    }
};

CPPUNIT_TEST_SUITE_REGISTRATION(LvmHardeningTest);
