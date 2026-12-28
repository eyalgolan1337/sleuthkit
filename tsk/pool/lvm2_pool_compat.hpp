/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file lvm2_pool_compat.hpp
 * \internal
 * The native LVM2 pool: a volume group read from the metadata on its
 * physical volumes (the members), with no library. Unrelated to the libvslvm wrapper in
 * tsk_lvm.hpp and lvm_pool_compat.hpp, which nothing uses.
 */
#pragma once

#include "lvm2_metadata.hpp"
#include "pool_compat.hpp"

#include <string>
#include <vector>

class LVM2Pool : public TSKPool {
  public:
    /// The members are physical volumes of one volume group, in any order;
    /// not all of them need to be there. Throws std::runtime_error if they
    /// are not.
    LVM2Pool(std::vector<img_t> &&imgs);

    // Not copyable because of the TSK_IMG_INFO pointer
    LVM2Pool(const LVM2Pool &) = delete;
    LVM2Pool &operator=(const LVM2Pool &) = delete;

    /// Raw bytes of the first member.
    ssize_t read(
        uint64_t address, char *buf, size_t buf_size) const noexcept final;

    const LVM2VolumeGroup &volume_group() const noexcept
    {
        return _vg;
    }

    /// True if the volume (one of volume_group().lvs) can be read: every
    /// segment is linear or striped and can be mapped (it has extents,
    /// they divide into its stripes, and each stripe's area into whole
    /// stripe units), every area lies on a physical volume that is a member
    /// of this pool and fits it, every byte of the volume has an image
    /// offset, and the metadata leaves no doubt about it: no other volume
    /// has its name or its identifier, and none of its areas shares an
    /// extent with another area.
    bool openable(const LVM2LogicalVolume &lv) const noexcept;

    /// Reads `len` bytes at byte `offset` of an openable logical volume.
    /// Returns the number of bytes read, fewer at the end of the volume or
    /// where the image ends, or -1 with a TSK error if none can be read.
    ssize_t read_volume(const LVM2LogicalVolume &lv, uint64_t offset, char *buf,
        size_t len) const;

    /// The pool of an open LVM pool (ctype TSK_POOL_TYPE_LVM), or NULL for
    /// any other pool.
    static const LVM2Pool *of(const TSK_POOL_INFO *pool) noexcept;

    /// The byte offsets of the members given to the constructor that are
    /// in the first member's image, in the order they were given: the
    /// first is the pool's offset. Opened at these offsets of that image,
    /// in this order, the pool is the same again.
    std::vector<TSK_OFF_T> member_offsets() const;

    /// The logical volume of a pool volume number (TSK_POOL_VOLUME_INFO
    /// block: index + 1 in volume_group().lvs), or NULL if there is none.
    const LVM2LogicalVolume *volume(TSK_DADDR_T block) const noexcept
    {
        return block == 0 || block > _vg.lvs.size() ? nullptr
                                                    : &_vg.lvs[block - 1];
    }

  protected:
    /// A member of the pool: a physical volume of the metadata and where
    /// it is.
    struct Member {
        const LVM2PhysicalVolume *pv;
        TSK_IMG_INFO *img;
        TSK_OFF_T offset; ///< Start of the physical volume within the image
        /// Where its first extent starts on it, in bytes.
        uint64_t pe_start_bytes() const noexcept
        {
            return pv->pe_start * LVM2_SECTOR_SIZE;
        }
    };

    bool load_volume_group(const std::vector<LVM2Label> &labels);
    /// What openable() says of a volume, but for the doubts that only
    /// show with the other volumes.
    bool mappable(const LVM2LogicalVolume &lv) const;
    /// Sets _openable for every volume.
    void find_openable();
    /// The member that is the physical volume of this section name in the
    /// metadata, or NULL if that one was not given.
    const Member *find_member(const std::string &pv_name) const;

    /// Size of an extent, and of an openable volume, in bytes.
    uint64_t extent_bytes() const noexcept
    {
        return _vg.extent_size * LVM2_SECTOR_SIZE;
    }
    uint64_t volume_bytes(const LVM2LogicalVolume &lv) const noexcept
    {
        return lv.extent_count * extent_bytes();
    }

    /// The first member: its offset is the pool's.
    TSK_IMG_INFO *_img;
    TSK_OFF_T _offset;
    LVM2VolumeGroup _vg;
    /// The members that the metadata lists as physical volumes, each
    /// once and under a name of its own.
    std::vector<Member> _present;
    /// For each volume of _vg.lvs, whether it can be read.
    std::vector<bool> _openable;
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
