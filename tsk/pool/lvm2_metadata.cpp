/*
 * The Sleuth Kit
 *
 * This software is distributed under the Common Public License 1.0
 */

/**
 * \file lvm2_metadata.cpp
 * LVM2 on-disk metadata, as lvm2 writes it (lib/label/label.h,
 * lib/format_text/layout.h, lib/format_text/format-text.c and the config
 * file syntax of libdm/libdm-config.c).
 *
 * A physical volume has, in one of its first four 512-byte sectors, a label:
 *
 *   0   "LABELONE"
 *   8   u64  the sector the label is in
 *   16  u32  checksum of bytes 20 to 511
 *   20  u32  offset of the physical volume header in the sector
 *   24  "LVM2 001"
 *
 * and the physical volume header: 32 bytes of UUID, u64 device size, a list
 * of data areas and a list of metadata areas (each u64 offset, u64 size in
 * bytes, ended by an all-zero entry).
 *
 * A metadata area starts with a 512-byte header:
 *
 *   0   u32  checksum of bytes 4 to 511
 *   4   " LVM2 x[5A%r0N*>"
 *   20  u32  version (1)
 *   24  u64  offset of the area on the physical volume
 *   32  u64  size of the area
 *   40  raw locations (u64 offset in the area, u64 size, u32 checksum,
 *       u32 flags), ended by an all-zero entry. The first is the committed
 *       text.
 *
 * The rest of the area is a circular buffer of text: a text that reaches the
 * end of the area goes on right after the header. All integers are
 * little-endian.
 */
#include "lvm2_metadata.hpp"

#include "../base/tsk_base_i.h"
#include "../img/tsk_img.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <map>

namespace {

const char LABEL_ID[] = "LABELONE";
const char LVM2_LABEL_TYPE[] = "LVM2 001";
const char MDA_MAGIC[] = " LVM2 x[5A%r0N*>";
const size_t LABEL_SCAN_SECTORS = 4;
const size_t PV_UUID_LEN = 32;
const size_t MDA_HEADER_SIZE = 512;
const uint32_t RAW_LOCN_IGNORED = 0x00000001;
// More text than any volume group needs (lvm2 keeps the text of a metadata
// area, 1 MiB by default, in memory too).
const uint64_t MAX_METADATA_TEXT = 64 * 1024 * 1024;
// Sections nest four deep: volume group, logical_volumes, volume, segment.
const unsigned MAX_SECTION_DEPTH = 16;
// More sections, assignments and values than a volume group has (a
// logical volume of one linear segment takes 26, so this is about 40000
// of them): what bounds the memory a text of many short ones takes.
const size_t MAX_ELEMENTS = 1024 * 1024;

uint32_t
get_le32(const char *p)
{
    const auto *u = reinterpret_cast<const unsigned char *>(p);
    return uint32_t(u[0]) | uint32_t(u[1]) << 8 | uint32_t(u[2]) << 16 |
        uint32_t(u[3]) << 24;
}

uint64_t
get_le64(const char *p)
{
    return uint64_t(get_le32(p)) | uint64_t(get_le32(p + 4)) << 32;
}

// Reads exactly `len` bytes at `pv_off` of the physical volume at `offset`.
bool
read_exact(
    TSK_IMG_INFO *img, TSK_OFF_T offset, uint64_t pv_off, char *buf, size_t len)
{
    const uint64_t max = uint64_t(std::numeric_limits<TSK_OFF_T>::max());
    if (offset < 0 || pv_off > max - uint64_t(offset)) {
        return false;
    }
    const ssize_t got = tsk_img_read(img, offset + TSK_OFF_T(pv_off), buf, len);
    return got >= 0 && size_t(got) == len;
}

// Reads a list of areas ended by an all-zero entry, from `at` in the label
// sector. Returns false if the list runs off the sector.
bool
read_area_list(const char *sector, size_t &at, std::vector<LVM2Area> *areas)
{
    for (;;) {
        if (at + 16 > LVM2_SECTOR_SIZE) {
            return false;
        }
        LVM2Area area;
        area.offset = get_le64(sector + at);
        area.size = get_le64(sector + at + 8);
        at += 16;
        if (area.offset == 0 && area.size == 0) {
            return true;
        }
        if (areas != nullptr) {
            areas->push_back(area);
        }
    }
}

// --- The text metadata's syntax: sections "name { ... }" and assignments
// "name = value", a value being a string, a number or an array of them;
// "#" starts a comment.

struct Value {
    bool is_string = false;
    std::string str;  // a string's content
    uint64_t num = 0; // a non-negative integer; other numbers are not kept
    bool is_uint = false;
};

struct Node {
    std::string name;
    bool is_section = false;
    std::vector<Node> children; // of a section
    std::vector<Value> values;  // of an assignment: one, or an array's
};

class Parser {
  public:
    // The text ends at its first NUL (lvm2 writes one after it).
    explicit Parser(const std::string &text)
        : p_(text.data()),
          end_(std::find(text.data(), text.data() + text.size(), '\0'))
    {}

    // The contents of a section up to its "}", or of the whole text.
    bool parse_nodes(std::vector<Node> &out, unsigned depth)
    {
        for (;;) {
            skip_space();
            if (p_ == end_) {
                return depth == 0;
            }
            if (*p_ == '}') {
                if (depth == 0) {
                    return false;
                }
                ++p_;
                return true;
            }
            Node node;
            if (!count_element() || !parse_name(node.name)) {
                return false;
            }
            skip_space();
            if (p_ == end_) {
                return false;
            }
            if (*p_ == '{') {
                ++p_;
                node.is_section = true;
                if (depth + 1 > MAX_SECTION_DEPTH ||
                    !parse_nodes(node.children, depth + 1)) {
                    return false;
                }
            }
            else if (*p_ == '=') {
                ++p_;
                if (!parse_value(node.values)) {
                    return false;
                }
            }
            else {
                return false;
            }
            out.push_back(std::move(node));
        }
    }

  private:
    // Counts one more section, assignment or value; false if that is more
    // than are kept.
    bool count_element()
    {
        return ++elements_ <= MAX_ELEMENTS;
    }

    static bool is_space(char c)
    {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    }

    static bool is_special(char c)
    {
        return c == '{' || c == '}' || c == '[' || c == ']' || c == '=' ||
            c == ',' || c == '"' || c == '\'' || c == '#';
    }

    void skip_space()
    {
        while (p_ != end_) {
            if (is_space(*p_)) {
                ++p_;
            }
            else if (*p_ == '#') {
                while (p_ != end_ && *p_ != '\n') {
                    ++p_;
                }
            }
            else {
                return;
            }
        }
    }

    // A section's or an assignment's name: everything up to white space or
    // a character of the syntax.
    bool parse_name(std::string &name)
    {
        const char *start = p_;
        while (p_ != end_ && !is_space(*p_) && !is_special(*p_)) {
            ++p_;
        }
        name.assign(start, p_);
        return !name.empty();
    }

    bool parse_string(Value &v)
    {
        const char quote = *p_++;
        v.is_string = true;
        while (p_ != end_ && *p_ != quote) {
            // In double quotes a backslash keeps the next character.
            if (quote == '"' && *p_ == '\\' && p_ + 1 != end_) {
                ++p_;
            }
            v.str.push_back(*p_++);
        }
        if (p_ == end_) {
            return false;
        }
        ++p_;
        return true;
    }

    // A number: only non-negative integers that fit 64 bits are kept.
    bool parse_number(Value &v)
    {
        const char *start = p_;
        while (p_ != end_ && !is_space(*p_) && !is_special(*p_)) {
            ++p_;
        }
        if (p_ == start) {
            return false;
        }
        uint64_t n = 0;
        for (const char *c = start; c != p_; ++c) {
            if (*c < '0' || *c > '9' ||
                n > (std::numeric_limits<uint64_t>::max() -
                        uint64_t(*c - '0')) /
                        10) {
                return true; // a float, a negative number or too large
            }
            n = n * 10 + uint64_t(*c - '0');
        }
        v.num = n;
        v.is_uint = true;
        return true;
    }

    bool parse_scalar(Value &v)
    {
        skip_space();
        if (p_ == end_ || !count_element()) {
            return false;
        }
        if (*p_ == '"' || *p_ == '\'') {
            return parse_string(v);
        }
        return parse_number(v);
    }

    bool parse_value(std::vector<Value> &values)
    {
        skip_space();
        if (p_ == end_) {
            return false;
        }
        if (*p_ != '[') {
            values.emplace_back();
            return parse_scalar(values.back());
        }
        ++p_;
        for (;;) {
            skip_space();
            if (p_ == end_) {
                return false;
            }
            if (*p_ == ']') {
                ++p_;
                return true;
            }
            if (!values.empty()) {
                if (*p_ != ',') {
                    return false;
                }
                ++p_;
            }
            values.emplace_back();
            if (!parse_scalar(values.back())) {
                return false;
            }
        }
    }

    const char *p_;
    const char *end_;
    size_t elements_ = 0;
};

const Node *
find(const std::vector<Node> &nodes, const std::string &name, bool section)
{
    for (const Node &n : nodes) {
        if (n.is_section == section && n.name == name) {
            return &n;
        }
    }
    return nullptr;
}

bool
get_uint(const Node &section, const char *name, uint64_t &out)
{
    const Node *n = find(section.children, name, false);
    if (n == nullptr || n->values.size() != 1 || !n->values[0].is_uint) {
        return false;
    }
    out = n->values[0].num;
    return true;
}

bool
get_string(const Node &section, const char *name, std::string &out)
{
    const Node *n = find(section.children, name, false);
    if (n == nullptr || n->values.size() != 1 || !n->values[0].is_string) {
        return false;
    }
    out = n->values[0].str;
    return true;
}

bool
has_status(const Node &section, const char *flag)
{
    const Node *n = find(section.children, "status", false);
    if (n == nullptr) {
        return false;
    }
    for (const Value &v : n->values) {
        if (v.is_string && v.str == flag) {
            return true;
        }
    }
    return false;
}

bool
read_segment(const Node &node, LVM2Segment &seg)
{
    if (!get_uint(node, "start_extent", seg.start_extent) ||
        !get_uint(node, "extent_count", seg.extent_count) ||
        !get_string(node, "type", seg.type)) {
        return false;
    }
    if (seg.type != "striped" && seg.type != "linear") {
        return true; // listed, not mapped
    }
    get_uint(node, "stripe_size", seg.stripe_size);
    uint64_t stripe_count = 0;
    const Node *stripes = find(node.children, "stripes", false);
    if (!get_uint(node, "stripe_count", stripe_count) || stripes == nullptr ||
        stripes->values.size() / 2 != stripe_count ||
        stripes->values.size() % 2 != 0) {
        return false;
    }
    // Pairs: the physical volume's name, the first extent on it.
    for (size_t i = 0; i < stripes->values.size(); i += 2) {
        const Value &pv = stripes->values[i];
        const Value &extent = stripes->values[i + 1];
        if (!pv.is_string || !extent.is_uint) {
            return false;
        }
        seg.stripes.push_back({pv.str, extent.num});
    }
    return true;
}

bool
read_lv(const Node &node, LVM2LogicalVolume &lv)
{
    uint64_t segment_count = 0;
    lv.name = node.name;
    if (!get_string(node, "id", lv.id) ||
        !get_uint(node, "segment_count", segment_count) ||
        segment_count > node.children.size()) {
        return false;
    }
    lv.visible = has_status(node, "VISIBLE");
    // The sections segment1 to segment<segment_count>, wherever they are.
    std::map<std::string, const Node *> sections;
    for (const Node &child : node.children) {
        if (child.is_section) {
            sections.emplace(child.name, &child);
        }
    }
    for (uint64_t i = 1; i <= segment_count; ++i) {
        const auto s = sections.find("segment" + std::to_string(i));
        LVM2Segment seg;
        if (s == sections.end() || !read_segment(*s->second, seg) ||
            seg.extent_count >
                std::numeric_limits<uint64_t>::max() - lv.extent_count) {
            return false;
        }
        lv.extent_count += seg.extent_count;
        lv.segments.push_back(std::move(seg));
    }
    return true;
}

} // namespace

uint32_t
lvm2_crc(const char *data, size_t len, uint32_t crc)
{
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<unsigned char>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

bool
lvm2_read_label(TSK_IMG_INFO *img, TSK_OFF_T offset, LVM2Label &label)
{
    char buf[LABEL_SCAN_SECTORS * LVM2_SECTOR_SIZE];
    if (offset < 0) {
        return false;
    }
    // A short read still holds the sectors before the end of the image.
    const ssize_t got = tsk_img_read(img, offset, buf, sizeof(buf));
    if (got < 0) {
        tsk_error_reset();
        return false;
    }
    for (size_t n = 0; (n + 1) * LVM2_SECTOR_SIZE <= size_t(got); ++n) {
        const char *sector = buf + n * LVM2_SECTOR_SIZE;
        if (memcmp(sector, LABEL_ID, 8) != 0 || get_le64(sector + 8) != n ||
            get_le32(sector + 16) !=
                lvm2_crc(sector + 20, LVM2_SECTOR_SIZE - 20) ||
            memcmp(sector + 24, LVM2_LABEL_TYPE, 8) != 0) {
            continue;
        }
        // The physical volume header: UUID, device size, data areas,
        // metadata areas.
        size_t at = get_le32(sector + 20);
        if (at < 32 || at > LVM2_SECTOR_SIZE - PV_UUID_LEN - 8) {
            continue;
        }
        LVM2Label found;
        found.pv_uuid.assign(sector + at, PV_UUID_LEN);
        at += PV_UUID_LEN + 8;
        if (!read_area_list(sector, at, nullptr) ||
            !read_area_list(sector, at, &found.metadata_areas)) {
            continue;
        }
        label = std::move(found);
        return true;
    }
    return false;
}

bool
lvm2_read_metadata_text(TSK_IMG_INFO *img, TSK_OFF_T offset,
    const LVM2Area &area, std::string &text)
{
    char header[MDA_HEADER_SIZE];
    if (!read_exact(img, offset, area.offset, header, sizeof(header))) {
        tsk_error_reset();
        return false;
    }
    if (get_le32(header) != lvm2_crc(header + 4, sizeof(header) - 4) ||
        memcmp(header + 4, MDA_MAGIC, 16) != 0 || get_le32(header + 20) != 1 ||
        get_le64(header + 24) != area.offset) {
        return false;
    }
    const uint64_t area_size = get_le64(header + 32);
    // The first raw location: the committed text.
    const uint64_t text_off = get_le64(header + 40);
    const uint64_t text_size = get_le64(header + 48);
    const uint32_t text_crc = get_le32(header + 56);
    const uint32_t flags = get_le32(header + 60);
    if ((flags & RAW_LOCN_IGNORED) != 0 || text_size == 0 ||
        text_size > MAX_METADATA_TEXT || area_size <= MDA_HEADER_SIZE ||
        text_off < MDA_HEADER_SIZE || text_off >= area_size ||
        text_size > area_size - MDA_HEADER_SIZE ||
        area.offset > std::numeric_limits<uint64_t>::max() - area_size) {
        return false;
    }
    // Up to the end of the area, then on from behind the header.
    const uint64_t first = std::min(text_size, area_size - text_off);
    std::string buf(size_t(text_size), '\0');
    if (!read_exact(
            img, offset, area.offset + text_off, &buf[0], size_t(first)) ||
        (first < text_size &&
            !read_exact(img, offset, area.offset + MDA_HEADER_SIZE,
                &buf[size_t(first)], size_t(text_size - first)))) {
        tsk_error_reset();
        return false;
    }
    if (lvm2_crc(buf.data(), buf.size()) != text_crc) {
        return false;
    }
    text = std::move(buf);
    return true;
}

bool
lvm2_parse_metadata(const std::string &text, LVM2VolumeGroup &vg)
{
    std::vector<Node> top;
    if (!Parser(text).parse_nodes(top, 0)) {
        return false;
    }
    // The volume group is the first section; the assignments after it
    // describe the text itself.
    const Node *vgn = nullptr;
    for (const Node &n : top) {
        if (n.is_section) {
            vgn = &n;
            break;
        }
    }
    LVM2VolumeGroup out;
    if (vgn == nullptr || !get_string(*vgn, "id", out.id) ||
        !get_uint(*vgn, "seqno", out.seqno) ||
        !get_uint(*vgn, "extent_size", out.extent_size) ||
        out.extent_size == 0) {
        return false;
    }
    out.name = vgn->name;
    if (const Node *pvs = find(vgn->children, "physical_volumes", true)) {
        for (const Node &n : pvs->children) {
            LVM2PhysicalVolume pv;
            pv.name = n.name;
            if (!n.is_section || !get_string(n, "id", pv.id) ||
                !get_uint(n, "pe_start", pv.pe_start) ||
                !get_uint(n, "pe_count", pv.pe_count)) {
                return false;
            }
            out.pvs.push_back(std::move(pv));
        }
    }
    if (const Node *lvs = find(vgn->children, "logical_volumes", true)) {
        for (const Node &n : lvs->children) {
            LVM2LogicalVolume lv;
            if (!n.is_section) {
                return false;
            }
            if (!read_lv(n, lv)) {
                // Listed with what is known of it, and no segments.
                lv = LVM2LogicalVolume();
                lv.name = n.name;
                get_string(n, "id", lv.id);
                lv.visible = has_status(n, "VISIBLE");
            }
            out.lvs.push_back(std::move(lv));
        }
    }
    vg = std::move(out);
    return true;
}
