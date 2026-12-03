/*
 * Changing LVM Fixture images byte by byte for the pool unit tests: the
 * layout of the fixtures' physical volumes, lvm2's checksum, and the
 * committed metadata text read and replaced. And the handles the tests
 * hold images and pools with.
 */
#ifndef TSK_UNIT_TESTS_POOL_LVM_PATCH_H
#define TSK_UNIT_TESTS_POOL_LVM_PATCH_H

#include "changed_image.h"
#include "pool_test_data.h"

#include <tsk/libtsk.h>

#include <cppunit/extensions/HelperMacros.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>

namespace pooltest {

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

inline ImgPtr
open_path(const std::string &path)
{
    ImgPtr img(tsk_img_open_utf8_sing(path.c_str(), TSK_IMG_TYPE_RAW, 0));
    CPPUNIT_ASSERT_MESSAGE(path, img != nullptr);
    return img;
}

inline uint32_t
last_errno()
{
    return static_cast<uint32_t>(tsk_error_get_errno());
}

// lvm2's calc_crc: CRC-32 (reflected, polynomial 0xEDB88320) from
// 0xf597a6cf, with no final inversion.
inline uint32_t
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

inline uint64_t
le(const std::string &data, size_t at, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = bytes; i-- > 0;) {
        v = (v << 8) | static_cast<unsigned char>(data[at + i]);
    }
    return v;
}

inline void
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

inline RawLocation
raw_location(const std::string &image)
{
    return {le(image, MDA + 40, 8), le(image, MDA + 48, 8)};
}

// The committed metadata text of a fixture's physical volume at offset 0,
// with its final NUL, put together if it wraps.
inline std::string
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
inline void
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

inline std::string
replaced(std::string text, const std::string &from, const std::string &to)
{
    const size_t at = text.find(from);
    CPPUNIT_ASSERT_MESSAGE(from, at != std::string::npos);
    return text.replace(at, from.size(), to);
}

inline void
put_le64(std::string &data, size_t at, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) {
        data[at + i] = static_cast<char>(v >> (8 * i));
    }
}

// Puts the label's checksum right, and the metadata area header's.
inline void
fix_label_crc(std::string &image)
{
    put_le32(image, LABEL + 16, lvm_crc(image, LABEL + 20, 492));
}

inline void
fix_header_crc(std::string &image)
{
    put_le32(image, MDA, lvm_crc(image, MDA + 4, 508));
}

// Where the label of the fixtures' physical volumes has its one metadata
// area's offset and size (the physical volume header is at byte 32 of the
// label: UUID, device size, one data area, an end, the metadata area).
const size_t LABEL_MDA_OFFSET = LABEL + 104;
const size_t LABEL_MDA_SIZE = LABEL + 112;

// A short physical volume with `text` as its committed metadata: the label
// and the metadata area header of the fixture "wrapped", the text right
// after the header, and nothing else (no extents). The header's size of the
// area is made larger if the text needs it.
inline std::string
small_pv(const std::string &text)
{
    std::string image =
        read_file(data_path("lvm/wrapped.img")).substr(0, MDA + 512);
    image += text;
    image.resize((image.size() + 511) / 512 * 512, '\0');
    put_le64(image, MDA + 40, 512);
    put_le64(image, MDA + 48, text.size());
    put_le32(image, MDA + 56, lvm_crc(text, 0, text.size()));
    if (512 + text.size() > MDA_SIZE) {
        put_le64(image, MDA + 32, image.size() - MDA + 512);
    }
    fix_header_crc(image);
    return image;
}

} // namespace pooltest

#endif
