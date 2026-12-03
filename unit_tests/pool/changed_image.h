/*
 * Changed copies of Fixture images for the pool unit tests: read a Fixture
 * image whole, change it in memory, write it to the test data directory for
 * the length of a test. And disks put together from Fixture images: two
 * volume groups in four partitions (LvmDisk), the striped volume group in
 * two (StripedDisk).
 */
#ifndef TSK_UNIT_TESTS_POOL_CHANGED_IMAGE_H
#define TSK_UNIT_TESTS_POOL_CHANGED_IMAGE_H

#include "pool_test_data.h"

#include <cppunit/extensions/HelperMacros.h>

#include <tsk/libtsk.h>

#include <unistd.h>

#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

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

// A disk with a DOS partition table (at most four partitions), each
// partition some content (a multiple of 512 bytes) at a byte offset, in
// increasing order. Type 0x8e (Linux LVM), no CHS addresses.
inline std::string
dos_disk_of(const std::vector<std::pair<std::string, uint64_t>> &partitions)
{
    CPPUNIT_ASSERT(partitions.size() <= 4);
    std::string disk(512, '\0');
    for (size_t n = 0; n < partitions.size(); ++n) {
        const uint64_t offset = partitions[n].second;
        const std::string &pv = partitions[n].first;
        CPPUNIT_ASSERT(pv.size() % 512 == 0);
        CPPUNIT_ASSERT(disk.size() <= offset);
        disk.resize(offset, '\0');
        disk += pv;
        // The partition's entry: type, first sector and number of sectors.
        const size_t entry = 446 + 16 * n;
        disk[entry + 4] = static_cast<char>(0x8e);
        const uint32_t first = static_cast<uint32_t>(offset / 512);
        const uint32_t count = static_cast<uint32_t>(pv.size() / 512);
        for (unsigned i = 0; i < 4; ++i) {
            disk[entry + 8 + i] = static_cast<char>(first >> (8 * i));
            disk[entry + 12 + i] = static_cast<char>(count >> (8 * i));
        }
    }
    disk[510] = static_cast<char>(0x55);
    disk[511] = static_cast<char>(0xaa);
    return disk;
}

// The same, each partition a Fixture image (a path in the test data
// directory) copied whole.
inline std::string
dos_disk(const std::vector<std::pair<std::string, uint64_t>> &partitions)
{
    std::vector<std::pair<std::string, uint64_t>> contents;
    contents.reserve(partitions.size());
    for (const auto &partition : partitions) {
        contents.emplace_back(
            read_file(data_path(partition.first)), partition.second);
    }
    return dos_disk_of(contents);
}

// A disk with a DOS partition table whose four partitions are the physical
// volumes of two volume groups, out of order: the fixtures "spanning"
// (volumes onpv0, span on both members, onpv1) and "nomda" (onpv0, onpv1;
// pv1 has no metadata area), each Fixture image copied whole into its
// partition. In the test data directory until the test ends.
//
//   partition 0, at 1 MiB:  spanning-pv1
//   partition 1, at 18 MiB: nomda-pv1 (no metadata area)
//   partition 2, at 27 MiB: spanning-pv0
//   partition 3, at 44 MiB: nomda-pv0
class LvmDisk {
  public:
    LvmDisk() : image_("disk.img", content(nullptr)) {}

    // The disk with `change` applied to the content of each partition
    // (0 to 3) before it is put in place.
    explicit LvmDisk(const std::function<void(unsigned, std::string &)> &change)
        : image_("disk.img", content(&change))
    {}

    const std::string &path() const
    {
        return image_.path();
    }

    // The byte offset of partition `n` (0 to 3).
    static uint64_t offset(unsigned n)
    {
        static const uint64_t mib[] = {1, 18, 27, 44};
        return mib[n] << 20;
    }

    // Partition `n` (0 to 3) in the disk's volume system.
    static const TSK_VS_PART_INFO *partition(const TSK_VS_INFO *vs, unsigned n)
    {
        for (const TSK_VS_PART_INFO *part = vs->part_list; part != nullptr;
            part = part->next) {
            if ((part->flags & TSK_VS_PART_FLAG_ALLOC) != 0 &&
                uint64_t(part->start) * vs->block_size == offset(n)) {
                return part;
            }
        }
        CPPUNIT_FAIL("partition " + std::to_string(n));
        return nullptr;
    }

  private:
    static std::string content(
        const std::function<void(unsigned, std::string &)> *change)
    {
        const char *const images[] = {"lvm/spanning-pv1.img",
            "lvm/nomda-pv1.img", "lvm/spanning-pv0.img", "lvm/nomda-pv0.img"};
        std::vector<std::pair<std::string, uint64_t>> partitions;
        for (unsigned n = 0; n < 4; ++n) {
            std::string pv = read_file(data_path(images[n]));
            if (change != nullptr) {
                (*change)(n, pv);
            }
            partitions.emplace_back(std::move(pv), offset(n));
        }
        return dos_disk_of(partitions);
    }

    ChangedImage image_;
};

// A disk with a DOS partition table whose two partitions are the physical
// volumes of the fixture "striped" (volumes stripe64k, stripe4k, mixed),
// the second one first: striped-pv1 at 1 MiB, striped-pv0 at 23 MiB. In
// the test data directory until the test ends.
class StripedDisk {
  public:
    StripedDisk()
        : image_("striped-disk.img",
              dos_disk({{"lvm/striped-pv1.img", 1 << 20},
                  {"lvm/striped-pv0.img", 23 << 20}}))
    {}

    const std::string &path() const
    {
        return image_.path();
    }

  private:
    ChangedImage image_;
};

} // namespace pooltest

#endif
