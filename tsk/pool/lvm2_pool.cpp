/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file lvm2_pool.cpp
 * The native LVM2 pool: opening a volume group from a physical volume and
 * listing its logical volumes.
 */
#include "lvm2_pool_compat.hpp"

#include "../base/tsk_base_i.h"
#include "../img/tsk_img.h"

#include <climits>
#include <new>
#include <stdexcept>
#include <tuple>

namespace {

// An identifier of the text metadata ("abcdef-ghij-...") without its
// dashes, as a label writes it.
std::string
without_dashes(const std::string &id)
{
    std::string out;
    for (const char c : id) {
        if (c != '-') {
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

LVM2Pool::LVM2Pool(std::vector<img_t> &&imgs)
    : TSKPool(std::forward<std::vector<img_t>>(imgs))
{
    if (_members.size() != 1) {
        throw std::runtime_error(
            "Only single physical volume LVM pools are currently supported");
    }
    std::tie(_img, _offset) = _members[0];

    LVM2Label label;
    if (_img == nullptr || !lvm2_read_label(_img, _offset, label)) {
        throw std::runtime_error("Unable to open LVM handle");
    }
    // The C entry points catch std::runtime_error only.
    bool loaded = false;
    try {
        loaded = load_volume_group(label);
    }
    catch (const std::bad_alloc &) {
        loaded = false;
    }
    if (!loaded) {
        throw std::runtime_error("Unable to retrieve LVM volume group");
    }
}

// Reads the volume group from the physical volume's metadata areas (the
// text with the highest sequence number) and sets the pool's sizes. Returns
// false if there is no valid metadata or its sizes don't fit.
bool
LVM2Pool::load_volume_group(const LVM2Label &label)
{
    bool found = false;
    for (const LVM2Area &area : label.metadata_areas) {
        std::string text;
        LVM2VolumeGroup vg;
        if (lvm2_read_metadata_text(_img, _offset, area, text) &&
            lvm2_parse_metadata(text, vg) && (!found || vg.seqno > _vg.seqno)) {
            _vg = std::move(vg);
            found = true;
        }
    }
    if (!found) {
        return false;
    }

    for (const LVM2PhysicalVolume &pv : _vg.pvs) {
        if (without_dashes(pv.id) == label.pv_uuid) {
            _member_pv = &pv;
            break;
        }
    }

    // The volume group's size: every extent of every physical volume.
    uint64_t extents = 0;
    for (const LVM2PhysicalVolume &pv : _vg.pvs) {
        if (pv.pe_count > UINT64_MAX - extents) {
            return false;
        }
        extents += pv.pe_count;
    }
    if (extents > UINT64_MAX / _vg.extent_size || _vg.lvs.size() > INT_MAX) {
        return false;
    }
    for (const LVM2LogicalVolume &lv : _vg.lvs) {
        if (lv.extent_count > UINT64_MAX / _vg.extent_size) {
            return false;
        }
    }

    _block_size = LVM2_SECTOR_SIZE;
    _dev_block_size = _img->sector_size;
    _num_blocks = extents * _vg.extent_size;
    _num_vols = static_cast<int>(_vg.lvs.size());
    return true;
}

bool
LVM2Pool::openable(const LVM2LogicalVolume &lv) const
{
    if (lv.segments.empty()) {
        return false;
    }
    uint64_t next_extent = 0;
    for (const LVM2Segment &seg : lv.segments) {
        const uint64_t stripes = seg.stripes.size();
        if ((seg.type != "striped" && seg.type != "linear") || stripes == 0 ||
            seg.start_extent != next_extent ||
            seg.extent_count % stripes != 0 ||
            (stripes > 1 && seg.stripe_size == 0)) {
            return false;
        }
        next_extent += seg.extent_count;
        const uint64_t per_stripe = seg.extent_count / stripes;
        for (const LVM2Stripe &stripe : seg.stripes) {
            // The one member is the only physical volume there is to read.
            if (_member_pv == nullptr || stripe.pv_name != _member_pv->name ||
                stripe.start_extent > _member_pv->pe_count ||
                per_stripe > _member_pv->pe_count - stripe.start_extent) {
                return false;
            }
        }
    }
    return true;
}

ssize_t
LVM2Pool::read(uint64_t address, char *buf, size_t buf_size) const noexcept
{
    return tsk_img_read(_img, address + _offset, buf, buf_size);
}

void
LVM2PoolCompat::init_volumes()
try {
    if (_info.num_vols == 0) {
        return;
    }
    _info.vol_list = new TSK_POOL_VOLUME_INFO[_info.num_vols]();

    int i = 0;
    TSK_POOL_VOLUME_INFO *last = nullptr;

    for (const LVM2LogicalVolume &lv : volume_group().lvs) {
        auto &vinfo = _info.vol_list[i];

        vinfo.tag = TSK_POOL_VOL_INFO_TAG;
        vinfo.index = i;
        // The pool volume number of get_img_info and the tools' -B, where
        // 0 means no pool.
        vinfo.block = static_cast<uint64_t>(i) + 1;
        vinfo.num_blocks = lv.extent_count * volume_group().extent_size;
        vinfo.prev = last;
        if (vinfo.prev != nullptr) {
            vinfo.prev->next = &vinfo;
        }

        vinfo.desc = new char[lv.name.size() + 1];
        lv.name.copy(vinfo.desc, lv.name.size());
        vinfo.desc[lv.name.size()] = '\x00';

        if (!lv.visible) {
            vinfo.flags |= TSK_POOL_VOLUME_FLAG_HIDDEN;
        }
        if (!openable(lv)) {
            vinfo.flags |= TSK_POOL_VOLUME_FLAG_NOT_OPENABLE;
        }

        i++;
        last = &vinfo;
    }
}
catch (const std::bad_alloc &) {
    // The C entry points catch std::runtime_error only; ~TSKPoolCompat
    // frees what was allocated.
    throw std::runtime_error("Unable to retrieve LVM volume group");
}

uint8_t
LVM2PoolCompat::poolstat(FILE *hFile) const noexcept
try {
    tsk_fprintf(hFile, "POOL CONTAINER INFORMATION\n");
    tsk_fprintf(hFile, "--------------------------------------------\n\n");
    tsk_fprintf(hFile, "Volume group %s\n", volume_group().id.c_str());
    tsk_fprintf(hFile, "==============================================\n");
    tsk_fprintf(hFile, "Type: LVM\n");

    for (const LVM2LogicalVolume &lv : volume_group().lvs) {
        tsk_fprintf(hFile, "|\n");
        tsk_fprintf(hFile, "+-> Volume %s\n", lv.id.c_str());
        tsk_fprintf(hFile, "|   ===========================================\n");
        tsk_fprintf(hFile, "|   Name: %s\n", lv.name.c_str());
    }
    return 0;
}
catch (const std::exception &e) {
    tsk_error_reset();
    tsk_error_set_errno(TSK_ERR_POOL_GENPOOL);
    tsk_error_set_errstr("%s", e.what());
    return 1;
}

TSK_IMG_INFO *
LVM2PoolCompat::getImageInfo(
    const TSK_POOL_INFO *, TSK_DADDR_T pvol_block) noexcept
{
    tsk_error_reset();
    // pvol_block is the logical volume's index + 1.
    if (pvol_block == 0 || pvol_block > volume_group().lvs.size()) {
        tsk_error_set_errno(TSK_ERR_POOL_ARG);
        return nullptr;
    }
    // No volume is readable yet.
    tsk_error_set_errno(TSK_ERR_POOL_GENPOOL);
    return nullptr;
}
