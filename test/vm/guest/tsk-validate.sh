#!/bin/bash
# Guest-side helper of the validate command (test/vm/README.md, "Gate 3:
# Strict checks"). The host copies it, with the static guest build, to
# /root/tsk-validate in the Validation VM and runs one step per SSH call:
#
#   tsk-validate.sh tools                      run each static tool once (no glibc errors)
#   tsk-validate.sh check-mount DEV MNT        DEV is mounted on MNT
#   tsk-validate.sh corpus MNT SIZE CHURN DELETED
#                                              (re)generate the Test corpus in MNT/corpus;
#                                              the churn's deleted inodes into DELETED
#   tsk-validate.sh corpus-formats MNT DEV CHURN
#                                              XFS: check the corpus's on-disk formats, and
#                                              the churn's inode B+tree if CHURN > 0
#   tsk-validate.sh freeze MNT SECONDS         sync, arm the unfreeze timer, fsfreeze -f
#   tsk-validate.sh unfreeze MNT               fsfreeze -u if frozen, disarm the timer
#   tsk-validate.sh capture MNT OUT            Ground truth of MNT into OUT
#   tsk-validate.sh capture-fs MNT OUT         Ground truth of the file system on MNT
#                                              alone, without what is mounted below it
#   tsk-validate.sh flush DEV...               flush each DEV's buffer cache, drop page caches
#   tsk-validate.sh run DEV OUT [ARG...]       Guest-side run: the harness on DEV into OUT, with
#                                              the harness options ARG (an LVM volume:
#                                              --partition N... --pool-volume N)
#   tsk-validate.sh pstat VG DEV PART DIR [MEMBERS]
#                                              the pool volume list check (#66): VG's
#                                              metadata as LVM writes it (DIR/vgcfgbackup.txt)
#                                              and pstat on partition PART of DEV (DIR/pstat.*);
#                                              the pool volume flags check (#70): the volume
#                                              list of the pool of partitions MEMBERS (1,2)
#                                              (DIR/pool-volumes.*); the TskAuto walk record
#                                              check (#78): blkid's type of each visible
#                                              volume (DIR/lv-types.txt) and the walk's
#                                              record (DIR/walk.*)
#   tsk-validate.sh pool-volume VG LV          the -B number of LV (its position in VG's
#                                              metadata, from 1), from vgcfgbackup
#   tsk-validate.sh capture-tools MNT DEV DIR PATH...
#                                              Ground truth of the CLI tool checks into DIR:
#                                              the file-system summary, stat of each PATH
#   tsk-validate.sh capture-walks MNT DEV DIR PATH...
#                                              Ground truth of the walk checks into DIR: the walk
#                                              record (xfs_db, xfs_bmap or dumpe2fs, debugfs of
#                                              each PATH) and the blocks to ask ifind -d about
#   tsk-validate.sh run-tools DEV DIR [PART [POOL-VOLUME]]
#                                              CLI tool checks: fls, icat, fsstat, istat, ils,
#                                              ifind, blkls on DEV into DIR/tools (DIR: capture,
#                                              capture-tools, capture-walks); DEV a disk with
#                                              PART, and an LVM volume's -B
#   tsk-validate.sh lvm-fixture DIR NAME       attach the LVM Fixture image NAME (DIR: its
#                                              .img.xz files and NAME.volumes) on read-only
#                                              loop devices, list its volumes with lvs,
#                                              activate the visible openable ones and hash them
#   tsk-validate.sh break-locate MNT DEV PATH  test hook: where PATH's first byte is on DEV
#   tsk-validate.sh break                      test hook: flip that byte on DEV
#   tsk-validate.sh restore                    test hook: put the byte back
#
# The exit status is the step's: 0 on success. capture and run pass through
# the exit status of capture-ground-truth and tsk-harness (1: incomplete).
set -uo pipefail
PATH=/usr/sbin:/usr/bin:/sbin:/bin

HERE=$(cd "$(dirname "$0")" && pwd)
BIN=$HERE/bin
BREAK_STATE=$HERE/break.state

die() {
    echo "tsk-validate.sh: $*" >&2
    exit 1
}

# One systemd timer per mount point unfreezes it if the host never does
# (the host was killed, or lost the connection).
timer_unit() {
    local m=${1#/}
    echo "tsk-validate-unfreeze-${m//\//-}"
}

cmd_tools() {
    local t rc=0 out st
    for t in "$BIN"/*; do
        # -V for the TSK tools, --help for ours: either way the binary must
        # start, which it can't if it needs a newer glibc than the guest's.
        # 126 and above: not executable, not found, or killed by a signal.
        case ${t##*/} in
        tsk-harness | capture-ground-truth | tsk-corpus | check-tool) out=$("$t" --help 2>&1) ;;
        *) out=$("$t" -V 2>&1) ;;
        esac
        st=$?
        if ((st >= 126)) || grep -q 'GLIBC_\|not found\|cannot execute' <<<"$out"; then
            echo "FAIL ${t##*/} (exit $st): $out"
            rc=1
        else
            echo "OK   ${t##*/}: $(head -n1 <<<"$out")"
        fi
    done
    return "$rc"
}

cmd_check_mount() {
    local dev=$1 mnt=$2 src
    src=$(findmnt -no SOURCE --mountpoint "$mnt") || die "nothing is mounted on $mnt"
    [[ $src == "$dev" ]] || die "$mnt is mounted from $src, not $dev"
}

# The Test corpus (#19): generated afresh in MNT/corpus in each run, from the
# generator's fixed seed. Its record (made and not-made features) goes to
# standard output. SIZE is the size of /files/large.bin, CHURN the number of
# files of its churn (#58; 0: none), whose deleted inodes go to DELETED.
cmd_corpus() {
    local mnt=$1 size=$2 churn=$3 deleted=$4 c=$1/corpus
    rm -rf "$c" || die "could not remove the old corpus $c"
    "$BIN/tsk-corpus" --large-size "$size" --churn "$churn" \
        --deleted-inodes "$deleted" "$c"
}

# The magic of the directory block xfs_db printed, or nothing if the block is
# unmapped (xfs_db then stays on the inode, whose core.magic doesn't count).
xfs_block_magic() {
    grep -v '^core\.' | sed -nE 's/^[^ ]*magic = (0x[0-9a-f]+)$/\1/p' | head -n1
}

# Checks with xfs_db that the corpus's directories and its extent B+tree file
# really have the on-disk format each was made for. Run in the frozen window,
# after flush, so the device holds the current metadata. One line per path:
# "OK   /path format: detail" or "FAIL /path: ...". Not XFS: one SKIP line.
# CHURN is the number of files the corpus's churn made (0: none).
cmd_corpus_formats() {
    local mnt=$1 dev=$2 churn=$3 fstype info bs dirbs leafblk spec path want ino out
    local fmt size next first leaf got detail rc=0
    fstype=$(findmnt -no FSTYPE --mountpoint "$mnt") || die "nothing is mounted on $mnt"
    if [[ $fstype != xfs ]]; then
        echo "SKIP $mnt is $fstype: the formats are XFS formats"
        return 0
    fi
    info=$(xfs_info "$mnt") || die "xfs_info $mnt failed"
    bs=$(sed -nE 's/^data +=.* bsize=([0-9]+).*/\1/p' <<<"$info")
    dirbs=$(sed -nE 's/^naming +=version 2 +bsize=([0-9]+).*/\1/p' <<<"$info")
    [[ $bs =~ ^[0-9]+$ && $dirbs =~ ^[0-9]+$ ]] || die "cannot parse xfs_info $mnt: $info"
    leafblk=$(((32 << 30) / bs)) # XFS_DIR2_LEAF_OFFSET, in file system blocks
    for spec in "dirs/shortform shortform" "dirs/block block" "dirs/leaf leaf" \
        "dirs/node node" "dirs/btree btree" "fragmented/extents.bin btree"; do
        read -r path want <<<"$spec"
        if ! ino=$(stat -c %i "$mnt/corpus/$path"); then
            echo "FAIL /corpus/$path: missing"
            rc=1
            continue
        fi
        out=$(xfs_db -r -c "inode $ino" -c "print core.format core.size core.nextents" "$dev" 2>&1)
        fmt=$(sed -nE 's/^core\.format = ([0-9]+).*/\1/p' <<<"$out")
        size=$(sed -nE 's/^core\.size = ([0-9]+)$/\1/p' <<<"$out")
        next=$(sed -nE 's/^core\.nextents = ([0-9]+)$/\1/p' <<<"$out")
        first= leaf=
        if [[ $path == dirs/* && $fmt == 2 ]]; then
            first=$(xfs_db -r -c "inode $ino" -c "dblock 0" -c print "$dev" 2>/dev/null | xfs_block_magic)
            leaf=$(xfs_db -r -c "inode $ino" -c "dblock $leafblk" -c print "$dev" 2>/dev/null | xfs_block_magic)
            case $leaf in
            0x3df1 | 0xd2f1) leaf=leaf ;; # XFS_DIR3_LEAF1_MAGIC, XFS_DIR2_LEAF1_MAGIC
            0x3ebe | 0xfebe) leaf=node ;; # XFS_DA3_NODE_MAGIC, XFS_DA_NODE_MAGIC
            '') ;;
            *) leaf="magic $leaf" ;;
            esac
        fi
        case $fmt in
        1) got=shortform ;;
        3) got=btree ;;
        2)
            # XDB3 (v5) or XD2B (v4): a block directory's single block.
            if [[ $path == dirs/* && -z $leaf && $size == "$dirbs" &&
                ($first == 0x58444233 || $first == 0x58443242) ]]; then
                got=block
            elif [[ -n $leaf ]]; then
                got=$leaf
            else
                got=extents
            fi
            ;;
        *) got="unknown format '${fmt}': $out" ;;
        esac
        detail="inode $ino, data fork format $fmt, size $size, $next extents${leaf:+, leaf offset: $leaf}"
        if [[ $got == "$want" ]]; then
            echo "OK   /corpus/$path $want: $detail"
        else
            echo "FAIL /corpus/$path: $got, not $want ($detail)"
            rc=1
        fi
    done
    if ((churn > 0)); then
        corpus_churn_level "$mnt" "$dev" || rc=1
    fi
    return "$rc"
}

# The churn's inode B+tree (#58): the AG of /corpus/churn's files must have
# an inode B+tree with interior levels (agi_level 2 or more).
corpus_churn_level() {
    local mnt=$1 dev=$2 sb bits ino ag agi level count free
    if ! ino=$(stat -c %i "$mnt/corpus/churn/f00000"); then
        echo "FAIL /corpus/churn: no f00000"
        return 1
    fi
    sb=$(xfs_db -r -c "sb 0" -c "print agblklog inopblog" "$dev") || die "xfs_db sb failed on $dev"
    bits=$(awk '/^agblklog = / { b += $3 } /^inopblog = / { b += $3 } END { print b }' <<<"$sb")
    ag=$((ino >> bits))
    agi=$(xfs_db -r -c "agi $ag" -c "print level count freecount" "$dev") || die "xfs_db agi $ag failed on $dev"
    level=$(sed -nE 's/^level = ([0-9]+)$/\1/p' <<<"$agi")
    count=$(sed -nE 's/^count = ([0-9]+)$/\1/p' <<<"$agi")
    free=$(sed -nE 's/^freecount = ([0-9]+)$/\1/p' <<<"$agi")
    if [[ $level =~ ^[0-9]+$ ]] && ((level >= 2)); then
        echo "OK   /corpus/churn inode B+tree: AG $ag, level $level, $count inodes, $free free"
    else
        echo "FAIL /corpus/churn: the inode B+tree of AG $ag has level '$level', not 2 or more ($count inodes, $free free)"
        return 1
    fi
}

cmd_freeze() {
    local mnt=$1 secs=$2 unit
    unit=$(timer_unit "$mnt")
    sync
    systemctl stop "$unit.timer" "$unit.service" >/dev/null 2>&1
    systemctl reset-failed "$unit.timer" "$unit.service" >/dev/null 2>&1
    systemd-run --quiet --unit="$unit" --on-active="$secs" \
        /usr/sbin/fsfreeze --unfreeze "$mnt" ||
        die "could not arm the unfreeze timer for $mnt"
    if ! fsfreeze --freeze "$mnt"; then
        systemctl stop "$unit.timer" >/dev/null 2>&1
        die "fsfreeze --freeze $mnt failed"
    fi
}

cmd_unfreeze() {
    local mnt=$1 unit out
    unit=$(timer_unit "$mnt")
    # EINVAL means it wasn't frozen: fine, the goal is "not frozen".
    if ! out=$(fsfreeze --unfreeze "$mnt" 2>&1) && [[ $out != *'Invalid argument'* ]]; then
        echo "$out" >&2
        die "fsfreeze --unfreeze $mnt failed"
    fi
    systemctl stop "$unit.timer" >/dev/null 2>&1
    systemctl reset-failed "$unit.timer" "$unit.service" >/dev/null 2>&1
    return 0
}

cmd_capture() { "$BIN/capture-ground-truth" -o "$2" "$1"; }

# Ground truth of the file system mounted on MNT as it is on its device, for
# the Best-effort checks of / and /boot. Other file systems are mounted on
# directories of / (/boot, /proc, /run, /data, ...), and stat of such a
# directory describes the mounted root, not the directory TSK reads on the
# device. A non-recursive bind mount of MNT shows the file system without
# them. It is made read-only and noatime, and lives in /run (tmpfs), so the
# capture changes nothing on MNT.
cmd_capture_fs() {
    local mnt=$1 out=$2 view rc
    view=/run/tsk-validate/view${mnt//\//_}
    mkdir -p "$view" || die "cannot create $view"
    # Left over from an interrupted capture.
    mountpoint -q "$view" && { umount "$view" || die "cannot unmount the old $view"; }
    mount --bind "$mnt" "$view" || die "mount --bind $mnt $view failed"
    if ! mount -o remount,bind,ro,noatime "$view"; then
        umount "$view"
        die "could not make the bind mount $view read-only"
    fi
    "$BIN/capture-ground-truth" -o "$out" "$view"
    rc=$?
    umount "$view" || die "umount $view failed"
    return "$rc"
}

# An LVM volume's file system is on its device-mapper device, but TSK reads
# the physical volumes' disk: the caller flushes both (#9).
cmd_flush() {
    local dev
    for dev in "$@"; do
        blockdev --flushbufs "$dev" || die "blockdev --flushbufs $dev failed"
    done
    echo 3 >/proc/sys/vm/drop_caches || die "could not drop the page caches"
}

cmd_run() {
    local dev=$1 out=$2
    shift 2
    "$BIN/tsk-harness" "$@" -o "$out" "$dev"
}

# The pool volume number of an LVM volume, as the fstools' -B and the
# harness's --pool-volume take it: its position among the logical volumes of
# the volume group's metadata, hidden ones included, counting from 1. Read
# from the metadata LVM itself writes (vgcfgbackup), so it follows whatever
# order LVM chose.
cmd_pool_volume() {
    local vg=$1 lv=$2 f n
    f=$(mktemp) || die "mktemp failed"
    if ! vgcfgbackup -q -f "$f" "$vg" >/dev/null; then
        rm -f "$f"
        die "vgcfgbackup $vg failed"
    fi
    # Sections open with "name {" and close with "}"; logical volumes are the
    # sections directly inside logical_volumes, which is inside the VG's.
    n=$(awk -v want="$lv" '
        { sub(/#.*/, "") }
        /\{[ \t]*$/ {
            depth++
            name = $1
            if (depth == 2 && name == "logical_volumes") inlv = 1
            else if (inlv && depth == 3) { count++; if (name == want) { print count; exit } }
            next
        }
        /^[ \t]*\}[ \t]*$/ { if (depth == 2) inlv = 0; depth-- }' "$f")
    echo "== vgcfgbackup $vg"
    cat "$f"
    rm -f "$f"
    [[ $n =~ ^[0-9]+$ ]] || die "no logical volume $lv in the metadata of $vg"
    echo "pool volume: $vg/$lv is volume $n"
}

# The pool volume list check (#66; test/vm/README.md, "Gate 3: pool volume
# list"): Ground truth is the volume group's metadata as LVM itself writes
# it (vgcfgbackup); the Guest side is pstat on the physical volume, partition
# PART of DEV (run-pstat.sh), and the harness's volume list of the pool of
# the partitions MEMBERS (the pool volume flags check, #70). The metadata
# doesn't change during a run, so nothing is frozen; DEV's buffer cache is
# flushed first (#9).
# lv_type DEV: blkid's TYPE of the volume DEV, "-" if blkid finds none, "?"
# if it can't be read (no device node: an inactive volume, or a thin pool).
lv_type() {
    local type rc
    [ -b "$1" ] || { echo '?'; return 0; }
    type=$(blkid -p -s TYPE -o value "$1" 2>/dev/null)
    rc=$?
    case $rc in
    0) echo "${type:--}" ;;
    2) echo - ;; # nothing found
    *) echo '?' ;;
    esac
}

# write_lv_types VG FILE: blkid's TYPE of each visible logical volume of VG,
# "<name>\t<type>" per line (lv_type). Ground truth of the TskAuto walk
# record check (#78).
write_lv_types() {
    local vg=$1 file=$2 lv type names
    names=$(lvs --noheadings -o lv_name "$vg") || die "lvs $vg failed"
    : >"$file" || die "cannot write $file"
    for lv in $names; do
        type=$(lv_type "/dev/$vg/$lv")
        printf '%s\t%s\n' "$lv" "$type" >>"$file"
    done
}

cmd_pstat() {
    local vg=$1 dev=$2 part=$3 dir=$4 members=${5:-}
    mkdir -p "$dir" || die "cannot create $dir"
    vgcfgbackup -q -f "$dir/vgcfgbackup.txt" "$vg" >/dev/null || die "vgcfgbackup $vg failed"
    echo "== vgcfgbackup $vg"
    cat "$dir/vgcfgbackup.txt"
    write_lv_types "$vg" "$dir/lv-types.txt"
    echo "== lv-types.txt (blkid)"
    cat "$dir/lv-types.txt"
    blockdev --flushbufs "$dev" || die "blockdev --flushbufs $dev failed"
    echo "== run-pstat.sh $dev"
    PATH=$BIN:$PATH "$HERE/run-pstat.sh" "$dev" "$dir" "$part" ${members:+"$members"}
}

# Ground truth of the CLI tool checks (test/vm/README.md, "Gate 3: CLI tool
# checks"), in the frozen window: the guest's own file-system summary for
# fsstat (DIR/fs-summary.txt) and the stat records of the istat spot-check
# paths (DIR/stat.txt). The formats are check-tool's (test/vm/toolcheck/).
cmd_capture_tools() {
    local mnt=$1 dev=$2 dir=$3 type p f rec target
    shift 3
    type=$(blkid -p -s TYPE -o value "$dev") || die "blkid -p $dev failed"
    {
        echo "== blkid"
        blkid -p -o export "$dev"
        case $type in
        ext2 | ext3 | ext4)
            echo "== dumpe2fs"
            dumpe2fs -h "$dev" 2>/dev/null
            ;;
        xfs)
            echo "== xfs_info"
            xfs_info "$mnt"
            ;;
        esac
    } >"$dir/fs-summary.txt" || die "could not write the file-system summary of $dev"
    : >"$dir/stat.txt"
    for p in "$@"; do
        f=$mnt$p
        if rec=$(TZ=UTC stat --printf '%i\t%f\t%u\t%g\t%s\t%h\t%y\t%z\t%w' -- "$f" 2>&1); then
            target=-
            [[ -L $f ]] && target=$(readlink -- "$f")
            printf '%s\t%s\t%s\n' "$p" "$rec" "$target"
        else
            printf '%s\t!missing\t%s\n' "$p" "${rec//$'\n'/ }"
        fi
    done >>"$dir/stat.txt"
}

# Ground truth of the walk checks (#58; test/vm/README.md, "Gate 3: CLI
# tool checks"), in the frozen window after flush, so the device holds the
# current metadata: DIR/walk-record.txt, the tools' output that check-tool
# reads (its sections are described in test/vm/toolcheck/walkcheck.h), and
# DIR/ifind-blocks.txt, the blocks to ask ifind -d about (check-tool
# plan-blocks). PATHs are the spot-check paths whose data blocks ifind -d is
# asked about; symlinks are skipped (xfs_bmap would follow them). The raw
# ctime of each inode check-tool plan-inodes names is read at the inode's
# byte offset from xfs_db (bytes 0x30-0x37, check-tool read-bytes) or comes
# from debugfs stat.
# walk_paths MNT PATH...: "<inode> <path>" for each PATH under MNT that is a
# regular file or a directory (not a symlink).
walk_paths() {
    local mnt=$1 p f ino
    shift
    for p in "$@"; do
        f=$mnt$p
        [[ ! -L $f && (-f $f || -d $f) ]] || continue
        ino=$(stat -c %i -- "$f") || die "stat $f failed"
        printf '%s %s\n' "$ino" "$p"
    done
}

cmd_capture_walks() {
    local mnt=$1 dev=$2 dir=$3 type rec=$3/walk-record.txt plan=$3/walk-inodes.txt
    local p ino ag agcount paths
    shift 3
    paths=$(walk_paths "$mnt" "$@") || exit 1
    : >"$dir/ifind-blocks.txt"
    type=$(blkid -p -s TYPE -o value "$dev") || die "blkid -p $dev failed"
    case $type in
    xfs)
        agcount=$(xfs_db -r -c "sb 0" -c "print agcount" "$dev" | sed -nE 's/^agcount = ([0-9]+)$/\1/p')
        [[ $agcount =~ ^[0-9]+$ ]] || die "xfs_db: no AG count on $dev"
        {
            echo "== xfs_db sb"
            xfs_db -r -c "sb 0" -c "print blocksize agcount agblocks dblocks agblklog inopblog rbmino rsumino uquotino gquotino pquotino" "$dev"
            for ((ag = 0; ag < agcount; ag++)); do
                echo "== xfs_db agi $ag"
                xfs_db -r -c "agi $ag" -c "print count level freecount" -c "addr root" -c btdump "$dev"
                echo "== xfs_db bnobt $ag"
                xfs_db -r -c "agf $ag" -c "addr bnoroot" -c btdump "$dev"
            done
            while read -r ino p; do
                [[ -n $ino ]] || continue
                echo "== xfs_bmap $ino $p"
                xfs_bmap -v -- "$mnt$p" || die "xfs_bmap -v $mnt$p failed"
            done <<<"$paths"
        } >"$rec" || die "could not write $rec"
        ;;
    ext2 | ext3 | ext4)
        {
            echo "== dumpe2fs"
            dumpe2fs "$dev" 2>/dev/null || die "dumpe2fs $dev failed"
            while read -r ino p; do
                [[ -n $ino ]] || continue
                echo "== debugfs $ino $p"
                debugfs -c -R "stat <$ino>" "$dev" 2>/dev/null || die "debugfs stat $mnt$p failed"
            done <<<"$paths"
        } >"$rec" || die "could not write $rec"
        ;;
    *) die "capture-walks: $dev is $type, not XFS or ext2/3/4" ;;
    esac
    "$BIN/check-tool" plan-inodes "$rec" >"$plan" || die "check-tool plan-inodes failed"
    echo "== inode-ctime" >>"$rec"
    case $type in
    xfs)
        # Per inode, xfs_db's stack gives its byte offset on the device, and
        # check-tool reads di_ctime, 8 bytes at 0x30. (xfs_db's own hex dump,
        # type data after inode, sometimes prints a stale buffer.)
        awk '{ print "inode " $1; print "stack" }' "$plan" |
            xfs_db -r "$dev" 2>/dev/null |
            awk '/^\tbyte offset [0-9]+, / { off = $3; sub(/,$/, "", off) }
                 /^\tinode [0-9]+, / && off != "" { ino = $2; sub(/,$/, "", ino); print ino, off; off = "" }' \
                >"$plan.offsets"
        ((PIPESTATUS[1] == 0)) || die "xfs_db failed reading the inodes' offsets on $dev"
        "$BIN/check-tool" read-bytes "$dev" 48 8 "$plan.offsets" >>"$rec" ||
            die "check-tool read-bytes failed"
        ;;
    *)
        awk '{ print "stat <" $1 ">" }' "$plan" >"$plan.cmds"
        debugfs -c -f "$plan.cmds" "$dev" 2>/dev/null |
            awk '/^debugfs: stat </ { ino = $3; gsub(/[<>]/, "", ino) }
                 /^ *ctime: 0x/ && ino != "" { print ino, substr($2, 3, 8); ino = "" }' >>"$rec"
        ((PIPESTATUS[0] == 0)) || die "debugfs failed reading the inodes' ctimes on $dev"
        ;;
    esac
    "$BIN/check-tool" plan-blocks "$rec" >"$dir/ifind-blocks.txt" ||
        die "check-tool plan-blocks failed"
    echo "walk record: $(grep -c '' "$rec") lines, $(grep -c '' "$plan") inode ctimes, $(grep -c '' "$dir/ifind-blocks.txt") ifind blocks"
}

cmd_run_tools() {
    local dev=$1 dir=$2
    shift 2
    PATH=$BIN:$PATH "$HERE/run-tools.sh" "$dev" "$dir/tools" \
        "$dir/ground-truth.manifest" "$dir/stat.txt" "$dir/ifind-blocks.txt" "$@"
}

# The VM cross-check of an LVM Fixture image (#65): the real LVM tools read
# what test/vm/fixtures/lvm/lvm-fixtures.py wrote. Each physical volume of
# the record (pv lines: name, image, offset, size) goes on a read-only loop
# device at its offset; LVM sees only those devices (--devices), not the
# guest's devices file. Output, one tab-separated line each, for the host's
# comparison (lvm-fixtures.py vm-compare): "lvs NAME SIZE SEGTYPE" for every
# volume (hidden ones in brackets), "sha256 NAME HASH" for each visible
# openable volume, activated read-only, "warning TEXT" for anything LVM
# prints on standard error, "error TEXT" for a step that failed.
cmd_lvm_fixture() {
    local dir=$1 name=$2 rec=$1/$2.volumes vg loops=() unpacked=() pv image off size loop lv
    local devices err=$HERE/lvm-fixture.err rc=0 line
    [[ -f $rec ]] || die "no record $rec"
    vg=$(awk -F'\t' '$1 == "vg" { print $2 }' "$rec")
    [[ -n $vg ]] || die "no vg line in $rec"
    [[ ! -e /dev/$vg ]] || die "a volume group $vg is already active (/dev/$vg exists)"
    # shellcheck disable=SC2034 # the pv line's fields
    while IFS=$'\t' read -r _ pv image off size _; do
        if [[ ! -f $dir/$image ]]; then
            xz -dk "$dir/$image.xz" || { printf 'error\t%s\n' "xz -d $image.xz failed"; rc=1; break; }
            unpacked+=("$dir/$image")
        fi
        if ! loop=$(losetup -f --show -r --offset "$off" --sizelimit "$size" "$dir/$image"); then
            printf 'error\t%s\n' "losetup of $image failed"
            rc=1
            break
        fi
        loops+=("$loop")
    done < <(awk -F'\t' '$1 == "pv"' "$rec")
    devices=$(IFS=,; echo "${loops[*]}")
    # The loop below reads the record through a pipe, which LVM would report
    # as a leaked file descriptor on every call.
    export LVM_SUPPRESS_FD_WARNINGS=1
    # Read-only activation: the loop devices are read-only, and LVM changes
    # nothing (it would have to write to repair anything).
    local lvm=(--devices "$devices" --config "activation { read_only_volume_list = [ \"$vg\" ] }")
    if ((rc == 0)); then
        if lvs "${lvm[@]}" -a --noheadings --nosuffix --units b --separator $'\t' \
            -o lv_name,lv_size,segtype "$vg" 2>"$err" | sed 's/^ *//; s/^/lvs\t/'; then
            :
        else
            printf 'error\t%s\n' "lvs $vg failed"
            rc=1
        fi
        while IFS= read -r line; do printf 'warning\t%s\n' "lvs: $line"; done <"$err"
        while IFS=$'\t' read -r _ _ lv _ _ visible openable _; do
            [[ $visible == visible && $openable == openable ]] || continue
            if lvchange "${lvm[@]}" -ay "$vg/$lv" 2>"$err"; then
                printf 'sha256\t%s\t%s\n' "$lv" "$(sha256sum <"/dev/$vg/$lv" | cut -d' ' -f1)"
            else
                printf 'error\t%s\n' "lvchange -ay $vg/$lv failed: $(tail -n1 "$err")"
                rc=1
            fi
            while IFS= read -r line; do printf 'warning\t%s\n' "lvchange $lv: $line"; done <"$err"
        done < <(awk -F'\t' '$1 == "lv"' "$rec")
        vgchange "${lvm[@]}" -an "$vg" >/dev/null 2>"$err" || { printf 'error\t%s\n' "vgchange -an $vg failed: $(tail -n1 "$err")"; rc=1; }
    fi
    for loop in "${loops[@]}"; do
        losetup -d "$loop" || { printf 'error\t%s\n' "losetup -d $loop failed"; rc=1; }
    done
    rm -f "$err" "${unpacked[@]}"
    return "$rc"
}

# Test hook (TSK_VALIDATE_BREAK): the byte offset on DEV of the first byte of
# MNT/PATH, found while the file system is not frozen yet.
cmd_break_locate() {
    local mnt=$1 dev=$2 path=$3 file out bs phys
    file=$mnt$path
    [[ -f $file && -s $file ]] || die "break: $file is not a non-empty regular file"
    out=$(filefrag -v "$file") || die "break: filefrag failed on $file"
    bs=$(sed -nE 's/.*blocks? of ([0-9]+) bytes.*/\1/p' <<<"$out" | head -n1)
    phys=$(awk -F: '$1 ~ /^ *0$/ { split($3, a, "."); gsub(/ /, "", a[1]); print a[1]; exit }' <<<"$out")
    [[ $bs =~ ^[0-9]+$ && $phys =~ ^[0-9]+$ ]] || die "break: cannot parse filefrag output: $out"
    printf '%s %s\n' "$dev" $((phys * bs)) >"$BREAK_STATE"
}

write_byte() { # dev offset value
    printf "\\$(printf %03o "$3")" | dd of="$1" bs=1 seek="$2" count=1 conv=notrunc status=none &&
        blockdev --flushbufs "$1"
}

cmd_break() {
    local dev off orig
    read -r dev off <"$BREAK_STATE" || die "break: no location (break-locate first)"
    orig=$(dd if="$dev" bs=1 skip="$off" count=1 status=none | od -An -tu1 | tr -d ' ')
    [[ $orig =~ ^[0-9]+$ ]] || die "break: cannot read the byte at $off on $dev"
    write_byte "$dev" "$off" $((orig ^ 0x20)) || die "break: cannot write $dev"
    printf '%s %s %s\n' "$dev" "$off" "$orig" >"$BREAK_STATE"
    echo "break: flipped the byte at offset $off of $dev ($orig -> $((orig ^ 0x20)))"
}

cmd_restore() {
    local dev off orig
    [[ -f $BREAK_STATE ]] || return 0
    read -r dev off orig <"$BREAK_STATE"
    if [[ -n ${orig:-} ]]; then
        write_byte "$dev" "$off" "$orig" || die "restore: cannot write $dev"
        echo 3 >/proc/sys/vm/drop_caches
        echo "restore: put back the byte at offset $off of $dev"
    fi
    rm -f "$BREAK_STATE"
}

[[ $# -ge 1 ]] || die "no command"
cmd=$1
shift
case $cmd in
tools) cmd_tools ;;
check-mount) cmd_check_mount "$@" ;;
corpus) cmd_corpus "$@" ;;
corpus-formats) cmd_corpus_formats "$@" ;;
freeze) cmd_freeze "$@" ;;
unfreeze) cmd_unfreeze "$@" ;;
capture) cmd_capture "$@" ;;
capture-fs) cmd_capture_fs "$@" ;;
flush) cmd_flush "$@" ;;
run) cmd_run "$@" ;;
pool-volume) cmd_pool_volume "$@" ;;
pstat) cmd_pstat "$@" ;;
lvm-fixture) cmd_lvm_fixture "$@" ;;
capture-tools) cmd_capture_tools "$@" ;;
capture-walks) cmd_capture_walks "$@" ;;
run-tools) cmd_run_tools "$@" ;;
break-locate) cmd_break_locate "$@" ;;
break) cmd_break ;;
restore) cmd_restore ;;
*) die "unknown command: $cmd" ;;
esac
