/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file lvm2_pool_compat.hpp
 * \internal
 * The native LVM2 pool: a volume group read from the metadata on its
 * physical volumes, with no library. Unrelated to the libvslvm wrapper in
 * tsk_lvm.hpp and lvm_pool_compat.hpp, which nothing uses.
 */
#pragma once

#include "lvm2_metadata.hpp"
#include "pool_compat.hpp"

#include <string>
#include <vector>

class LVM2Pool : public TSKPool {
  public:
    /// Throws std::runtime_error if the members are not a volume group.
    LVM2Pool(std::vector<img_t> &&imgs);

    // Not copyable because of the TSK_IMG_INFO pointer
    LVM2Pool(const LVM2Pool &) = delete;
    LVM2Pool &operator=(const LVM2Pool &) = delete;

    /// Raw bytes of the physical volume.
    ssize_t read(
        uint64_t address, char *buf, size_t buf_size) const noexcept final;

    const LVM2VolumeGroup &volume_group() const noexcept
    {
        return _vg;
    }

    /// True if every segment of the volume is linear (one stripe; striped
    /// segments are not read yet), lies on the physical volume of this pool
    /// and fits it, and every byte of the volume has an image offset.
    bool openable(const LVM2LogicalVolume &lv) const;

    /// Reads `len` bytes at byte `offset` of an openable logical volume.
    /// Returns the number of bytes read, fewer at the end of the volume or
    /// where the image ends, or -1 with a TSK error if none can be read.
    ssize_t read_volume(const LVM2LogicalVolume &lv, uint64_t offset, char *buf,
        size_t len) const;

  protected:
    bool load_volume_group(const LVM2Label &label);

    /// Size of an extent, and of an openable volume, in bytes.
    uint64_t extent_bytes() const noexcept
    {
        return _vg.extent_size * LVM2_SECTOR_SIZE;
    }
    uint64_t volume_bytes(const LVM2LogicalVolume &lv) const noexcept
    {
        return lv.extent_count * extent_bytes();
    }
    /// Where the member's first extent starts on it, in bytes.
    uint64_t pe_start_bytes() const noexcept
    {
        return _member_pv->pe_start * LVM2_SECTOR_SIZE;
    }

    TSK_IMG_INFO *_img;
    /// Start of the physical volume within the image
    TSK_OFF_T _offset;
    LVM2VolumeGroup _vg;
    /// The member's section in the metadata's physical_volumes, or NULL
    const LVM2PhysicalVolume *_member_pv = nullptr;
};

class LVM2PoolCompat : public TSKPoolCompat<LVM2Pool> {
    void init_volumes();

  public:
    template <typename... Args>
    LVM2PoolCompat(Args &&...args)
        : TSKPoolCompat<LVM2Pool>(
              TSK_POOL_TYPE_LVM, std::forward<Args>(args)...)
    {
        init_volumes();
    }

    uint8_t poolstat(FILE *hFile) const noexcept;
    TSK_IMG_INFO *getImageInfo(
        const TSK_POOL_INFO *pool_info, TSK_DADDR_T pvol_block) noexcept;
};
