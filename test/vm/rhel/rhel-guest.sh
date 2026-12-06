#!/bin/bash
# Guest side of the RHEL VM's checks (#78; test/vm/README.md, "The RHEL VM"). Copied to
# /root/tsk-validate/ in the RHEL VM with the static guest build's bin/ by
# test/vm/rhel/collect-rhel.sh, which runs one command per SSH call. Written for the
# guest's bash 4.2 and RHEL 7's tools.
#
#   rhel-guest.sh release                 the release and the lvm2 version
#   rhel-guest.sh check-mount MNT VG LV   MNT is mounted from VG/LV
#   rhel-guest.sh corpus MNT SIZE OUT     the Test corpus afresh in MNT/corpus (no churn);
#                                         its record on standard output
#   rhel-guest.sh capture MNT OUT         Ground truth of the file system on MNT into the
#                                         Manifest OUT (after sync)
#   rhel-guest.sh vg-of DEV               the volume group of the physical volume DEV
#   rhel-guest.sh lvm VG DIR PREFIX       VG's metadata as LVM writes it
#                                         (DIR/PREFIX-vgcfgbackup.txt) and blkid's type of
#                                         each visible volume (DIR/PREFIX-lv-types.txt)
#   rhel-guest.sh pool-volume FILE LV     the -B number of LV: its position among the
#                                         logical volumes of the metadata FILE, from 1
#
# Exit status 0 on success; capture passes through capture-ground-truth's (1: incomplete).
set -uo pipefail
PATH=/usr/sbin:/usr/bin:/sbin:/bin

HERE=$(cd "$(dirname "$0")" && pwd)
BIN=$HERE/bin

die() {
    echo "rhel-guest.sh: $*" >&2
    exit 1
}

cmd_release() {
    cat /etc/redhat-release || die "no /etc/redhat-release"
    lvm version | head -n1
}

cmd_check_mount() {
    local mnt=$1 vg=$2 lv=$3 src
    src=$(findmnt -n -o SOURCE "$mnt") || die "nothing is mounted on $mnt"
    # Device-mapper doubles a hyphen in a name, so compare the resolved nodes.
    [ "$(readlink -f "$src")" = "$(readlink -f "/dev/$vg/$lv")" ] ||
        die "$mnt is mounted from $src, not $vg/$lv"
    echo "$mnt: $src ($vg/$lv)"
}

cmd_corpus() {
    local mnt=$1 size=$2 out=$3 c=$1/corpus
    mkdir -p "$out" || die "cannot create $out"
    rm -rf "$c" || die "could not remove the old corpus $c"
    "$BIN/tsk-corpus" --large-size "$size" --churn 0 \
        --deleted-inodes "$out/corpus-deleted.txt" "$c"
}

# The RHEL VM is shut down after the capture and its disks are read with the VM
# off, so nothing is frozen: sync, then capture. /data is mounted noatime and
# nothing else writes to it. The caches are dropped in between, so the capture
# reads the inodes back from the disk: RHEL 7's kernel keeps a time XFS can't
# store (after 2038 without bigtime) in memory but writes it wrapped to 32 bits.
cmd_capture() {
    local mnt=$1 out=$2
    sync || die "sync failed"
    echo 3 >/proc/sys/vm/drop_caches || die "could not drop the caches"
    "$BIN/capture-ground-truth" -o "$out" "$mnt"
}

cmd_vg_of() {
    local vg
    vg=$(pvs --noheadings -o vg_name "$1" 2>/dev/null | tr -d ' ')
    [ -n "$vg" ] || die "$1 is not a physical volume of a volume group"
    echo "$vg"
}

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

cmd_lvm() {
    local vg=$1 dir=$2 prefix=$3 names lv type
    mkdir -p "$dir" || die "cannot create $dir"
    vgcfgbackup -q -f "$dir/$prefix-vgcfgbackup.txt" "$vg" >/dev/null ||
        die "vgcfgbackup $vg failed"
    names=$(lvs --noheadings -o lv_name "$vg") || die "lvs $vg failed"
    : >"$dir/$prefix-lv-types.txt" || die "cannot write $dir/$prefix-lv-types.txt"
    for lv in $names; do
        type=$(lv_type "/dev/$vg/$lv")
        printf '%s\t%s\n' "$lv" "$type" >>"$dir/$prefix-lv-types.txt"
    done
    echo "== vgcfgbackup $vg"
    cat "$dir/$prefix-vgcfgbackup.txt"
    echo "== lv-types (blkid)"
    cat "$dir/$prefix-lv-types.txt"
}

# As tsk-validate.sh pool-volume: sections open with "name {" and close with
# "}"; logical volumes are the sections directly inside logical_volumes.
cmd_pool_volume() {
    local f=$1 lv=$2 n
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
    case $n in
    '' | *[!0-9]*) die "no logical volume $lv in $f" ;;
    esac
    echo "pool volume: $lv is volume $n"
}

[ $# -ge 1 ] || die "no command"
command=$1
shift
case $command in
release) [ $# -eq 0 ] || die "usage: release"; cmd_release ;;
check-mount) [ $# -eq 3 ] || die "usage: check-mount MNT VG LV"; cmd_check_mount "$@" ;;
corpus) [ $# -eq 3 ] || die "usage: corpus MNT SIZE OUT"; cmd_corpus "$@" ;;
capture) [ $# -eq 2 ] || die "usage: capture MNT OUT"; cmd_capture "$@" ;;
vg-of) [ $# -eq 1 ] || die "usage: vg-of DEV"; cmd_vg_of "$@" ;;
lvm) [ $# -eq 3 ] || die "usage: lvm VG DIR PREFIX"; cmd_lvm "$@" ;;
pool-volume) [ $# -eq 2 ] || die "usage: pool-volume FILE LV"; cmd_pool_volume "$@" ;;
*) die "unknown command: $command" ;;
esac
