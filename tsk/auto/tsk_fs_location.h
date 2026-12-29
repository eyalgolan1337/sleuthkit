/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file tsk_fs_location.h
 * Where a file system is (a partition, a whole disk or an LVM pool volume),
 * taken from an open file system, for example one that TskAuto passes to
 * filterFs() or processFile(), and a holder that opens it again later.
 * Note that this file is not meant to be directly included.
 * It is included by libtsk.h.
 */
#ifndef _TSK_FS_LOCATION_H
#define _TSK_FS_LOCATION_H

#ifdef __cplusplus

// In the order of libtsk.h: each needs the ones before it.
// clang-format off
#include "tsk/base/tsk_base.h"
#include "tsk/img/tsk_img.h"
#include "tsk/vs/tsk_vs.h"
#include "tsk/fs/tsk_fs.h"
#include "tsk/pool/tsk_pool.h"
// clang-format on

#include <memory>
#include <string>
#include <vector>

/**
 * \ingroup autolib
 * Where a file system is: a byte offset in a disk image (a partition or a
 * whole disk), or a volume of an LVM pool in that image, and the file
 * system's type. A plain value: it holds no handle and can be copied and
 * kept after the file system it was taken from is closed. It can be opened
 * on any open image of the same disk; see TskFsHandle. To save one, for a
 * later process too, save what the accessors return: fromPoolVolume() makes
 * it again for a pool volume, and for the rest the offset and the type are
 * enough (the other TskFsHandle::open()).
 */
class TskFsLocation {
  public:
    /**
     * A location that is not a pool volume: offset 0, type
     * TSK_FS_TYPE_DETECT.
     */
    TskFsLocation();

    /**
     * Takes the location of an open file system. Everything is read from
     * the file system and, for one in an LVM pool volume, from its pool
     * image and that pool, so it must be called while the file system is
     * open (for TskAuto, in filterFs() or processFile()).
     * @param a_fs The open file system
     * @param a_out Set to its location; left as it was on error
     * @return 0 on success, 1 on error with the TSK error set: a_fs is NULL
     * or not an open file system (TSK_ERR_FS_ARG), it is in a pool of
     * another type than LVM (TSK_ERR_POOL_UNSUPTYPE), or its pool image
     * names no volume of the pool (TSK_ERR_POOL_ARG)
     */
    static uint8_t fromFs(const TSK_FS_INFO *a_fs, TskFsLocation &a_out);

    /**
     * Makes the location of a file system in an LVM pool volume again from
     * what the accessors of one that fromFs() took returned. Nothing is
     * opened or compared with a disk image: TskFsHandle::open() does that.
     * @param a_memberOffsets getMemberOffsets(), in the same order
     * @param a_volume getVolumeNumber()
     * @param a_volumeName getVolumeName()
     * @param a_volumeId getVolumeId()
     * @param a_ftype getFsType()
     * @param a_out Set to the location; left as it was on error
     * @return 0 on success, 1 on error with the TSK error set: there are no
     * member offsets, or the volume number is 0 (TSK_ERR_POOL_ARG)
     */
    static uint8_t fromPoolVolume(const std::vector<TSK_OFF_T> &a_memberOffsets,
        TSK_DADDR_T a_volume, const std::string &a_volumeName,
        const std::string &a_volumeId, TSK_FS_TYPE_ENUM a_ftype,
        TskFsLocation &a_out);

    /**
     * @return true if the file system is in a volume of an LVM pool
     */
    bool isPoolVolume() const;

    /**
     * @return The file system's offset in bytes (TSK_FS_INFO.offset). For a
     * pool volume, the pool's offset in the disk image (the first member's).
     */
    TSK_OFF_T getOffset() const;

    /**
     * @return For a pool volume, the byte offsets in the disk image of the
     * volume group's members (physical volumes), the pool's first; empty
     * otherwise
     */
    const std::vector<TSK_OFF_T> &getMemberOffsets() const;

    /**
     * @return For a pool volume, its volume number (TSK_POOL_VOLUME_INFO
     * block: the volume's index + 1, the tools' -B); 0 otherwise
     */
    TSK_DADDR_T getVolumeNumber() const;

    /**
     * @return For a pool volume, the logical volume's name; empty otherwise
     */
    const std::string &getVolumeName() const;

    /**
     * @return For a pool volume, the logical volume's identifier (as the
     * LVM metadata writes it); empty otherwise
     */
    const std::string &getVolumeId() const;

    /**
     * @return The file system's type (TSK_FS_INFO.ftype)
     */
    TSK_FS_TYPE_ENUM getFsType() const;

  private:
    bool m_poolVolume;
    TSK_OFF_T m_offset;
    std::vector<TSK_OFF_T> m_memberOffsets;
    TSK_DADDR_T m_volume;
    std::string m_volumeName;
    std::string m_volumeId;
    TSK_FS_TYPE_ENUM m_ftype;
};

/**
 * \ingroup autolib
 * An open file system and, for one in an LVM pool volume, the pool and the
 * pool image it is opened on, which it owns. They are closed in the order
 * file system, pool image, pool, by the destructor and by a new open().
 * It does not own the disk image, which must stay open while the file
 * system is in use. It can be moved, not copied.
 */
class TskFsHandle {
  public:
    TskFsHandle();
    ~TskFsHandle();
    TskFsHandle(TskFsHandle &&a_other) noexcept;
    TskFsHandle &operator=(TskFsHandle &&a_other) noexcept;
    TskFsHandle(const TskFsHandle &) = delete;
    TskFsHandle &operator=(const TskFsHandle &) = delete;

    /**
     * Opens a file system where a location says, after closing what this
     * holder had open. For a location that is not a pool volume, as the
     * other open(). For a pool volume, the LVM pool is opened again on the
     * disk image at the recorded member offsets, and the file system is
     * opened with the recorded type (no autodetection) on the image of the
     * volume with the recorded number, at the pool's offset. If that number
     * now names no volume, or one with another name or identifier, it fails
     * with TSK_ERR_POOL_GENPOOL.
     * @param a_img The disk image the location was taken in
     * @param a_loc The location
     * @return 0 on success, 1 on error with the TSK error set; then nothing
     * is open
     */
    uint8_t open(TSK_IMG_INFO *a_img, const TskFsLocation &a_loc);

    /**
     * Opens a file system at a byte offset of a disk image, as
     * TskFsInfo::open() does, after closing what this holder had open.
     * @param a_img The disk image
     * @param a_offset Byte offset of the file system in the image
     * @param a_ftype The file system's type, or TSK_FS_TYPE_DETECT
     * @return 0 on success, 1 on error with the TSK error set; then nothing
     * is open
     */
    uint8_t open(
        TSK_IMG_INFO *a_img, TSK_OFF_T a_offset, TSK_FS_TYPE_ENUM a_ftype);

    /**
     * @return The open file system, for use wherever a TskFsInfo is taken
     * (for example TskFsFile::open()). It stays owned by this holder: do
     * not close() it. Before a successful open(), after a failed one and
     * after a move it holds no file system. Take the reference after a
     * successful open() and do not keep it across another open(), a move
     * or this holder's end.
     */
    TskFsInfo &fs();

  private:
    void release() noexcept;
    /// Holds an opened file system (closes it on failure); 1 for NULL.
    uint8_t adopt(TSK_FS_INFO *a_fs);

    std::unique_ptr<TskFsInfo> m_fs;
    TskFsInfo m_none; ///< what fs() gives when nothing is open
    TSK_IMG_INFO *m_poolImg;
    const TSK_POOL_INFO *m_pool;
};

#endif

#endif
