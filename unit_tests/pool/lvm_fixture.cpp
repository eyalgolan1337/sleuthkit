/*
 * The LVM Fixture image records. See lvm_fixture.h.
 */
#include "lvm_fixture.h"

#include <fstream>
#include <sstream>

namespace pooltest {

namespace {

const char HEADER[] = "#tsk-lvm-fixture v1";

std::vector<std::string>
split_tabs(const std::string &line)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t tab = line.find('\t', start);
        out.push_back(line.substr(start, tab - start));
        if (tab == std::string::npos) {
            return out;
        }
        start = tab + 1;
    }
}

// Canonical unsigned decimal.
bool
number(const std::string &text, uint64_t &out)
{
    if (text.empty() || text.size() > 19 ||
        (text.size() > 1 && text[0] == '0')) {
        return false;
    }
    uint64_t v = 0;
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    out = v;
    return true;
}

// One of two spellings of a flag.
bool
flag(const std::string &text, const char *yes, const char *no, bool &out)
{
    if (text == yes || text == no) {
        out = text == yes;
        return true;
    }
    return false;
}

// "-" is an absent field.
std::string
optional(const std::string &text)
{
    return text == "-" ? std::string() : text;
}

} // namespace

bool
read_fixture_record(std::istream &in, FixtureRecord &rec, std::string &error)
{
    rec = FixtureRecord();
    std::string line;
    if (!std::getline(in, line) || line != HEADER) {
        error = std::string("the first line is not '") + HEADER + "'";
        return false;
    }
    bool have_vg = false;
    for (unsigned n = 2; std::getline(in, line); ++n) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const std::vector<std::string> f = split_tabs(line);
        const std::string where = "line " + std::to_string(n) + ": ";
        bool ok = false;
        if (f[0] == "vg" && f.size() == 5) {
            rec.vg = f[1];
            rec.vg_uuid = f[2];
            ok = number(f[3], rec.extent_sectors) && number(f[4], rec.extents);
            have_vg = ok;
        }
        else if (f[0] == "pv" && f.size() == 8) {
            FixturePv pv;
            pv.name = f[1];
            pv.image = f[2];
            pv.uuid = f[5];
            ok = number(f[3], pv.offset) && number(f[4], pv.size) &&
                number(f[6], pv.pe_count) &&
                flag(f[7], "mda", "no-mda", pv.has_mda);
            rec.pvs.push_back(pv);
        }
        else if (f[0] == "lv" && f.size() == 10) {
            FixtureLv lv;
            uint64_t index = 0;
            lv.name = f[2];
            lv.type = f[4];
            lv.sha256 = optional(f[7]);
            lv.manifest = optional(f[8]);
            lv.segments = optional(f[9]);
            ok = number(f[1], index) && index == rec.lvs.size() &&
                number(f[3], lv.size) &&
                flag(f[5], "visible", "hidden", lv.visible) &&
                flag(f[6], "openable", "not-openable", lv.openable);
            lv.index = static_cast<unsigned>(index);
            rec.lvs.push_back(lv);
        }
        else if (f[0] == "image" && f.size() == 4) {
            FixtureImage img;
            img.name = f[1];
            img.sha256 = f[3];
            ok = number(f[2], img.size);
            rec.images.push_back(img);
        }
        if (!ok) {
            error = where;
            error += "malformed: ";
            error += line;
            return false;
        }
    }
    if (!have_vg) {
        error = "no vg line";
        return false;
    }
    for (const FixturePv &pv : rec.pvs) {
        bool found = false;
        for (const FixtureImage &img : rec.images) {
            found = found || img.name == pv.image;
        }
        if (!found) {
            error = pv.name;
            error += " is in ";
            error += pv.image;
            error += ", which has no image line";
            return false;
        }
    }
    return true;
}

bool
read_fixture_record(
    const std::string &path, FixtureRecord &rec, std::string &error)
{
    std::ifstream in(path);
    if (!in) {
        error = "cannot read " + path;
        return false;
    }
    if (!read_fixture_record(in, rec, error)) {
        error = path + ": " + error;
        return false;
    }
    return true;
}

bool
uses_another_pv(const FixtureLv &lv, const std::string &pv)
{
    size_t at = 0;
    while ((at = lv.segments.find('@', at)) != std::string::npos) {
        const size_t from = lv.segments.find_last_of(":/", at) + 1;
        if (lv.segments.substr(from, at - from) != pv) {
            return true;
        }
        ++at;
    }
    return false;
}

const std::vector<std::string> &
lvm_fixture_names()
{
    static const std::vector<std::string> names = {"single", "segments",
        "spanning", "striped", "hidden", "partition", "nomda", "wrapped",
        "stale"};
    return names;
}

} // namespace pooltest
