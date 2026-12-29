/*
 * The harness. See harness.h. Uses only the public libtsk API
 * (<tsk/libtsk.h>, built against the installed headers).
 */
#include "harness.h"

#include "sha256.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <ostream>
#include <utility>

namespace tskval {

namespace {

const char USAGE[] =
    "Usage: tsk-harness [--partition N... | --offset BYTES...]\n"
    "                   [--pool-volume N] [-o FILE] IMAGE...\n"
    "       tsk-harness --auto --pool-volume N [-o FILE] IMAGE...\n"
    "       tsk-harness --auto --walk-record [-o FILE] IMAGE...\n"
    "       tsk-harness --auto --reopen --pool-volume N [-o FILE] IMAGE...\n"
    "       tsk-harness --list-pool-volumes [--partition N... | --offset "
    "BYTES...]\n"
    "                   [-o FILE] IMAGE...\n"
    "\n"
    "Writes a Manifest of the file system in a disk image (raw, .vmdk or any\n"
    "other format libtsk opens; several IMAGE arguments are the segments of\n"
    "one split image), read with the public libtsk API.\n"
    "Exit status: 0 complete, 1 written but incomplete (an !error line, or\n"
    "entries left out or without content; see standard error), 2 bad usage\n"
    "or output failed.\n"
    "\n"
    "Options:\n"
    "  --partition N   the Nth allocated partition of the volume system\n"
    "                  (1-based, in volume-system order; for a GPT disk\n"
    "                  without gaps, partition N is /dev/sdXN)\n"
    "  --offset BYTES  the file system starts BYTES bytes into the image\n"
    "                  (default: 0, the image is the file system)\n"
    "  --pool-volume N read volume N of the pool that starts there instead,\n"
    "                  numbered as the fstools' -B (pool volume index + 1);\n"
    "                  several --partition or --offset options are then the\n"
    "                  pool's members, in that order\n"
    "  --auto          walk the whole image with TskAuto (volume systems,\n"
    "                  pools and their volumes) and write the file system\n"
    "                  it finds in pool volume N (--pool-volume)\n"
    "  --walk-record   with --auto, write the record of the whole walk\n"
    "                  instead: each pool, pool volume offered, file system\n"
    "                  walked and error registered, in order\n"
    "  --reopen        with --auto, take the location of the file system in\n"
    "                  pool volume N during the walk and write it as opened\n"
    "                  again after the walk (TskFsLocation, TskFsHandle)\n"
    "  --list-pool-volumes  write the volume list of the pool whose members\n"
    "                  start there instead of a Manifest: per volume, its\n"
    "                  -B number, name, visible|hidden, openable|not-openable\n"
    "  -o FILE         write the Manifest to FILE instead of standard output\n"
    "  -h, --help      show this help\n";

// Canonical unsigned decimal: digits only, no overflow.
bool
parse_u64(const std::string &text, uint64_t &out)
{
    if (text.empty() || text.size() > 20) {
        return false;
    }
    uint64_t v = 0;
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return false;
        }
        v = v * 10 + d;
    }
    out = v;
    return true;
}

std::string
tsk_error_text()
{
    const char *msg = tsk_error_get();
    std::string text = msg != nullptr ? msg : "unknown libtsk error";
    tsk_error_reset();
    // tsk_error_get() may end with a newline.
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    return text;
}

Timestamp
make_time(time_t sec, uint32_t nsec)
{
    Timestamp t;
    t.sec = static_cast<int64_t>(sec);
    t.nsec = nsec;
    return t;
}

EntryType
type_of(TSK_FS_META_TYPE_ENUM type)
{
    switch (type) {
    case TSK_FS_META_TYPE_REG:
        return EntryType::File;
    case TSK_FS_META_TYPE_DIR:
        return EntryType::Dir;
    case TSK_FS_META_TYPE_LNK:
        return EntryType::Symlink;
    case TSK_FS_META_TYPE_CHR:
        return EntryType::CharDev;
    case TSK_FS_META_TYPE_BLK:
        return EntryType::BlockDev;
    case TSK_FS_META_TYPE_FIFO:
        return EntryType::Fifo;
    case TSK_FS_META_TYPE_SOCK:
        return EntryType::Socket;
    default:
        return EntryType::Other;
    }
}

struct ImgCloser {
    void operator()(TSK_IMG_INFO *p) const
    {
        tsk_img_close(p);
    }
};
struct VsCloser {
    void operator()(TSK_VS_INFO *p) const
    {
        tsk_vs_close(p);
    }
};
struct PoolCloser {
    void operator()(const TSK_POOL_INFO *p) const
    {
        tsk_pool_close(p);
    }
};
struct FsCloser {
    void operator()(TSK_FS_INFO *p) const
    {
        tsk_fs_close(p);
    }
};
struct DirCloser {
    void operator()(TSK_FS_DIR *p) const
    {
        tsk_fs_dir_close(p);
    }
};
struct FileCloser {
    void operator()(TSK_FS_FILE *p) const
    {
        tsk_fs_file_close(p);
    }
};
using FilePtr = std::unique_ptr<TSK_FS_FILE, FileCloser>;

// Reads a regular file's content and computes its SHA-256.
bool
hash_content(TSK_FS_FILE *file, TSK_OFF_T size, std::string &hex)
{
    Sha256 h;
    std::vector<char> buf(1 << 20);
    TSK_OFF_T off = 0;
    while (off < size) {
        size_t want = buf.size();
        if (static_cast<TSK_OFF_T>(want) > size - off) {
            want = static_cast<size_t>(size - off);
        }
        ssize_t n = tsk_fs_file_read(
            file, off, buf.data(), want, TSK_FS_FILE_READ_FLAG_NONE);
        if (n <= 0) {
            return false;
        }
        h.update(buf.data(), static_cast<size_t>(n));
        off += n;
    }
    hex = h.hex_digest();
    return true;
}

// Walks a file system from its root and writes one entry per allocated name.
class Walker {
  public:
    Walker(TSK_FS_INFO *fs, ManifestWriter &writer, std::ostream &err)
        : m_fs(fs), m_writer(writer), m_err(err)
    {}

    // Writes the root's entry and everything below it.
    void run(const TSK_FS_META &rootMeta)
    {
        m_writer.write(entry_from_meta("/", rootMeta));
        std::vector<TSK_INUM_T> ancestors;
        walk_dir(rootMeta.addr, "", ancestors);
    }

    bool complete() const
    {
        return m_problems == 0;
    }

  private:
    void problem(const std::string &path, const std::string &what)
    {
        ++m_problems;
        m_err << "tsk-harness: " << encode_bytes(path) << ": " << what << "\n";
    }

    // TSK's own virtual entries ($OrphanFiles and the like) are not part of
    // the file system's tree.
    bool is_virtual(const TSK_FS_NAME &name) const
    {
        return name.meta_addr == TSK_FS_ORPHANDIR_INUM(m_fs) ||
            name.type == TSK_FS_NAME_TYPE_VIRT ||
            name.type == TSK_FS_NAME_TYPE_VIRT_DIR;
    }

    void walk_dir(TSK_INUM_T addr, const std::string &dirPath,
        std::vector<TSK_INUM_T> &ancestors)
    {
        const std::string shownPath = dirPath.empty() ? "/" : dirPath;
        std::unique_ptr<TSK_FS_DIR, DirCloser> dir(
            tsk_fs_dir_open_meta(m_fs, addr));
        if (!dir) {
            problem(shownPath,
                "cannot open directory (contents left out): " +
                    tsk_error_text());
            return;
        }
        // Names first, sorted bytewise like Ground truth capture; the
        // metadata is loaded one entry at a time below.
        std::vector<std::pair<std::string, size_t>> names;
        const size_t count = tsk_fs_dir_getsize(dir.get());
        for (size_t i = 0; i < count; ++i) {
            const TSK_FS_NAME *name = tsk_fs_dir_get_name(dir.get(), i);
            if (name == nullptr || name->name == nullptr ||
                (name->flags & TSK_FS_NAME_FLAG_ALLOC) == 0 ||
                TSK_FS_ISDOT(name->name) || is_virtual(*name)) {
                continue;
            }
            names.emplace_back(name->name, i);
        }
        std::sort(names.begin(), names.end());
        ancestors.push_back(addr);
        for (const auto &n : names) {
            record(dir.get(), n.second, dirPath + "/" + n.first, ancestors);
        }
        ancestors.pop_back();
    }

    void record(TSK_FS_DIR *dir, size_t idx, const std::string &path,
        std::vector<TSK_INUM_T> &ancestors)
    {
        FilePtr file(tsk_fs_dir_get(dir, idx));
        if (!file || file->meta == nullptr) {
            problem(path, "no metadata (left out): " + tsk_error_text());
            return;
        }
        const TSK_FS_META &meta = *file->meta;
        Entry e = entry_from_meta(path, meta);
        if (e.type == EntryType::File) {
            e.has_sha256 = hash_content(file.get(), meta.size, e.sha256);
            if (!e.has_sha256) {
                problem(path,
                    "cannot read content (no SHA-256): " + tsk_error_text());
            }
        }
        m_writer.write(e);
        if (e.type == EntryType::Dir) {
            if (std::find(ancestors.begin(), ancestors.end(), meta.addr) !=
                ancestors.end()) {
                problem(path, "directory loop (contents left out)");
                return;
            }
            walk_dir(meta.addr, path, ancestors);
        }
    }

    TSK_FS_INFO *m_fs;
    ManifestWriter &m_writer;
    std::ostream &m_err;
    unsigned m_problems = 0;
};

// Writes an !error Manifest and reports it.
int
whole_run_error(std::ostream &out, std::ostream &err, const std::string &code,
    const std::string &detail)
{
    ManifestWriter writer(out);
    writer.write_error(code, detail);
    err << "tsk-harness: " << code << ": " << detail << "\n";
    return HARNESS_INCOMPLETE;
}

// The Manifest entry of a file's metadata read through TskFsMeta, as
// entry_from_meta reads TSK_FS_META.
Entry
entry_from_cpp_meta(const std::string &path, const TskFsMeta &meta)
{
    Entry e;
    e.path = path;
    e.type = type_of(meta.getType());
    e.inode = meta.getAddr();
    e.mode = static_cast<uint32_t>(meta.getMode()) & 07777;
    e.uid = static_cast<uint32_t>(meta.getUid());
    e.gid = static_cast<uint32_t>(meta.getGid());
    e.size = meta.getSize() > 0 ? static_cast<uint64_t>(meta.getSize()) : 0;
    e.nlink = meta.getNLink() > 0 ? static_cast<uint64_t>(meta.getNLink()) : 0;
    e.mtime = make_time(meta.getMTime(), meta.getMTimeNano());
    e.ctime = make_time(meta.getCTime(), meta.getCTimeNano());
    e.atime = make_time(meta.getATime(), meta.getATimeNano());
    e.has_atime = true;
    if (meta.getCrTime() != 0 || meta.getCrTimeNano() != 0) {
        e.crtime = make_time(meta.getCrTime(), meta.getCrTimeNano());
        e.has_crtime = true;
    }
    if (e.type == EntryType::Symlink && meta.getLink() != nullptr) {
        e.target = meta.getLink();
        e.has_target = true;
    }
    return e;
}

// Reads a regular file's content through TskFsFile and computes its
// SHA-256.
bool
hash_cpp_content(TskFsFile &file, TSK_OFF_T size, std::string &hex)
{
    Sha256 h;
    std::vector<char> buf(1 << 20);
    TSK_OFF_T off = 0;
    while (off < size) {
        size_t want = buf.size();
        if (static_cast<TSK_OFF_T>(want) > size - off) {
            want = static_cast<size_t>(size - off);
        }
        const ssize_t n =
            file.read(off, buf.data(), want, TSK_FS_FILE_READ_FLAG_NONE);
        if (n <= 0) {
            return false;
        }
        h.update(buf.data(), static_cast<size_t>(n));
        off += n;
    }
    hex = h.hex_digest();
    return true;
}

// What write_fs_manifest's directory walk collects.
struct CppWalk {
    TSK_INUM_T orphan_dir; // TSK's $OrphanFiles, left out
    ManifestWriter *writer;
    std::ostream *err;
    unsigned problems;
};

void
cpp_walk_problem(
    CppWalk &walk, const std::string &path, const std::string &what)
{
    ++walk.problems;
    *walk.err << "tsk-harness: " << encode_bytes(path) << ": " << what << "\n";
}

TSK_WALK_RET_ENUM
cpp_walk_cb(TskFsFile *file, const char *dir, void *ptr)
{
    CppWalk &walk = *static_cast<CppWalk *>(ptr);
    // The wrappers getName() and getMeta() return are the caller's.
    const std::unique_ptr<TskFsName> name(file->getName());
    const char *text = name ? name->getName() : nullptr;
    if (text == nullptr || (name->getFlags() & TSK_FS_NAME_FLAG_ALLOC) == 0 ||
        TSK_FS_ISDOT(text) || name->getMetaAddr() == walk.orphan_dir ||
        name->getType() == TSK_FS_NAME_TYPE_VIRT ||
        name->getType() == TSK_FS_NAME_TYPE_VIRT_DIR) {
        return TSK_WALK_CONT;
    }
    // The parent directory's path, as TskAuto gives it.
    const std::string path =
        "/" + std::string(dir != nullptr ? dir : "") + text;
    const std::unique_ptr<TskFsMeta> meta(file->getMeta());
    if (!meta || meta->getAddr() != name->getMetaAddr()) {
        cpp_walk_problem(walk, path, "no metadata (left out)");
        return TSK_WALK_CONT;
    }
    Entry e = entry_from_cpp_meta(path, *meta);
    if (e.type == EntryType::File) {
        e.has_sha256 = hash_cpp_content(*file, meta->getSize(), e.sha256);
        if (!e.has_sha256) {
            cpp_walk_problem(walk, path,
                "cannot read content (no SHA-256): " + tsk_error_text());
        }
    }
    walk.writer->write(e);
    return TSK_WALK_CONT;
}

// The TskAuto walk (--auto, #68): a TskAuto subclass that lets every
// volume, pool and pool volume through and collects the entries of the file
// system it finds in one pool volume (pool volume block N). Errors TskAuto
// registers go to standard error; those registered while it walks that file
// system make the run incomplete. With a record stream (--walk-record, #78)
// it also writes the record of the whole walk there (AUTO_WALK_HEADER).
class AutoWalker : public TskAuto {
  public:
    AutoWalker(TSK_DADDR_T block, std::ostream &err,
        std::ostream *record = nullptr, bool reopen = false)
        : m_block(block), m_err(err), m_record(record), m_reopen(reopen)
    {
        if (m_record != nullptr) {
            *m_record << AUTO_WALK_HEADER << "\n";
        }
        // Allocated names only, as the harness's own walk.
        setFileFilterFlags(TSK_FS_DIR_WALK_FLAG_ALLOC);
    }

    TSK_FILTER_ENUM filterVol(const TSK_VS_PART_INFO *) override
    {
        leave_volume();
        return TSK_FILTER_CONT;
    }

    TSK_FILTER_ENUM filterPool(const TSK_POOL_INFO *pool) override
    {
        leave_volume();
        if (m_record != nullptr) {
            *m_record << "pool\t" << pool->img_offset << "\n";
        }
        return TSK_FILTER_CONT;
    }

    TSK_FILTER_ENUM filterPoolVol(const TSK_POOL_VOLUME_INFO *vol) override
    {
        leave_volume();
        m_in_volume = vol->block == m_block;
        m_offered = vol->block;
        if (m_record != nullptr) {
            *m_record << "volume\t" << vol->block << "\t"
                      << record_text(vol->desc != nullptr ? vol->desc : "")
                      << "\t"
                      << ((vol->flags & TSK_POOL_VOLUME_FLAG_HIDDEN)
                                 ? "hidden"
                                 : "visible")
                      << "\n";
        }
        return TSK_FILTER_CONT;
    }

    TSK_FILTER_ENUM filterFs(TSK_FS_INFO *fs) override
    {
        if (m_record != nullptr) {
            *m_record << "fs\t" << offered() << "\t"
                      << record_text(tsk_fs_type_toname(fs->ftype)) << "\n";
        }
        if (!m_in_volume) {
            return TSK_FILTER_CONT;
        }
        if (++m_found > 1) {
            // Reported by result(); the first one is kept.
            return TSK_FILTER_SKIP;
        }
        if (m_reopen) {
            // Opened again by reopen(), after the walk.
            if (TskFsLocation::fromFs(fs, m_location) != 0) {
                m_location_error = tsk_error_text();
            }
            return TSK_FILTER_SKIP;
        }
        FilePtr root(tsk_fs_file_open_meta(fs, nullptr, fs->root_inum));
        if (!root || root->meta == nullptr) {
            m_root_error = tsk_error_text();
            return TSK_FILTER_SKIP;
        }
        m_entries.push_back(entry_from_meta("/", *root->meta));
        m_in_fs = true;
        return TSK_FILTER_CONT;
    }

    TSK_RETVAL_ENUM processFile(TSK_FS_FILE *file, const char *dir) override
    {
        if (!m_in_fs) {
            return TSK_OK;
        }
        const TSK_FS_NAME *name = file->name;
        if (name == nullptr || name->name == nullptr ||
            (name->flags & TSK_FS_NAME_FLAG_ALLOC) == 0 ||
            TSK_FS_ISDOT(name->name) ||
            name->meta_addr == TSK_FS_ORPHANDIR_INUM(file->fs_info) ||
            name->type == TSK_FS_NAME_TYPE_VIRT ||
            name->type == TSK_FS_NAME_TYPE_VIRT_DIR) {
            return TSK_OK;
        }
        // TskAuto gives the parent directory's path without the leading
        // slash, with a trailing one.
        const std::string path =
            "/" + std::string(dir != nullptr ? dir : "") + name->name;
        if (file->meta == nullptr) {
            problem(path, "no metadata (left out)");
            return TSK_OK;
        }
        Entry e = entry_from_meta(path, *file->meta);
        if (e.type == EntryType::File) {
            e.has_sha256 = hash_content(file, file->meta->size, e.sha256);
            if (!e.has_sha256) {
                problem(path,
                    "cannot read content (no SHA-256): " + tsk_error_text());
            }
        }
        m_entries.push_back(e);
        return TSK_OK;
    }

    uint8_t handleError() override
    {
        const std::vector<error_record> errors = getErrorList();
        if (errors.empty()) {
            return 0;
        }
        error_record rec = errors.back();
        const std::string text = errorRecordToString(rec);
        m_err << "tsk-harness: TskAuto: " << text << "\n";
        if (m_record != nullptr) {
            *m_record << "error\t" << offered() << "\t" << record_text(text)
                      << "\n";
        }
        if (m_in_fs) {
            ++m_problems;
        }
        else if (m_in_volume) {
            m_volume_errors += (m_volume_errors.empty() ? "" : "; ") + text;
        }
        return 0;
    }

    // Writes the Manifest, or an !error one if the pool volume held no file
    // system TskAuto walked, or more than one.
    int result(std::ostream &out, std::ostream &err) const
    {
        const std::string volume = "pool volume " + std::to_string(m_block);
        if (m_found == 0) {
            return whole_run_error(out, err, "auto-volume",
                volume + ": no file system walked" +
                    (m_volume_errors.empty() ? "" : ": " + m_volume_errors));
        }
        if (m_found > 1) {
            return whole_run_error(out, err, "auto-volume",
                volume + ": " + std::to_string(m_found) + " file systems");
        }
        if (!m_root_error.empty()) {
            return whole_run_error(out, err, "root", m_root_error);
        }
        ManifestWriter writer(out);
        for (const Entry &e : m_entries) {
            writer.write(e);
        }
        return m_problems == 0 ? HARNESS_OK : HARNESS_INCOMPLETE;
    }

    // With reopen, after the walk: writes the Manifest of the file system
    // whose location filterFs took, opened again through TskFsHandle, or an
    // !error one as result() does.
    int reopen(TSK_IMG_INFO *img, std::ostream &out, std::ostream &err) const
    {
        if (m_found != 1) {
            return result(out, err);
        }
        if (!m_location_error.empty()) {
            return whole_run_error(out, err, "location", m_location_error);
        }
        err << "tsk-harness: opening the file system again: "
            << (m_location.isPoolVolume() ? "pool volume " : "offset ")
            << (m_location.isPoolVolume()
                       ? std::to_string(m_location.getVolumeNumber())
                       : std::to_string(m_location.getOffset()))
            << ", members at bytes ";
        const std::vector<TSK_OFF_T> &members = m_location.getMemberOffsets();
        for (size_t i = 0; i < members.size(); ++i) {
            err << (i ? ", " : "") << members[i];
        }
        err << "\n";
        TskFsHandle handle;
        tsk_error_reset();
        if (handle.open(img, m_location) != 0) {
            return whole_run_error(out, err, "reopen", tsk_error_text());
        }
        return write_fs_manifest(handle.fs(), out, err);
    }

  private:
    void leave_volume()
    {
        m_in_volume = false;
        m_in_fs = false;
        m_offered = 0;
    }

    // The pool volume the walk is in, for the record: its block, or "-".
    std::string offered() const
    {
        return m_offered != 0 ? std::to_string(m_offered) : "-";
    }

    // Text as one record field: no tab or line break, never empty.
    static std::string record_text(std::string text)
    {
        for (char &c : text) {
            if (c == '\t' || c == '\n' || c == '\r') {
                c = ' ';
            }
        }
        return text.empty() ? "-" : text;
    }

    void problem(const std::string &path, const std::string &what)
    {
        ++m_problems;
        m_err << "tsk-harness: " << encode_bytes(path) << ": " << what << "\n";
    }

    TSK_DADDR_T m_block;
    std::ostream &m_err;
    std::ostream *m_record;    // the walk record, or none
    bool m_reopen;             // take the location instead of walking
    TskFsLocation m_location;  // with m_reopen: the one taken
    std::string m_location_error; // or why fromFs failed
    TSK_DADDR_T m_offered = 0; // the pool volume the walk is in, 0: none
    bool m_in_volume = false; // in pool volume m_block
    bool m_in_fs = false;     // walking its file system
    unsigned m_found = 0;     // file systems found in pool volume m_block
    unsigned m_problems = 0;
    std::string m_root_error;
    std::string m_volume_errors; // registered in pool volume m_block
    std::vector<Entry> m_entries;
};

int
run_auto(TSK_IMG_INFO *img, const HarnessOptions &opts, std::ostream &out,
    std::ostream &err)
{
    if (opts.walk_record) {
        err << "tsk-harness: TskAuto walk of the whole image, its record\n";
        AutoWalker walker(0, err, &out);
        if (walker.openImageHandle(img) != 0) {
            return whole_run_error(out, err, "img-open", tsk_error_text());
        }
        walker.findFilesInImg();
        return HARNESS_OK;
    }
    err << "tsk-harness: TskAuto walk of the whole image, pool volume "
        << opts.pool_volume << "\n";
    AutoWalker walker(
        static_cast<TSK_DADDR_T>(opts.pool_volume), err, nullptr, opts.reopen);
    if (walker.openImageHandle(img) != 0) {
        return whole_run_error(out, err, "img-open", tsk_error_text());
    }
    walker.findFilesInImg();
    return opts.reopen ? walker.reopen(img, out, err) : walker.result(out, err);
}

} // namespace

bool
parse_harness_args(const std::vector<std::string> &args, HarnessOptions &opts,
    bool &help, std::string &error)
{
    opts = HarnessOptions();
    help = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &a = args[i];
        if (a == "-h" || a == "--help") {
            help = true;
            return true;
        }
        if (a == "--auto") {
            opts.auto_walk = true;
            continue;
        }
        if (a == "--list-pool-volumes") {
            opts.list_pool_volumes = true;
            continue;
        }
        if (a == "--walk-record") {
            opts.walk_record = true;
            continue;
        }
        if (a == "--reopen") {
            opts.reopen = true;
            continue;
        }
        if (a == "-o" || a == "--offset" || a == "--partition" ||
            a == "--pool-volume") {
            if (i + 1 >= args.size()) {
                error = a + " needs a value";
                return false;
            }
            const std::string &v = args[++i];
            uint64_t n = 0;
            if (a == "-o") {
                opts.output = v;
            }
            else if (a == "--offset") {
                if (!parse_u64(v, n)) {
                    error = "--offset needs a number of bytes, not '" + v + "'";
                    return false;
                }
                opts.offsets.push_back(n);
            }
            else if (a == "--pool-volume") {
                if (!parse_u64(v, n) || n == 0) {
                    error =
                        "--pool-volume needs a number from 1, not '" + v + "'";
                    return false;
                }
                opts.pool_volume = n;
            }
            else {
                if (!parse_u64(v, n) || n == 0 || n > 0xffffffffu) {
                    error =
                        "--partition needs a number from 1, not '" + v + "'";
                    return false;
                }
                opts.partitions.push_back(static_cast<unsigned>(n));
            }
        }
        else if (!a.empty() && a[0] == '-') {
            error = "unknown option '" + a + "'";
            return false;
        }
        else {
            opts.images.push_back(a);
        }
    }
    if (!opts.offsets.empty() && !opts.partitions.empty()) {
        error = "--partition and --offset exclude each other";
        return false;
    }
    if (opts.list_pool_volumes && (opts.pool_volume != 0 || opts.auto_walk)) {
        error = "--list-pool-volumes excludes --pool-volume and --auto";
        return false;
    }
    if ((opts.offsets.size() > 1 || opts.partitions.size() > 1) &&
        opts.pool_volume == 0 && !opts.list_pool_volumes) {
        error = "several --partition or --offset options are the members of "
                "a pool: --pool-volume is missing";
        return false;
    }
    if (opts.walk_record &&
        (!opts.auto_walk || opts.pool_volume != 0 || opts.list_pool_volumes)) {
        error = "--walk-record needs --auto and excludes --pool-volume and "
                "--list-pool-volumes";
        return false;
    }
    if (opts.reopen &&
        (!opts.auto_walk || opts.pool_volume == 0 || opts.walk_record)) {
        error = "--reopen needs --auto and --pool-volume and excludes "
                "--walk-record";
        return false;
    }
    if (opts.auto_walk &&
        ((opts.pool_volume == 0 && !opts.walk_record) ||
            !opts.offsets.empty() || !opts.partitions.empty())) {
        error = "--auto needs --pool-volume or --walk-record and walks the "
                "whole image: no --partition or --offset";
        return false;
    }
    if (opts.images.empty()) {
        error = "missing IMAGE";
        return false;
    }
    return true;
}

Entry
entry_from_meta(const std::string &path, const TSK_FS_META &meta)
{
    Entry e;
    e.path = path;
    e.type = type_of(meta.type);
    e.inode = meta.addr;
    e.mode = static_cast<uint32_t>(meta.mode) & 07777;
    e.uid = static_cast<uint32_t>(meta.uid);
    e.gid = static_cast<uint32_t>(meta.gid);
    e.size = meta.size > 0 ? static_cast<uint64_t>(meta.size) : 0;
    e.nlink = meta.nlink > 0 ? static_cast<uint64_t>(meta.nlink) : 0;
    e.mtime = make_time(meta.mtime, meta.mtime_nano);
    e.ctime = make_time(meta.ctime, meta.ctime_nano);
    e.atime = make_time(meta.atime, meta.atime_nano);
    e.has_atime = true;
    if (meta.crtime != 0 || meta.crtime_nano != 0) {
        e.crtime = make_time(meta.crtime, meta.crtime_nano);
        e.has_crtime = true;
    }
    if (e.type == EntryType::Symlink && meta.link != nullptr) {
        e.target = meta.link;
        e.has_target = true;
    }
    return e;
}

const char POOL_VOLUMES_HEADER[] = "#tsk-pool-volumes v1";
const char AUTO_WALK_HEADER[] = "#tsk-auto-walk v1";

void
write_pool_volumes(const TSK_POOL_INFO &pool, std::ostream &out)
{
    out << POOL_VOLUMES_HEADER << "\n";
    for (const TSK_POOL_VOLUME_INFO *vol = pool.vol_list; vol != nullptr;
        vol = vol->next) {
        out << vol->block << "\t" << (vol->desc ? vol->desc : "") << "\t"
            << ((vol->flags & TSK_POOL_VOLUME_FLAG_HIDDEN) ? "hidden"
                                                           : "visible")
            << "\t"
            << ((vol->flags & TSK_POOL_VOLUME_FLAG_NOT_OPENABLE)
                       ? "not-openable"
                       : "openable")
            << "\n";
    }
}

int
write_fs_manifest(TskFsInfo &fs, std::ostream &out, std::ostream &err)
{
    // The root is read before the writer starts the Manifest. A TskFsFile
    // with no file of its own makes open() allocate one.
    tsk_error_reset();
    TskFsFile none;
    TskFsFile root;
    if (root.open(&fs, &none, fs.getRootINum()) != 0) {
        return whole_run_error(out, err, "root", tsk_error_text());
    }
    const std::unique_ptr<TskFsMeta> root_meta(root.getMeta());
    if (root_meta->getAddr() != fs.getRootINum()) {
        return whole_run_error(out, err, "root", tsk_error_text());
    }
    ManifestWriter writer(out);
    writer.write(entry_from_cpp_meta("/", *root_meta));
    CppWalk walk = {fs.getLastINum(), &writer, &err, 0};
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): flags
    const auto flags = static_cast<TSK_FS_DIR_WALK_FLAG_ENUM>(
        TSK_FS_DIR_WALK_FLAG_ALLOC | TSK_FS_DIR_WALK_FLAG_RECURSE);
    if (fs.dirWalk(fs.getRootINum(), flags, cpp_walk_cb, &walk) != 0) {
        cpp_walk_problem(
            walk, "/", "directory walk failed: " + tsk_error_text());
    }
    return walk.problems == 0 ? HARNESS_OK : HARNESS_INCOMPLETE;
}

int
run_harness(const HarnessOptions &opts, std::ostream &out, std::ostream &err)
{
    std::vector<const char *> paths;
    paths.reserve(opts.images.size());
    for (const std::string &p : opts.images) {
        paths.push_back(p.c_str());
    }
    tsk_error_reset();
    std::unique_ptr<TSK_IMG_INFO, ImgCloser> img(tsk_img_open_utf8(
        static_cast<int>(paths.size()), paths.data(), TSK_IMG_TYPE_DETECT, 0));
    if (!img) {
        return whole_run_error(out, err, "img-open", tsk_error_text());
    }
    if (opts.auto_walk) {
        return run_auto(img.get(), opts, out, err);
    }

    std::unique_ptr<TSK_VS_INFO, VsCloser> vs;
    std::unique_ptr<const TSK_POOL_INFO, PoolCloser> pool;
    std::unique_ptr<TSK_IMG_INFO, ImgCloser> pool_img;
    std::unique_ptr<TSK_FS_INFO, FsCloser> fs;
    // Where the file system or the pool's members start, in bytes.
    std::vector<TSK_OFF_T> starts;
    starts.reserve(opts.offsets.size() + opts.partitions.size());
    for (uint64_t off : opts.offsets) {
        starts.push_back(static_cast<TSK_OFF_T>(off));
    }
    const TSK_VS_PART_INFO *found = nullptr;
    if (!opts.partitions.empty()) {
        vs.reset(tsk_vs_open(img.get(), 0, TSK_VS_TYPE_DETECT));
        if (!vs) {
            return whole_run_error(out, err, "vs-open", tsk_error_text());
        }
        for (unsigned wanted : opts.partitions) {
            found = nullptr;
            unsigned allocated = 0;
            for (TSK_PNUM_T i = 0; i < vs->part_count && found == nullptr;
                ++i) {
                const TSK_VS_PART_INFO *part = tsk_vs_part_get(vs.get(), i);
                if (part != nullptr && (part->flags & TSK_VS_PART_FLAG_ALLOC) &&
                    ++allocated == wanted) {
                    found = part;
                }
            }
            if (found == nullptr) {
                return whole_run_error(out, err, "partition",
                    "no allocated partition " + std::to_string(wanted) +
                        " (the volume system has " + std::to_string(allocated) +
                        ")");
            }
            const TSK_OFF_T start =
                static_cast<TSK_OFF_T>(found->start * vs->block_size);
            err << "tsk-harness: partition " << wanted << " starts at byte "
                << start << "\n";
            starts.push_back(start);
        }
    }
    if (starts.empty()) {
        starts.push_back(0);
    }

    if (opts.list_pool_volumes) {
        std::vector<TSK_IMG_INFO *> members(starts.size(), img.get());
        tsk_error_reset();
        pool.reset(tsk_pool_open_img(static_cast<int>(members.size()),
            members.data(), starts.data(), TSK_POOL_TYPE_DETECT));
        if (!pool) {
            return whole_run_error(out, err, "pool-open", tsk_error_text());
        }
        write_pool_volumes(*pool, out);
        return HARNESS_OK;
    }

    if (opts.pool_volume != 0) {
        err << "tsk-harness: pool volume " << opts.pool_volume
            << ", members at bytes ";
        for (size_t i = 0; i < starts.size(); ++i) {
            err << (i ? ", " : "") << starts[i];
        }
        err << "\n";
        std::vector<TSK_IMG_INFO *> members(starts.size(), img.get());
        pool.reset(tsk_pool_open_img(static_cast<int>(members.size()),
            members.data(), starts.data(), TSK_POOL_TYPE_DETECT));
        if (!pool) {
            return whole_run_error(out, err, "pool-open", tsk_error_text());
        }
        tsk_error_reset();
        pool_img.reset(pool->get_img_info(
            pool.get(), static_cast<TSK_DADDR_T>(opts.pool_volume)));
        if (!pool_img) {
            return whole_run_error(out, err, "pool-volume", tsk_error_text());
        }
        // Byte 0 of the volume is at the pool's offset in the pool image,
        // where the fstools open it too.
        fs.reset(tsk_fs_open_img(
            pool_img.get(), pool->img_offset, TSK_FS_TYPE_DETECT));
    }
    else if (found != nullptr) {
        fs.reset(tsk_fs_open_vol(found, TSK_FS_TYPE_DETECT));
    }
    else {
        fs.reset(tsk_fs_open_img(img.get(), starts[0], TSK_FS_TYPE_DETECT));
    }
    if (!fs) {
        return whole_run_error(out, err, "fs-open", tsk_error_text());
    }

    // The root is read before the writer starts the Manifest: if it can't
    // be read, the Manifest is an !error one.
    FilePtr root(tsk_fs_file_open_meta(fs.get(), nullptr, fs->root_inum));
    if (!root || root->meta == nullptr) {
        return whole_run_error(out, err, "root", tsk_error_text());
    }
    ManifestWriter writer(out);
    Walker walker(fs.get(), writer, err);
    walker.run(*root->meta);
    return walker.complete() ? HARNESS_OK : HARNESS_INCOMPLETE;
}

int
harness_cli(
    const std::vector<std::string> &args, std::ostream &out, std::ostream &err)
{
    HarnessOptions opts;
    bool help = false;
    std::string error;
    if (!parse_harness_args(args, opts, help, error)) {
        err << "tsk-harness: " << error << "\n" << USAGE;
        return HARNESS_ERROR;
    }
    if (help) {
        out << USAGE;
        return HARNESS_OK;
    }
    std::ofstream file;
    if (!opts.output.empty()) {
        file.open(opts.output, std::ios::binary | std::ios::trunc);
        if (!file) {
            err << "tsk-harness: cannot write '" << opts.output << "'\n";
            return HARNESS_ERROR;
        }
    }
    std::ostream &dest = opts.output.empty() ? out : file;
    const int rc = run_harness(opts, dest, err);
    dest.flush();
    if (!dest) {
        err << "tsk-harness: write error\n";
        return HARNESS_ERROR;
    }
    return rc;
}

} // namespace tskval
