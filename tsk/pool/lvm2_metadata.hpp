/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file lvm2_metadata.hpp
 * \internal
 * Reading LVM2 on-disk metadata: the label and header of a physical volume,
 * its metadata areas, and the volume group's text metadata.
 */
#pragma once

#include "tsk_pool.h"

#include <cstdint>
#include <string>
#include <vector>

/// One area of a linear or striped segment: where it starts on a physical
/// volume.
struct LVM2Stripe {
    std::string pv_name;       ///< Section name in physical_volumes
    uint64_t start_extent = 0; ///< First physical extent
};

struct LVM2Segment {
    uint64_t start_extent = 0; ///< First logical extent
    uint64_t extent_count = 0;
    std::string type;         ///< "striped" (also linear), "thin", ...
    uint64_t stripe_size = 0; ///< In sectors; 0 if not given
    /// The areas of a "striped" or "linear" segment; empty for other types.
    std::vector<LVM2Stripe> stripes;
};

struct LVM2LogicalVolume {
    std::string name;
    std::string id;
    bool visible = false;
    uint64_t extent_count = 0; ///< Sum of the segments'
    std::vector<LVM2Segment> segments;
};

struct LVM2PhysicalVolume {
    std::string name;      ///< Section name: pv0, pv1, ...
    std::string id;        ///< As written, with dashes
    uint64_t pe_start = 0; ///< Sector of the first extent
    uint64_t pe_count = 0;
};

struct LVM2VolumeGroup {
    std::string name;
    std::string id;
    uint64_t seqno = 0;
    uint64_t extent_size = 0; ///< In sectors
    std::vector<LVM2PhysicalVolume> pvs;
    /// In metadata order.
    std::vector<LVM2LogicalVolume> lvs;
};

/// A location on a physical volume, in bytes from its start.
struct LVM2Area {
    uint64_t offset = 0;
    uint64_t size = 0;
};

/// What the label sector says about a physical volume.
struct LVM2Label {
    std::string pv_uuid; ///< 32 characters, no dashes
    std::vector<LVM2Area> metadata_areas;
};

/// Size of a sector in every LVM2 on-disk structure, whatever the device's.
constexpr uint32_t LVM2_SECTOR_SIZE = 512;

/**
 * Finds the LVM2 label ("LABELONE", type "LVM2 001") in the first four
 * sectors at `offset` of the image and reads the physical volume header
 * behind it.
 * @returns false if there is none (no TSK error is set)
 */
bool lvm2_read_label(TSK_IMG_INFO *img, TSK_OFF_T offset, LVM2Label &label);

/**
 * Reads the committed metadata text of one metadata area: the one its
 * header's first raw location names, also when it wraps around the end of
 * the area. Checks the checksums of the header and of the text.
 * @returns false if the area holds no valid committed text, or one of more
 * than 64 MiB
 */
bool lvm2_read_metadata_text(TSK_IMG_INFO *img, TSK_OFF_T offset,
    const LVM2Area &area, std::string &text);

/**
 * Parses text metadata into the volume group it describes. A logical
 * volume whose section does not describe one (no identifier, counts that
 * its segments or stripes do not bear out, a size past 64 bits) is listed
 * with no segments.
 * @returns false if the text is not the metadata of a volume group, or has
 * more sections, assignments and values than are kept (2^20)
 */
bool lvm2_parse_metadata(const std::string &text, LVM2VolumeGroup &vg);

/**
 * lvm2's checksum: CRC-32 (reflected, polynomial 0xEDB88320) with no final
 * inversion. Pass the result as `crc` to continue over more data.
 */
uint32_t lvm2_crc(const char *data, size_t len, uint32_t crc = 0xf597a6cf);
