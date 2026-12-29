/*
 * Self-test of the harness (harness.h): its command line, the mapping from
 * libtsk metadata to Manifest entries, and the !error Manifests written when
 * nothing can be read, and the walk over a small ext4 image made with
 * mkfs.ext4 -d (needs e2fsprogs and fdisk, as in the devcontainer). The full
 * comparison with Ground truth is test/vm/harness/selftest.sh.
 */
#include "harness.h"

#include "manifest.h"

#include <cppunit/CompilerOutputter.h>
#include <cppunit/extensions/HelperMacros.h>
#include <cppunit/extensions/TestFactoryRegistry.h>
#include <cppunit/ui/text/TestRunner.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace tskval;

namespace {

TSK_FS_META
blank_meta()
{
    TSK_FS_META m;
    std::memset(&m, 0, sizeof(m));
    return m;
}

Manifest
parse(const std::string &text)
{
    std::istringstream in(text);
    Manifest m;
    std::string err;
    if (!read_manifest(in, m, err)) {
        CPPUNIT_FAIL("not a Manifest: " + err + "\n" + text);
    }
    return m;
}

} // namespace

class HarnessArgsTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(HarnessArgsTest);
    CPPUNIT_TEST(image_only);
    CPPUNIT_TEST(offset_and_output);
    CPPUNIT_TEST(partition);
    CPPUNIT_TEST(split_image_segments);
    CPPUNIT_TEST(pool_volume_of_partitions);
    CPPUNIT_TEST(pool_volume_of_offsets);
    CPPUNIT_TEST(auto_walk);
    CPPUNIT_TEST(list_pool_volumes);
    CPPUNIT_TEST(walk_record);
    CPPUNIT_TEST(reopen);
    CPPUNIT_TEST(help);
    CPPUNIT_TEST(bad_usage);
    CPPUNIT_TEST_SUITE_END();

    static bool fails(const std::vector<std::string> &args)
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        bool ok = parse_harness_args(args, o, help, error);
        if (!ok) {
            CPPUNIT_ASSERT_MESSAGE("error message expected", !error.empty());
        }
        return !ok;
    }

  public:
    void image_only()
    {
        HarnessOptions o;
        bool help = true;
        std::string error;
        CPPUNIT_ASSERT(parse_harness_args({"disk.img"}, o, help, error));
        CPPUNIT_ASSERT(!help);
        CPPUNIT_ASSERT(o.images == std::vector<std::string>{"disk.img"});
        CPPUNIT_ASSERT(o.offsets.empty());
        CPPUNIT_ASSERT(o.partitions.empty());
        CPPUNIT_ASSERT_EQUAL(uint64_t(0), o.pool_volume);
        CPPUNIT_ASSERT(o.output.empty());
    }

    void offset_and_output()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(parse_harness_args(
            {"--offset", "1048576", "-o", "out.manifest", "d.vmdk"}, o, help,
            error));
        CPPUNIT_ASSERT(o.offsets == std::vector<uint64_t>{1048576});
        CPPUNIT_ASSERT_EQUAL(std::string("out.manifest"), o.output);
        CPPUNIT_ASSERT(o.images == std::vector<std::string>{"d.vmdk"});
    }

    void partition()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(
            parse_harness_args({"d.img", "--partition", "4"}, o, help, error));
        CPPUNIT_ASSERT(o.partitions == std::vector<unsigned>{4});
        CPPUNIT_ASSERT(o.offsets.empty());
    }

    // A pool volume (#65): the fstools' -B number; several --partition
    // options are the members of one pool, in the order given.
    void pool_volume_of_partitions()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(parse_harness_args(
            {"--partition", "1", "--pool-volume", "3", "d.vmdk"}, o, help,
            error));
        CPPUNIT_ASSERT(o.partitions == std::vector<unsigned>{1});
        CPPUNIT_ASSERT_EQUAL(uint64_t(3), o.pool_volume);
        CPPUNIT_ASSERT(parse_harness_args(
            {"--partition", "2", "--partition", "1", "--pool-volume", "4", "d"},
            o, help, error));
        CPPUNIT_ASSERT((o.partitions == std::vector<unsigned>{2, 1}));
        CPPUNIT_ASSERT_EQUAL(uint64_t(4), o.pool_volume);
    }

    void pool_volume_of_offsets()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(parse_harness_args({"--pool-volume", "1", "pv.img"}, o,
            help, error)); // one member at offset 0
        CPPUNIT_ASSERT(o.offsets.empty() && o.partitions.empty());
        CPPUNIT_ASSERT_EQUAL(uint64_t(1), o.pool_volume);
        CPPUNIT_ASSERT(
            parse_harness_args({"--offset", "0", "--offset", "2097152",
                                   "--pool-volume", "2", "a.img"},
                o, help, error));
        CPPUNIT_ASSERT((o.offsets == std::vector<uint64_t>{0, 2097152}));
    }

    // A TskAuto walk of the whole image (#68), for the file system in one
    // pool volume.
    void auto_walk()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(!o.auto_walk);
        CPPUNIT_ASSERT(parse_harness_args(
            {"--auto", "--pool-volume", "2", "d.vmdk"}, o, help, error));
        CPPUNIT_ASSERT(o.auto_walk);
        CPPUNIT_ASSERT_EQUAL(uint64_t(2), o.pool_volume);
        CPPUNIT_ASSERT(o.offsets.empty() && o.partitions.empty());
    }

    // The volume list of a pool (#70): its members at partitions or
    // offsets, or one at offset 0; not with a pool volume or TskAuto.
    void list_pool_volumes()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(!o.list_pool_volumes);
        CPPUNIT_ASSERT(
            parse_harness_args({"--list-pool-volumes", "--partition", "1",
                                   "--partition", "2", "d.vmdk"},
                o, help, error));
        CPPUNIT_ASSERT(o.list_pool_volumes);
        CPPUNIT_ASSERT((o.partitions == std::vector<unsigned>{1, 2}));
        CPPUNIT_ASSERT_EQUAL(uint64_t(0), o.pool_volume);
        CPPUNIT_ASSERT(parse_harness_args(
            {"--list-pool-volumes", "pv.img"}, o, help, error));
        CPPUNIT_ASSERT(o.list_pool_volumes);
        CPPUNIT_ASSERT(o.offsets.empty() && o.partitions.empty());
        CPPUNIT_ASSERT(
            fails({"--list-pool-volumes", "--pool-volume", "1", "pv.img"}));
        CPPUNIT_ASSERT(fails({"--list-pool-volumes", "--auto", "pv.img"}));
        CPPUNIT_ASSERT(fails(
            {"--list-pool-volumes", "--auto", "--pool-volume", "1", "pv.img"}));
    }

    // The record of a whole TskAuto walk (#78): the whole image, no pool
    // volume, no place, not with the volume list.
    void walk_record()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(!o.walk_record);
        CPPUNIT_ASSERT(parse_harness_args(
            {"--auto", "--walk-record", "-o", "r.txt", "d.vmdk"}, o, help,
            error));
        CPPUNIT_ASSERT(o.auto_walk && o.walk_record);
        CPPUNIT_ASSERT_EQUAL(uint64_t(0), o.pool_volume);
        CPPUNIT_ASSERT_EQUAL(std::string("r.txt"), o.output);
        CPPUNIT_ASSERT(fails({"--walk-record", "d.img"})); // needs --auto
        CPPUNIT_ASSERT(
            fails({"--auto", "--walk-record", "--pool-volume", "1", "d.img"}));
        CPPUNIT_ASSERT(
            fails({"--auto", "--walk-record", "--partition", "1", "d.img"}));
        CPPUNIT_ASSERT(
            fails({"--auto", "--walk-record", "--offset", "0", "d.img"}));
        CPPUNIT_ASSERT(
            fails({"--auto", "--walk-record", "--list-pool-volumes", "d"}));
    }

    void reopen()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(!o.reopen);
        CPPUNIT_ASSERT(parse_harness_args(
            {"--auto", "--reopen", "--pool-volume", "3", "d.vmdk"}, o, help,
            error));
        CPPUNIT_ASSERT(o.auto_walk && o.reopen);
        CPPUNIT_ASSERT_EQUAL(uint64_t(3), o.pool_volume);
        // needs --auto and --pool-volume, excludes --walk-record
        CPPUNIT_ASSERT(fails({"--reopen", "--pool-volume", "1", "d.img"}));
        CPPUNIT_ASSERT(fails({"--auto", "--reopen", "d.img"}));
        CPPUNIT_ASSERT(fails({"--auto", "--reopen", "--walk-record", "d.img"}));
    }

    void split_image_segments()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(parse_harness_args({"d.001", "d.002"}, o, help, error));
        CPPUNIT_ASSERT_EQUAL(size_t(2), o.images.size());
    }

    void help()
    {
        HarnessOptions o;
        bool help = false;
        std::string error;
        CPPUNIT_ASSERT(parse_harness_args({"--help"}, o, help, error));
        CPPUNIT_ASSERT(help);
    }

    void bad_usage()
    {
        CPPUNIT_ASSERT(fails({}));                           // no image
        CPPUNIT_ASSERT(fails({"--offset"}));                 // no value
        CPPUNIT_ASSERT(fails({"--offset", "12k", "d.img"})); // not a number
        CPPUNIT_ASSERT(fails({"--offset", "-1", "d.img"}));  // negative
        CPPUNIT_ASSERT(fails({"--offset", "99999999999999999999", "d.img"}));
        CPPUNIT_ASSERT(fails({"--partition", "0", "d.img"})); // 1-based
        CPPUNIT_ASSERT(fails({"--partition", "x", "d.img"}));
        CPPUNIT_ASSERT(fails({"--partition", "1", "--offset", "0", "d.img"}));
        CPPUNIT_ASSERT(fails({"--pool-volume", "0", "d.img"})); // 0: no pool
        CPPUNIT_ASSERT(fails({"--pool-volume", "x", "d.img"}));
        CPPUNIT_ASSERT(fails({"--pool-volume"}));
        // Several members only make sense for a pool.
        CPPUNIT_ASSERT(fails({"--partition", "1", "--partition", "2", "d"}));
        CPPUNIT_ASSERT(fails({"--offset", "0", "--offset", "512", "d"}));
        CPPUNIT_ASSERT(fails({"--partition", "1", "--offset", "0",
            "--pool-volume", "1", "d.img"}));
        // --auto walks the whole image: one pool volume, no place.
        CPPUNIT_ASSERT(fails({"--auto", "d.img"}));
        CPPUNIT_ASSERT(fails(
            {"--auto", "--partition", "1", "--pool-volume", "1", "d.img"}));
        CPPUNIT_ASSERT(
            fails({"--auto", "--offset", "0", "--pool-volume", "1", "d.img"}));
        CPPUNIT_ASSERT(fails({"--bogus", "d.img"}));
        CPPUNIT_ASSERT(fails({"-o"}));
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(HarnessArgsTest);

class EntryFromMetaTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(EntryFromMetaTest);
    CPPUNIT_TEST(regular_file_fields);
    CPPUNIT_TEST(types);
    CPPUNIT_TEST(crtime_zero_means_absent);
    CPPUNIT_TEST(symlink_target);
    CPPUNIT_TEST_SUITE_END();

  public:
    void regular_file_fields()
    {
        TSK_FS_META m = blank_meta();
        m.type = TSK_FS_META_TYPE_REG;
        m.addr = 12;
        // libtsk stores OR-ed permission bits in this enum.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        m.mode = static_cast<TSK_FS_META_MODE_ENUM>(04751);
        m.nlink = 2;
        m.size = 3;
        m.uid = 1000;
        m.gid = 100;
        m.mtime = -2;
        m.mtime_nano = 500000000;
        m.ctime = 1700000000;
        m.ctime_nano = 123456789;
        m.atime = 5;
        m.atime_nano = 6;
        m.crtime = 1600000000;
        m.crtime_nano = 1;
        Entry e = entry_from_meta("/a/b", m);
        // The Manifest line, as documented in test/vm/README.md.
        CPPUNIT_ASSERT_EQUAL(
            std::string(
                "/a/b\tfile\t12\t4751\t1000\t100\t3\t2\t-\t-\t"
                "-1500000000\t1700000000123456789\t1600000000000000001\t"
                "5000000006"),
            format_entry(e));
    }

    void types()
    {
        const struct {
            TSK_FS_META_TYPE_ENUM tsk;
            const char *manifest;
        } cases[] = {
            {TSK_FS_META_TYPE_REG, "file"},
            {TSK_FS_META_TYPE_DIR, "dir"},
            {TSK_FS_META_TYPE_LNK, "symlink"},
            {TSK_FS_META_TYPE_CHR, "chr"},
            {TSK_FS_META_TYPE_BLK, "blk"},
            {TSK_FS_META_TYPE_FIFO, "fifo"},
            {TSK_FS_META_TYPE_SOCK, "sock"},
            {TSK_FS_META_TYPE_UNDEF, "other"},
            {TSK_FS_META_TYPE_WHT, "other"},
            {TSK_FS_META_TYPE_SHAD, "other"},
        };
        for (const auto &c : cases) {
            TSK_FS_META m = blank_meta();
            m.type = c.tsk;
            std::string line = format_entry(entry_from_meta("/x", m));
            CPPUNIT_ASSERT_EQUAL(std::string("/x\t") + c.manifest + "\t",
                line.substr(0, 4 + std::strlen(c.manifest)));
        }
    }

    void crtime_zero_means_absent()
    {
        TSK_FS_META m = blank_meta();
        m.type = TSK_FS_META_TYPE_REG;
        Entry e = entry_from_meta("/x", m);
        CPPUNIT_ASSERT(!e.has_crtime);
        CPPUNIT_ASSERT(e.has_atime);
        m.crtime_nano = 1; // 1 ns after the epoch is a real crtime
        CPPUNIT_ASSERT(entry_from_meta("/x", m).has_crtime);
    }

    void symlink_target()
    {
        TSK_FS_META m = blank_meta();
        m.type = TSK_FS_META_TYPE_LNK;
        m.size = 9;
        char target[] = "../t a\xe9";
        m.link = target;
        Entry e = entry_from_meta("/l", m);
        CPPUNIT_ASSERT(e.has_target);
        CPPUNIT_ASSERT_EQUAL(std::string("../t a\xe9"), e.target);
        CPPUNIT_ASSERT(!e.has_sha256);
        m.link = nullptr;
        CPPUNIT_ASSERT(!entry_from_meta("/l", m).has_target);
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(EntryFromMetaTest);

// Images that hold no file system: every run writes an !error Manifest.
class HarnessErrorTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(HarnessErrorTest);
    CPPUNIT_TEST(missing_image);
    CPPUNIT_TEST(no_file_system);
    CPPUNIT_TEST(no_volume_system);
    CPPUNIT_TEST(offset_past_the_end);
    CPPUNIT_TEST(no_pool);
    CPPUNIT_TEST(no_pool_in_two_members);
    CPPUNIT_TEST(auto_walk_finds_no_pool_volume);
    CPPUNIT_TEST(cli_writes_the_output_file);
    CPPUNIT_TEST_SUITE_END();

    std::string m_dir;
    std::string m_zeros; // 1 MiB of zeros

    Manifest run(const HarnessOptions &o, int expectedExit)
    {
        std::ostringstream out, err;
        int rc = run_harness(o, out, err);
        CPPUNIT_ASSERT_EQUAL_MESSAGE(err.str(), expectedExit, rc);
        return parse(out.str());
    }

  public:
    void setUp() override
    {
        char tmpl[] = "/tmp/harness-selftest-XXXXXX";
        CPPUNIT_ASSERT(mkdtemp(tmpl) != nullptr);
        m_dir = tmpl;
        m_zeros = m_dir + "/zeros.img";
        std::ofstream f(m_zeros, std::ios::binary);
        f << std::string(1 << 20, '\0');
    }

    void tearDown() override
    {
        std::remove(m_zeros.c_str());
        std::remove((m_dir + "/out").c_str());
        rmdir(m_dir.c_str());
    }

    void missing_image()
    {
        HarnessOptions o;
        o.images = {m_dir + "/nonexistent.img"};
        Manifest m = run(o, HARNESS_INCOMPLETE);
        CPPUNIT_ASSERT(m.has_error);
        CPPUNIT_ASSERT_EQUAL(std::string("img-open"), m.error_code);
        CPPUNIT_ASSERT(!m.error_detail.empty());
        CPPUNIT_ASSERT(m.entries.empty());
    }

    void no_file_system()
    {
        HarnessOptions o;
        o.images = {m_zeros};
        Manifest m = run(o, HARNESS_INCOMPLETE);
        CPPUNIT_ASSERT_EQUAL(std::string("fs-open"), m.error_code);
    }

    void no_volume_system()
    {
        HarnessOptions o;
        o.images = {m_zeros};
        o.partitions = {1};
        Manifest m = run(o, HARNESS_INCOMPLETE);
        CPPUNIT_ASSERT_EQUAL(std::string("vs-open"), m.error_code);
    }

    void offset_past_the_end()
    {
        HarnessOptions o;
        o.images = {m_zeros};
        o.offsets = {2 << 20};
        Manifest m = run(o, HARNESS_INCOMPLETE);
        CPPUNIT_ASSERT_EQUAL(std::string("fs-open"), m.error_code);
    }

    // A pool volume where no pool is: pool-open, with libtsk's error.
    void no_pool()
    {
        HarnessOptions o;
        o.images = {m_zeros};
        o.pool_volume = 1;
        Manifest m = run(o, HARNESS_INCOMPLETE);
        CPPUNIT_ASSERT_EQUAL(std::string("pool-open"), m.error_code);
        CPPUNIT_ASSERT(!m.error_detail.empty());
        CPPUNIT_ASSERT(m.entries.empty());
    }

    void no_pool_in_two_members()
    {
        HarnessOptions o;
        o.images = {m_zeros};
        o.offsets = {0, 512 << 10};
        o.pool_volume = 2;
        std::ostringstream out, err;
        CPPUNIT_ASSERT_EQUAL(int(HARNESS_INCOMPLETE), run_harness(o, out, err));
        CPPUNIT_ASSERT_EQUAL(
            std::string("pool-open"), parse(out.str()).error_code);
        CPPUNIT_ASSERT_MESSAGE(err.str(),
            err.str().find("pool volume 2, members at bytes 0, 524288") !=
                std::string::npos);
    }

    // A TskAuto walk that reaches no file system in the pool volume:
    // auto-volume.
    void auto_walk_finds_no_pool_volume()
    {
        HarnessOptions o;
        o.images = {m_zeros};
        o.auto_walk = true;
        o.pool_volume = 1;
        Manifest m = run(o, HARNESS_INCOMPLETE);
        CPPUNIT_ASSERT_EQUAL(std::string("auto-volume"), m.error_code);
        CPPUNIT_ASSERT(!m.error_detail.empty());
        CPPUNIT_ASSERT(m.entries.empty());
    }

    void cli_writes_the_output_file()
    {
        std::ostringstream out, err;
        const std::string file = m_dir + "/out";
        CPPUNIT_ASSERT_EQUAL(int(HARNESS_INCOMPLETE),
            harness_cli({"-o", file, m_zeros}, out, err));
        CPPUNIT_ASSERT(out.str().empty());
        std::ifstream in(file, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        CPPUNIT_ASSERT_EQUAL(
            std::string("fs-open"), parse(text.str()).error_code);

        std::ostringstream out2, err2;
        CPPUNIT_ASSERT_EQUAL(int(HARNESS_ERROR),
            harness_cli({"-o", m_dir + "/no/such/dir", m_zeros}, out2, err2));
        CPPUNIT_ASSERT_EQUAL(int(HARNESS_ERROR), harness_cli({}, out2, err2));
        std::ostringstream helpOut, helpErr;
        CPPUNIT_ASSERT_EQUAL(
            int(HARNESS_OK), harness_cli({"-h"}, helpOut, helpErr));
        CPPUNIT_ASSERT(helpOut.str().find("Usage:") != std::string::npos);
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(HarnessErrorTest);

namespace {

int
remove_one(const char *path, const struct stat *, int, struct FTW *)
{
    return std::remove(path);
}

void
sh(const std::string &cmd)
{
    const std::string full = "PATH=\"$PATH:/usr/sbin:/sbin\"; " + cmd;
    // The fixture runs mkfs.ext4, sfdisk and dd through the shell, on paths
    // it made itself.
    // NOLINTNEXTLINE(bugprone-command-processor)
    const int rc = std::system(full.c_str());
    CPPUNIT_ASSERT_EQUAL_MESSAGE("command failed: " + cmd, 0, rc);
}

} // namespace

// The walk over a real file system: a small ext4 image, bare and inside a
// GPT disk image.
class HarnessWalkTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(HarnessWalkTest);
    CPPUNIT_TEST(records_every_allocated_entry_in_order);
    CPPUNIT_TEST(content_links_and_types);
    CPPUNIT_TEST(partition_found_through_the_volume_system);
    CPPUNIT_TEST(partition_by_offset);
    CPPUNIT_TEST(missing_partition);
    CPPUNIT_TEST(pool_member_found_through_the_volume_system);
    CPPUNIT_TEST(missing_pool_member_partition);
    CPPUNIT_TEST_SUITE_END();

    std::string m_dir;
    std::string m_fs;   // bare ext4 image
    std::string m_disk; // GPT disk, the ext4 image at 1 MiB

    std::string run_text(const HarnessOptions &o, int expectedExit)
    {
        std::ostringstream out, err;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            err.str(), expectedExit, run_harness(o, out, err));
        return out.str();
    }

    std::string fs_manifest()
    {
        HarnessOptions o;
        o.images = {m_fs};
        return run_text(o, HARNESS_OK);
    }

  public:
    void setUp() override
    {
        char tmpl[] = "/tmp/harness-walk-XXXXXX";
        CPPUNIT_ASSERT(mkdtemp(tmpl) != nullptr);
        m_dir = tmpl;
        m_fs = m_dir + "/fs.img";
        m_disk = m_dir + "/disk.img";
        const std::string t = m_dir + "/tree";
        sh("mkdir -p '" + t + "/d' && printf abc >'" + t + "/d/f' && : >'" + t +
            "/empty' && ln '" + t + "/d/f' '" + t + "/d/h' && ln -s d/f '" + t +
            "/link' && mkfifo '" + t + "/fifo'");
        sh("mkfs.ext4 -q -F -I 256 -d '" + t + "' '" + m_fs + "' 4M");
        sh("truncate -s 6M '" + m_disk +
            "' && printf 'label: gpt\\nstart=2048, "
            "size=8192\\n' | sfdisk -q '" +
            m_disk + "' >/dev/null && dd if='" + m_fs + "' of='" + m_disk +
            "' bs=1M seek=1 conv=notrunc status=none");
    }

    void tearDown() override
    {
        nftw(m_dir.c_str(), remove_one, 16, FTW_DEPTH | FTW_PHYS);
    }

    // Only allocated names, no ".", ".." or $OrphanFiles, each directory's
    // names sorted bytewise, a directory before its contents.
    void records_every_allocated_entry_in_order()
    {
        Manifest m = parse(fs_manifest());
        std::vector<std::string> paths;
        paths.reserve(m.entries.size());
        for (const Entry &e : m.entries) {
            paths.push_back(e.path);
        }
        const std::vector<std::string> expected = {"/", "/d", "/d/f", "/d/h",
            "/empty", "/fifo", "/link", "/lost+found"};
        CPPUNIT_ASSERT(expected == paths);
    }

    void content_links_and_types()
    {
        Manifest m = parse(fs_manifest());
        auto find = [&m](const std::string &path) {
            for (const Entry &e : m.entries) {
                if (e.path == path) {
                    return e;
                }
            }
            CPPUNIT_FAIL("no entry " + path);
            return Entry();
        };
        const Entry root = find("/");
        CPPUNIT_ASSERT(root.type == EntryType::Dir);
        CPPUNIT_ASSERT_EQUAL(uint64_t(2), root.inode); // ext4's root inode
        const Entry f = find("/d/f");
        const Entry h = find("/d/h");
        CPPUNIT_ASSERT(f.type == EntryType::File);
        CPPUNIT_ASSERT_EQUAL(std::string("ba7816bf8f01cfea414140de5dae2223"
                                         "b00361a396177a9cb410ff61f20015ad"),
            f.sha256);
        CPPUNIT_ASSERT_EQUAL(uint64_t(3), f.size);
        CPPUNIT_ASSERT_EQUAL(f.inode, h.inode);
        CPPUNIT_ASSERT_EQUAL(uint64_t(2), f.nlink);
        CPPUNIT_ASSERT_EQUAL(f.sha256, h.sha256);
        const Entry empty = find("/empty");
        CPPUNIT_ASSERT_EQUAL(std::string("e3b0c44298fc1c149afbf4c8996fb924"
                                         "27ae41e4649b934ca495991b7852b855"),
            empty.sha256);
        const Entry link = find("/link");
        CPPUNIT_ASSERT(link.type == EntryType::Symlink);
        CPPUNIT_ASSERT(link.has_target);
        CPPUNIT_ASSERT_EQUAL(std::string("d/f"), link.target);
        CPPUNIT_ASSERT(!link.has_sha256);
        const Entry fifo = find("/fifo");
        CPPUNIT_ASSERT(fifo.type == EntryType::Fifo);
        CPPUNIT_ASSERT(!fifo.has_sha256);
        CPPUNIT_ASSERT(find("/d").type == EntryType::Dir);
    }

    void partition_found_through_the_volume_system()
    {
        HarnessOptions o;
        o.images = {m_disk};
        o.partitions = {1};
        CPPUNIT_ASSERT_EQUAL(fs_manifest(), run_text(o, HARNESS_OK));
    }

    void partition_by_offset()
    {
        HarnessOptions o;
        o.images = {m_disk};
        o.offsets = {1 << 20};
        CPPUNIT_ASSERT_EQUAL(fs_manifest(), run_text(o, HARNESS_OK));
    }

    // The member's offset comes from the volume system; an ext4 file system
    // there is no pool.
    void pool_member_found_through_the_volume_system()
    {
        HarnessOptions o;
        o.images = {m_disk};
        o.partitions = {1};
        o.pool_volume = 1;
        std::ostringstream out, err;
        CPPUNIT_ASSERT_EQUAL(int(HARNESS_INCOMPLETE), run_harness(o, out, err));
        CPPUNIT_ASSERT_EQUAL(
            std::string("pool-open"), parse(out.str()).error_code);
        CPPUNIT_ASSERT_MESSAGE(err.str(),
            err.str().find("pool volume 1, members at bytes 1048576") !=
                std::string::npos);
    }

    void missing_pool_member_partition()
    {
        HarnessOptions o;
        o.images = {m_disk};
        o.partitions = {1, 2};
        o.pool_volume = 1;
        Manifest m = parse(run_text(o, HARNESS_INCOMPLETE));
        CPPUNIT_ASSERT_EQUAL(std::string("partition"), m.error_code);
    }

    void missing_partition()
    {
        HarnessOptions o;
        o.images = {m_disk};
        o.partitions = {2};
        Manifest m = parse(run_text(o, HARNESS_INCOMPLETE));
        CPPUNIT_ASSERT(m.has_error);
        CPPUNIT_ASSERT_EQUAL(std::string("partition"), m.error_code);
        CPPUNIT_ASSERT(m.entries.empty());
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(HarnessWalkTest);

// The record of a whole TskAuto walk (--auto --walk-record, #78), on the
// committed LVM Fixture images (test/vm/fixtures/lvm/, unpacked here; the
// self-test runs from the repository root).
class HarnessWalkRecordTest : public CppUnit::TestFixture {
    CPPUNIT_TEST_SUITE(HarnessWalkRecordTest);
    CPPUNIT_TEST(hidden_volumes_are_not_offered_unsupported_are_one_error);
    CPPUNIT_TEST(whole_disk_physical_volume_walks_every_volume);
    CPPUNIT_TEST_SUITE_END();

    std::string m_dir;

    // The Fixture image NAME.img, unpacked into the test's directory.
    std::string fixture(const std::string &name)
    {
        const std::string img = m_dir + "/" + name + ".img";
        sh("xz -dc test/vm/fixtures/lvm/" + name + ".img.xz >'" + img + "'");
        return img;
    }

    // The record's lines, each split at tabs; an error line's text is
    // checked to be there, then left out.
    static std::vector<std::vector<std::string>> lines_of(
        const std::string &text)
    {
        std::vector<std::vector<std::string>> out;
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            std::vector<std::string> f;
            size_t start = 0;
            for (;;) {
                const size_t tab = line.find('\t', start);
                f.push_back(line.substr(start, tab - start));
                if (tab == std::string::npos) {
                    break;
                }
                start = tab + 1;
            }
            if (f[0] == "error") {
                CPPUNIT_ASSERT_EQUAL_MESSAGE(line, size_t(3), f.size());
                CPPUNIT_ASSERT_MESSAGE(line, !f[2].empty());
                f.pop_back();
            }
            out.push_back(f);
        }
        return out;
    }

    std::vector<std::vector<std::string>> record(
        const std::string &image, int expectedExit)
    {
        HarnessOptions o;
        o.images = {image};
        o.auto_walk = true;
        o.walk_record = true;
        std::ostringstream out, err;
        CPPUNIT_ASSERT_EQUAL_MESSAGE(
            err.str(), expectedExit, run_harness(o, out, err));
        return lines_of(out.str());
    }

  public:
    void setUp() override
    {
        char tmpl[] = "/tmp/harness-record-XXXXXX";
        CPPUNIT_ASSERT(mkdtemp(tmpl) != nullptr);
        m_dir = tmpl;
    }

    void tearDown() override
    {
        nftw(m_dir.c_str(), remove_one, 16, FTW_DEPTH | FTW_PHYS);
    }

    // hidden (one physical volume on the whole image): data is walked as
    // ext4; the thin pool and the thin volume, visible but not openable,
    // are offered and get one error each; the hidden lvol0_pmspare,
    // pool_tmeta and pool_tdata are not offered at all.
    void hidden_volumes_are_not_offered_unsupported_are_one_error()
    {
        const std::vector<std::vector<std::string>> expected = {
            {"#tsk-auto-walk v1"},
            {"pool", "0"},
            {"volume", "1", "data", "visible"},
            {"fs", "1", "ext4"},
            {"volume", "2", "pool", "visible"},
            {"error", "2"},
            {"volume", "3", "thin", "visible"},
            {"error", "3"},
        };
        CPPUNIT_ASSERT(expected == record(fixture("hidden"), HARNESS_OK));
    }

    // single: a physical volume on the whole image, no volume system; both
    // volumes walked, each with its own file system type, no error. The
    // record replaces the Manifest: no Manifest line in it.
    void whole_disk_physical_volume_walks_every_volume()
    {
        const std::vector<std::vector<std::string>> expected = {
            {"#tsk-auto-walk v1"},
            {"pool", "0"},
            {"volume", "1", "xfs", "visible"},
            {"fs", "1", "xfs"},
            {"volume", "2", "ext4", "visible"},
            {"fs", "2", "ext4"},
        };
        CPPUNIT_ASSERT(expected == record(fixture("single"), HARNESS_OK));
    }
};
CPPUNIT_TEST_SUITE_REGISTRATION(HarnessWalkRecordTest);

int
main()
{
    CppUnit::TextUi::TestRunner runner;
    runner.addTest(CppUnit::TestFactoryRegistry::getRegistry().makeTest());
    runner.setOutputter(
        new CppUnit::CompilerOutputter(&runner.result(), std::cerr));
    return runner.run() ? 0 : 1;
}
