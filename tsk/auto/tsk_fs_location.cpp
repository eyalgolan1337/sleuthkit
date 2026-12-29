/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file tsk_fs_location.cpp
 * TskFsLocation and TskFsHandle: where a file system is, and opening it
 * there again, also in an LVM pool volume.
 */
#include "tsk_fs_location.h"

#include "../img/pool.hpp"
#include "../pool/lvm2_pool_compat.hpp"

#include <new>
#include <utility>

namespace {

struct PoolCloser {
    void operator()(const TSK_POOL_INFO *pool) const
    {
        tsk_pool_close(pool);
    }
};
struct ImgCloser {
    void operator()(TSK_IMG_INFO *img) const
    {
        tsk_img_close(img);
    }
};

void
set_malloc_error()
{
    tsk_error_reset();
    tsk_error_set_errno(TSK_ERR_AUX_MALLOC);
}

} // namespace

TskFsLocation::TskFsLocation()
    : m_poolVolume(false), m_offset(0), m_volume(0), m_ftype(TSK_FS_TYPE_DETECT)
{}

uint8_t
TskFsLocation::fromFs(const TSK_FS_INFO *a_fs, TskFsLocation &a_out)
{
    if (a_fs == NULL || a_fs->tag != TSK_FS_INFO_TAG ||
        a_fs->img_info == NULL) {
        tsk_error_reset();
        tsk_error_set_errno(TSK_ERR_FS_ARG);
        return 1;
    }
    try {
        TskFsLocation loc;
        loc.m_offset = a_fs->offset;
        loc.m_ftype = a_fs->ftype;
        if (a_fs->img_info->itype == TSK_IMG_TYPE_POOL) {
            const IMG_POOL_INFO *pool_img =
                reinterpret_cast<const IMG_POOL_INFO *>(a_fs->img_info);
            const TSK_POOL_INFO *pool = pool_img->pool_info;
            const LVM2Pool *lvm = LVM2Pool::of(pool);
            if (lvm == NULL) {
                tsk_error_reset();
                tsk_error_set_errno(TSK_ERR_POOL_UNSUPTYPE);
                if (pool != NULL) {
                    tsk_error_set_errstr("%d", pool->ctype);
                }
                return 1;
            }
            const TSK_DADDR_T block = pool_img->pvol_block;
            const LVM2LogicalVolume *lv = lvm->volume(block);
            if (lv == NULL) {
                tsk_error_reset();
                tsk_error_set_errno(TSK_ERR_POOL_ARG);
                return 1;
            }
            loc.m_poolVolume = true;
            loc.m_memberOffsets = lvm->member_offsets();
            loc.m_volume = block;
            loc.m_volumeName = lv->name;
            loc.m_volumeId = lv->id;
        }
        a_out = std::move(loc);
        return 0;
    }
    catch (const std::bad_alloc &) {
        set_malloc_error();
        return 1;
    }
}

uint8_t
TskFsLocation::fromPoolVolume(const std::vector<TSK_OFF_T> &a_memberOffsets,
    TSK_DADDR_T a_volume, const std::string &a_volumeName,
    const std::string &a_volumeId, TSK_FS_TYPE_ENUM a_ftype,
    TskFsLocation &a_out)
{
    if (a_memberOffsets.empty() || a_volume == 0) {
        tsk_error_reset();
        tsk_error_set_errno(TSK_ERR_POOL_ARG);
        return 1;
    }
    try {
        TskFsLocation loc;
        loc.m_poolVolume = true;
        loc.m_offset = a_memberOffsets[0];
        loc.m_memberOffsets = a_memberOffsets;
        loc.m_volume = a_volume;
        loc.m_volumeName = a_volumeName;
        loc.m_volumeId = a_volumeId;
        loc.m_ftype = a_ftype;
        a_out = std::move(loc);
        return 0;
    }
    catch (const std::bad_alloc &) {
        set_malloc_error();
        return 1;
    }
}

bool
TskFsLocation::isPoolVolume() const
{
    return m_poolVolume;
}

TSK_OFF_T
TskFsLocation::getOffset() const
{
    return m_offset;
}

const std::vector<TSK_OFF_T> &
TskFsLocation::getMemberOffsets() const
{
    return m_memberOffsets;
}

TSK_DADDR_T
TskFsLocation::getVolumeNumber() const
{
    return m_volume;
}

const std::string &
TskFsLocation::getVolumeName() const
{
    return m_volumeName;
}

const std::string &
TskFsLocation::getVolumeId() const
{
    return m_volumeId;
}

TSK_FS_TYPE_ENUM
TskFsLocation::getFsType() const
{
    return m_ftype;
}

TskFsHandle::TskFsHandle() : m_poolImg(NULL), m_pool(NULL) {}

TskFsHandle::~TskFsHandle()
{
    release();
}

TskFsHandle::TskFsHandle(TskFsHandle &&a_other) noexcept
    : m_fs(std::move(a_other.m_fs)), m_poolImg(a_other.m_poolImg),
      m_pool(a_other.m_pool)
{
    a_other.m_poolImg = NULL;
    a_other.m_pool = NULL;
}

TskFsHandle &
TskFsHandle::operator=(TskFsHandle &&a_other) noexcept
{
    if (this != &a_other) {
        release();
        m_fs = std::move(a_other.m_fs);
        m_poolImg = a_other.m_poolImg;
        m_pool = a_other.m_pool;
        a_other.m_poolImg = NULL;
        a_other.m_pool = NULL;
    }
    return *this;
}

void
TskFsHandle::release() noexcept
{
    // The file system first (TskFsInfo's destructor closes it), then the
    // pool image it is on, then the pool that image reads.
    m_fs.reset();
    tsk_img_close(m_poolImg);
    m_poolImg = NULL;
    tsk_pool_close(m_pool);
    m_pool = NULL;
}

uint8_t
TskFsHandle::adopt(TSK_FS_INFO *a_fs)
{
    if (a_fs == NULL) {
        return 1;
    }
    m_fs.reset(new (std::nothrow) TskFsInfo(a_fs));
    if (!m_fs) {
        tsk_fs_close(a_fs);
        set_malloc_error();
        return 1;
    }
    return 0;
}

uint8_t
TskFsHandle::open(
    TSK_IMG_INFO *a_img, TSK_OFF_T a_offset, TSK_FS_TYPE_ENUM a_ftype)
{
    release();
    return adopt(tsk_fs_open_img(a_img, a_offset, a_ftype));
}

uint8_t
TskFsHandle::open(TSK_IMG_INFO *a_img, const TskFsLocation &a_loc)
{
    if (!a_loc.isPoolVolume()) {
        return open(a_img, a_loc.getOffset(), a_loc.getFsType());
    }
    release();
    try {
        // The pool again, from the same members of the same image.
        const std::vector<TSK_OFF_T> &offsets = a_loc.getMemberOffsets();
        const std::vector<TSK_IMG_INFO *> imgs(offsets.size(), a_img);
        std::unique_ptr<const TSK_POOL_INFO, PoolCloser> pool(
            tsk_pool_open_img(static_cast<int>(offsets.size()), imgs.data(),
                offsets.data(), TSK_POOL_TYPE_LVM));
        if (!pool) {
            return 1;
        }

        // The volume with that number must still be the same one.
        const LVM2Pool *lvm = LVM2Pool::of(pool.get());
        const TSK_DADDR_T block = a_loc.getVolumeNumber();
        const LVM2LogicalVolume *lv = lvm != NULL ? lvm->volume(block) : NULL;
        if (lv == NULL || lv->name != a_loc.getVolumeName() ||
            lv->id != a_loc.getVolumeId()) {
            tsk_error_reset();
            tsk_error_set_errno(TSK_ERR_POOL_GENPOOL);
            tsk_error_set_errstr2("Block: %" PRIuDADDR, block);
            return 1;
        }

        tsk_error_reset();
        std::unique_ptr<TSK_IMG_INFO, ImgCloser> pool_img(
            pool->get_img_info(pool.get(), block));
        if (!pool_img) {
            return 1;
        }
        if (adopt(tsk_fs_open_img(
                pool_img.get(), pool->img_offset, a_loc.getFsType())) != 0) {
            return 1;
        }
        m_poolImg = pool_img.release();
        m_pool = pool.release();
        return 0;
    }
    catch (const std::bad_alloc &) {
        set_malloc_error();
        return 1;
    }
}

TskFsInfo &
TskFsHandle::fs()
{
    // Before an open, after a failed one or after a move: a TskFsInfo with
    // no file system, this holder's own.
    return m_fs ? *m_fs : m_none;
}
