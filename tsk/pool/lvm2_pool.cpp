/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file lvm2_pool.cpp
 * The native LVM2 pool: opening a volume group from its physical volumes,
 * listing its logical volumes and reading them through pool images.
 */
#include "lvm2_pool_compat.hpp"

#include "../base/tsk_base_i.h"
#include "../img/pool.hpp"
#include "../img/tsk_img_i.h"

#include <algorithm>
#include <climits>
#include <functional>
#include <map>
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
    if (_members.empty()) {
        throw std::runtime_error("Unable to open LVM handle");
    }
    std::tie(_img, _offset) = _members[0];

    // The C entry points catch std::runtime_error only.
    bool loaded = false;
    try {
        std::vector<LVM2Label> labels(_members.size());
        for (size_t i = 0; i < _members.size(); ++i) {
            if (_members[i].first == nullptr ||
                !lvm2_read_label(
                    _members[i].first, _members[i].second, labels[i])) {
                throw std::runtime_error("Unable to open LVM handle");
            }
        }
        loaded = load_volume_group(labels);
    }
    catch (const std::bad_alloc &) {
        loaded = false;
    }
    if (!loaded) {
        throw std::runtime_error("Unable to retrieve LVM volume group");
    }
}

// Reads the volume group from the members' metadata areas (the text with
// the highest sequence number), matches each member to its physical volume
// in it and sets the pool's sizes. Returns false if there is no valid
// metadata, the members are not physical volumes of one volume group, each
// once, or the sizes don't fit.
bool
LVM2Pool::load_volume_group(const std::vector<LVM2Label> &labels)
{
    bool found = false;
    std::string group; // the volume group the members' metadata names
    std::vector<bool> has_metadata(labels.size(), false);
    for (size_t i = 0; i < labels.size(); ++i) {
        // Of one member's metadata areas, the newest text counts.
        LVM2VolumeGroup newest;
        for (const LVM2Area &area : labels[i].metadata_areas) {
            std::string text;
            LVM2VolumeGroup vg;
            if (lvm2_read_metadata_text(
                    _members[i].first, _members[i].second, area, text) &&
                lvm2_parse_metadata(text, vg) &&
                (!has_metadata[i] || vg.seqno > newest.seqno)) {
                newest = std::move(vg);
                has_metadata[i] = true;
            }
        }
        if (!has_metadata[i]) {
            continue;
        }
        if (found && newest.id != group) {
            return false;
        }
        group = newest.id;
        if (!found || newest.seqno > _vg.seqno) {
            _vg = std::move(newest);
        }
        found = true;
    }
    if (!found) {
        return false;
    }

    // A name or an identifier that two physical volumes of the metadata
    // have does not say which one is meant: neither is a member.
    std::map<std::string, unsigned> pv_names;
    std::map<std::string, unsigned> pv_ids;
    for (const LVM2PhysicalVolume &pv : _vg.pvs) {
        ++pv_names[pv.name];
        ++pv_ids[without_dashes(pv.id)];
    }

    for (size_t i = 0; i < labels.size(); ++i) {
        const LVM2PhysicalVolume *pv = nullptr;
        for (const LVM2PhysicalVolume &candidate : _vg.pvs) {
            if (without_dashes(candidate.id) == labels[i].pv_uuid) {
                pv = &candidate;
                break;
            }
        }
        if (pv != nullptr &&
            (pv_names[pv->name] > 1 || pv_ids[labels[i].pv_uuid] > 1)) {
            continue;
        }
        if (pv == nullptr) {
            // A member that has metadata of this volume group, which the
            // newest no longer lists, holds none of its volumes. One
            // without metadata is known by its identifier only.
            if (has_metadata[i]) {
                continue;
            }
            return false;
        }
        if (find_member(pv->name) != nullptr) {
            return false;
        }
        _present.push_back({pv, _members[i].first, _members[i].second});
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
    for (LVM2LogicalVolume &lv : _vg.lvs) {
        // A size in sectors past 64 bits: listed with no segments.
        if (lv.extent_count > UINT64_MAX / _vg.extent_size) {
            lv.segments.clear();
            lv.extent_count = 0;
        }
    }

    _block_size = LVM2_SECTOR_SIZE;
    _dev_block_size = _img->sector_size;
    _num_blocks = extents * _vg.extent_size;
    _num_vols = static_cast<int>(_vg.lvs.size());
    find_openable();
    return true;
}

void
LVM2Pool::find_openable()
{
    _openable.assign(_vg.lvs.size(), false);
    std::map<std::string, unsigned> names;
    std::map<std::string, unsigned> ids;
    for (const LVM2LogicalVolume &lv : _vg.lvs) {
        ++names[lv.name];
        ++ids[without_dashes(lv.id)];
    }

    // Every area of every volume: extents of a physical volume.
    struct Area {
        const std::string *pv_name;
        uint64_t start;
        uint64_t end;
        size_t lv;
    };
    std::vector<Area> areas;
    for (size_t i = 0; i < _vg.lvs.size(); ++i) {
        const LVM2LogicalVolume &lv = _vg.lvs[i];
        _openable[i] = names[lv.name] == 1 && ids[without_dashes(lv.id)] == 1 &&
            mappable(lv);
        for (const LVM2Segment &seg : lv.segments) {
            const uint64_t stripes = seg.stripes.size();
            if (stripes == 0 || seg.extent_count == 0) {
                continue;
            }
            // Rounded up, for a segment that does not divide.
            const uint64_t extents = (seg.extent_count - 1) / stripes + 1;
            for (const LVM2Stripe &stripe : seg.stripes) {
                const uint64_t end = extents > UINT64_MAX - stripe.start_extent
                    ? UINT64_MAX
                    : stripe.start_extent + extents;
                areas.push_back({&stripe.pv_name, stripe.start_extent, end, i});
            }
        }
    }
    // In the order of their first extents, an area that starts before the
    // end of one before it shares an extent with the one of those that
    // ends last.
    std::sort(areas.begin(), areas.end(), [](const Area &a, const Area &b) {
        const int order = a.pv_name->compare(*b.pv_name);
        return order != 0 ? order < 0 : a.start < b.start;
    });
    const Area *last = nullptr;
    for (const Area &area : areas) {
        if (last != nullptr && *last->pv_name == *area.pv_name) {
            if (area.start < last->end) {
                _openable[area.lv] = false;
                _openable[last->lv] = false;
            }
            if (area.end <= last->end) {
                continue;
            }
        }
        last = &area;
    }
}

const LVM2Pool::Member *
LVM2Pool::find_member(const std::string &pv_name) const
{
    for (const Member &member : _present) {
        if (member.pv->name == pv_name) {
            return &member;
        }
    }
    return nullptr;
}

bool
LVM2Pool::openable(const LVM2LogicalVolume &lv) const noexcept
{
    // Only a volume of _vg.lvs has an answer.
    const std::less<const LVM2LogicalVolume *> before;
    const LVM2LogicalVolume *const first = _vg.lvs.data();
    if (_openable.empty() || before(&lv, first) ||
        before(first + (_openable.size() - 1), &lv)) {
        return false;
    }
    return _openable[static_cast<size_t>(&lv - first)];
}

bool
LVM2Pool::mappable(const LVM2LogicalVolume &lv) const
{
    if (lv.segments.empty() ||
        _vg.extent_size > UINT64_MAX / LVM2_SECTOR_SIZE) {
        return false;
    }
    // Every byte of the volume must have an offset (TSK_OFF_T) in the pool
    // image, and every byte of the extents it uses in its member's image.
    if (lv.extent_count >
        static_cast<uint64_t>(INT64_MAX - _offset) / extent_bytes()) {
        return false;
    }
    uint64_t next_extent = 0;
    for (const LVM2Segment &seg : lv.segments) {
        const uint64_t stripes = seg.stripes.size();
        if ((seg.type != "striped" && seg.type != "linear") || stripes == 0 ||
            seg.extent_count == 0 || seg.start_extent != next_extent ||
            seg.extent_count % stripes != 0) {
            return false;
        }
        next_extent += seg.extent_count;
        // Each stripe is an area of this many extents on its physical
        // volume.
        const uint64_t area_extents = seg.extent_count / stripes;
        if (stripes > 1) {
            // The volume's bytes go to the stripes in turn, stripe_size
            // sectors at a time, and each area holds a whole number of
            // them (as device-mapper's striped target requires).
            if (seg.stripe_size == 0 ||
                seg.stripe_size > UINT64_MAX / LVM2_SECTOR_SIZE ||
                area_extents > UINT64_MAX / extent_bytes() ||
                (area_extents * extent_bytes()) %
                        (seg.stripe_size * LVM2_SECTOR_SIZE) !=
                    0) {
                return false;
            }
        }
        for (const LVM2Stripe &stripe : seg.stripes) {
            const Member *const member = find_member(stripe.pv_name);
            if (member == nullptr ||
                member->pv->pe_start > UINT64_MAX / LVM2_SECTOR_SIZE) {
                return false;
            }
            const uint64_t max_bytes =
                static_cast<uint64_t>(INT64_MAX - member->offset);
            if (member->pe_start_bytes() > max_bytes ||
                stripe.start_extent > member->pv->pe_count ||
                area_extents > member->pv->pe_count - stripe.start_extent ||
                stripe.start_extent + area_extents >
                    (max_bytes - member->pe_start_bytes()) / extent_bytes()) {
                return false;
            }
        }
    }
    return true;
}

ssize_t
LVM2Pool::read_volume(
    const LVM2LogicalVolume &lv, uint64_t offset, char *buf, size_t len) const
{
    const uint64_t extent_bytes = this->extent_bytes();
    const uint64_t size = volume_bytes(lv);
    if (offset >= size) {
        tsk_error_reset();
        tsk_error_set_errno(TSK_ERR_IMG_READ_OFF);
        return -1;
    }
    if (len > size - offset) {
        len = static_cast<size_t>(size - offset);
    }

    // The segments are in order and contiguous from extent 0 (openable).
    auto seg = std::upper_bound(lv.segments.begin(), lv.segments.end(),
        offset / extent_bytes, [](uint64_t extent, const LVM2Segment &s) {
            return extent < s.start_extent;
        });
    --seg;

    size_t done = 0;
    while (done < len) {
        const uint64_t pos = offset + done;
        while (pos >= (seg->start_extent + seg->extent_count) * extent_bytes) {
            ++seg;
        }
        const uint64_t in_seg = pos - seg->start_extent * extent_bytes;
        // Which stripe's area pos is in, where in it, and how many bytes
        // from there on are in that area in a row.
        size_t area_index = 0;
        uint64_t in_area = in_seg;
        uint64_t area_run = seg->extent_count * extent_bytes - in_seg;
        const uint64_t stripes = seg->stripes.size();
        if (stripes > 1) {
            const uint64_t unit_bytes = seg->stripe_size * LVM2_SECTOR_SIZE;
            const uint64_t unit = in_seg / unit_bytes;
            const uint64_t in_unit = in_seg % unit_bytes;
            area_index = static_cast<size_t>(unit % stripes);
            in_area = unit / stripes * unit_bytes + in_unit;
            area_run = unit_bytes - in_unit;
        }
        // Openable: each stripe's physical volume is a member.
        const LVM2Stripe &area = seg->stripes[area_index];
        const Member *const member = find_member(area.pv_name);
        const size_t chunk =
            static_cast<size_t>(std::min<uint64_t>(len - done, area_run));
        const uint64_t pv_pos = member->pe_start_bytes() +
            area.start_extent * extent_bytes + in_area;
        const ssize_t n = tsk_img_read(member->img,
            member->offset + static_cast<TSK_OFF_T>(pv_pos), buf + done, chunk);
        if (n < 0) {
            return done > 0 ? static_cast<ssize_t>(done) : -1;
        }
        done += static_cast<size_t>(n);
        if (static_cast<size_t>(n) < chunk) {
            break;
        }
    }
    return static_cast<ssize_t>(done);
}

const LVM2Pool *
LVM2Pool::of(const TSK_POOL_INFO *pool) noexcept
{
    if (pool == nullptr || pool->tag != TSK_POOL_INFO_TAG ||
        pool->ctype != TSK_POOL_TYPE_LVM || pool->impl == nullptr) {
        return nullptr;
    }
    // tsk_pool_open_img makes every LVM pool an LVM2PoolCompat.
    return static_cast<const TSKPoolCompat<LVM2Pool> *>(pool->impl);
}

std::vector<TSK_OFF_T>
LVM2Pool::member_offsets() const
{
    std::vector<TSK_OFF_T> offsets;
    for (const img_t &member : _members) {
        if (member.first == _img) {
            offsets.push_back(member.second);
        }
    }
    return offsets;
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

namespace {

// The pool image of a logical volume: an IMG_POOL_INFO whose impl is the
// volume's LVM2LogicalVolume in the pool's metadata.

const LVM2Pool &
pool_of(const IMG_POOL_INFO *img)
{
    return *static_cast<const TSKPoolCompat<LVM2Pool> *>(img->pool_info->impl);
}

ssize_t
lvm2_img_read(TSK_IMG_INFO *img_info, TSK_OFF_T offset, char *buf, size_t len)
{
    const auto *img = reinterpret_cast<const IMG_POOL_INFO *>(img_info);
    // Byte 0 of the volume is at the pool's offset.
    const uint64_t start = img->pool_info->img_offset;
    if (offset < 0 || static_cast<uint64_t>(offset) < start) {
        tsk_error_reset();
        tsk_error_set_errno(TSK_ERR_IMG_READ_OFF);
        return -1;
    }
    return pool_of(img).read_volume(
        *static_cast<const LVM2LogicalVolume *>(img->impl),
        static_cast<uint64_t>(offset) - start, buf, len);
}

void
lvm2_img_close(TSK_IMG_INFO *img_info)
{
    // tsk_img_close has released the cache lock.
    tsk_img_free(img_info);
}

void
lvm2_img_imgstat(TSK_IMG_INFO *img_info, FILE *hFile)
{
    tsk_fprintf(hFile, "IMAGE FILE INFORMATION\n");
    tsk_fprintf(hFile, "--------------------------------------------\n");
    tsk_fprintf(hFile, "Image Type:\t\tLVM logical volume\n");
    tsk_fprintf(
        hFile, "\nSize of data in bytes:\t%" PRIdOFF "\n", img_info->size);
}

} // namespace

TSK_IMG_INFO *
LVM2PoolCompat::getImageInfo(
    const TSK_POOL_INFO *pool_info, TSK_DADDR_T pvol_block) noexcept
{
    tsk_error_reset();
    // pvol_block is the logical volume's index + 1.
    if (pvol_block == 0 || pvol_block > volume_group().lvs.size()) {
        tsk_error_set_errno(TSK_ERR_POOL_ARG);
        return nullptr;
    }
    const LVM2LogicalVolume &lv = volume_group().lvs[pvol_block - 1];
    if (!openable(lv)) {
        tsk_error_set_errno(TSK_ERR_POOL_GENPOOL);
        return nullptr;
    }

    auto *img =
        static_cast<IMG_POOL_INFO *>(tsk_img_malloc(sizeof(IMG_POOL_INFO)));
    if (img == nullptr) {
        return nullptr;
    }
    img->pool_info = pool_info;
    img->pvol_block = pvol_block;
    img->impl = const_cast<LVM2LogicalVolume *>(&lv);

    TSK_IMG_INFO *info = &img->img_info;
    info->itype = TSK_IMG_TYPE_POOL;
    info->read = lvm2_img_read;
    info->close = lvm2_img_close;
    info->imgstat = lvm2_img_imgstat;
    // openable() made sure this fits.
    info->size =
        static_cast<TSK_OFF_T>(pool_info->img_offset + volume_bytes(lv));
    info->num_img = _img->num_img;
    info->sector_size = _img->sector_size;
    info->page_size = _img->page_size;
    info->spare_size = _img->spare_size;
    info->images = _img->images;
    tsk_init_lock(&info->cache_lock);
    return info;
}
