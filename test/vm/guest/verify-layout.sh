#!/bin/bash
# Runs inside the Validation VM (sent over SSH by verify-vm.sh). Checks the disk layout,
# the file-system features and the guest services. Prints one PASS/FAIL line per check
# and exits 1 if any check fails.

set -uo pipefail

fails=0
pass() { printf 'PASS  %s\n' "$*"; }
fail() {
    printf 'FAIL  %s\n' "$*"
    fails=$((fails + 1))
}
check() { # description, then a command that must succeed
    local what=$1
    shift
    if "$@" >/dev/null 2>&1; then pass "$what"; else fail "$what"; fi
}

disk=/dev/sda
MiB=$((1024 * 1024))

echo "== lsblk"
lsblk -o NAME,SIZE,TYPE,FSTYPE,PARTLABEL,PARTTYPENAME,MOUNTPOINTS "$disk"
echo

check "partition table of $disk is GPT" test "$(lsblk -dno PTTYPE "$disk")" = gpt
check "no LVM on $disk" test -z "$(lsblk -nro TYPE "$disk" | grep -x lvm)"
check "exactly 6 partitions" test "$(lsblk -nro TYPE "$disk" | grep -cx part)" = 6

# Partition N: expected size in MiB, file system type, mount point.
part_size_mib() { echo $(($(lsblk -bdno SIZE "$1") / MiB)); }
expect_part() { # dev size_mib fstype mountpoint
    local dev=$1 size=$2 fstype=$3 mnt=$4
    check "$dev is $size MiB" test "$(part_size_mib "$dev")" = "$size"
    if [ "$fstype" = biosboot ]; then
        check "$dev is a BIOS boot partition" test \
            "$(lsblk -dno PARTTYPE "$dev")" = 21686148-6449-6e6f-744e-656564454649
        return
    fi
    check "$dev holds $fstype" test "$(blkid -p -s TYPE -o value "$dev")" = "$fstype"
    check "$dev is mounted on $mnt" test "$(findmnt -no SOURCE --mountpoint "$mnt")" = "$dev"
}
expect_part /dev/sda1 1 biosboot -
expect_part /dev/sda2 1024 xfs /boot
expect_part /dev/sda3 10240 xfs /
expect_part /dev/sda4 4096 xfs /data
expect_part /dev/sda5 2048 xfs /data-compat
expect_part /dev/sda6 1024 ext4 /control

free_mib=$(parted -ms "$disk" unit MiB print free | awk -F: '$5 == "free;" { sub("MiB", "", $4); s += $4 } END { printf "%d", s }')
check "about 2 GiB unallocated (${free_mib} MiB)" test "$free_mib" -ge 1900 -a "$free_mib" -le 2100

for mnt in /data /data-compat /control; do
    check "$mnt is mounted noatime" grep -qw noatime <<<"$(findmnt -no OPTIONS --mountpoint "$mnt")"
done

# xfs_info prints "key=value" pairs; the first bsize= is the data block size.
xfs_val() { xfs_info "$1" | grep -o "$2=[0-9]*" | head -n1 | cut -d= -f2; }
expect_xfs() { # mountpoint key value
    local got
    got=$(xfs_val "$1" "$2")
    check "$1: $2=$3 (got $got)" test "$got" = "$3"
}

echo
for mnt in /boot / /data /data-compat; do
    echo "== xfs_info $mnt"
    xfs_info "$mnt"
done
echo

expect_xfs /data crc 1
expect_xfs /data reflink 1
expect_xfs /data bigtime 1
expect_xfs /data sparse 1
expect_xfs /data bsize 4096
expect_xfs /data isize 512

expect_xfs /data-compat crc 1
expect_xfs /data-compat reflink 0
expect_xfs /data-compat bigtime 0
expect_xfs /data-compat inobtcount 0
expect_xfs /data-compat bsize 2048
expect_xfs /data-compat isize 1024

echo "== tune2fs -l /dev/sda6"
tune2fs -l /dev/sda6 | grep -E '^(Filesystem (volume name|magic number|features)|Block size|Inode size)'
echo
check "/control has ext4 features (extent, has_journal)" \
    bash -c 'tune2fs -l /dev/sda6 | grep "^Filesystem features" | grep -qw extent && tune2fs -l /dev/sda6 | grep "^Filesystem features" | grep -qw has_journal'

# The second disk, sdb: the volume group tskvg (#65; see kickstart/ks.cfg.in).
lvm_disk=/dev/sdb
echo
echo "== lsblk $lvm_disk"
lsblk -o NAME,SIZE,TYPE,FSTYPE,PARTLABEL,MOUNTPOINTS "$lvm_disk"
echo "== pvs, lvs"
pvs -o pv_name,vg_name,pv_size,pe_start,pv_pe_count tskvg
lvs -a -o lv_name,lv_size,segtype,stripes,stripe_size,lv_attr,seg_pe_ranges --units m tskvg
echo

check "$lvm_disk is 4096 MiB" test "$(part_size_mib "$lvm_disk")" = 4096
check "partition table of $lvm_disk is GPT" test "$(lsblk -dno PTTYPE "$lvm_disk")" = gpt
check "exactly 2 partitions on $lvm_disk" test "$(lsblk -nro TYPE "$lvm_disk" | grep -cx part)" = 2
check "/dev/sdb1 is 2304 MiB" test "$(part_size_mib /dev/sdb1)" = 2304
check "/dev/sdb2 is 1536 MiB" test "$(part_size_mib /dev/sdb2)" = 1536

# lvm_field: one field of a report, no header, no padding, sizes in bytes.
lvm_field() { "$@" --noheadings --nosuffix --units b 2>/dev/null | sed 's/^ *//; s/ *$//'; }
check "the volume group tskvg has 4 MiB extents" \
    test "$(lvm_field vgs -o vg_extent_size tskvg)" = 4194304
check "the physical volumes of tskvg are /dev/sdb1 and /dev/sdb2" \
    test "$(lvm_field pvs -o pv_name --select vg_name=tskvg | tr '\n' ' ')" = "/dev/sdb1 /dev/sdb2 "
check "/dev/sdb1 and /dev/sdb2 are in the LVM devices file" \
    bash -c 'lvmdevices | grep -qw DEVNAME=/dev/sdb1 && lvmdevices | grep -qw DEVNAME=/dev/sdb2'

# The extents each volume uses, in segment order (seg_pe_ranges).
expect_lv() { # name size_mib segtype pe_ranges
    local got
    got=$(lvm_field lvs -o lv_size tskvg/"$1")
    check "tskvg/$1 is $2 MiB" test "$got" = $(($2 * MiB))
    got=$(lvm_field lvs -o segtype tskvg/"$1" | sort -u | tr '\n' ' ')
    check "tskvg/$1 is $3 (got $got)" test "$got" = "$3 "
    if [ -n "${4:-}" ]; then
        got=$(lvm_field lvs -o seg_pe_ranges tskvg/"$1" | tr '\n' ' ' | sed 's/ *$//')
        check "tskvg/$1 has the extents $4 (got $got)" test "$got" = "$4"
    fi
}
expect_lv xfs 768 linear /dev/sdb1:0-191
expect_lv control 512 linear /dev/sdb1:192-319
expect_lv segmented 448 linear \
    "/dev/sdb1:400-479 /dev/sdb1:340-347 /dev/sdb1:490-497 /dev/sdb1:330-337 /dev/sdb1:500-507"
expect_lv spanning 384 linear "/dev/sdb1:520-567 /dev/sdb2:0-47"
expect_lv striped 320 striped "/dev/sdb1:360-399 /dev/sdb2:48-87"
expect_lv thinpool 256 thin-pool
expect_lv thin 512 thin
check "tskvg/striped has 2 stripes of 64 KiB" \
    test "$(lvm_field lvs -o stripes,stripe_size tskvg/striped | tr -s ' ')" = "2 65536"
check "tskvg has the thin pool's hidden volumes" test \
    "$(lvm_field lvs -a -o lv_name tskvg | tr -d '[]' | grep -cx 'thinpool_tdata\|thinpool_tmeta\|lvol0_pmspare')" = 3

expect_lvm_mount() { # lv fstype mountpoint
    local dev=/dev/mapper/tskvg-$1
    check "tskvg/$1 holds $2" test "$(blkid -p -s TYPE -o value "$dev")" = "$2"
    check "tskvg/$1 is mounted on $3" test "$(findmnt -no SOURCE --mountpoint "$3")" = "$dev"
    check "$3 is mounted noatime" grep -qw noatime <<<"$(findmnt -no OPTIONS --mountpoint "$3")"
}
expect_lvm_mount xfs xfs /lvm/xfs
expect_lvm_mount control ext4 /lvm/control
expect_lvm_mount segmented xfs /lvm/segmented
expect_lvm_mount spanning ext4 /lvm/spanning
expect_lvm_mount striped xfs /lvm/striped
expect_lvm_mount thin xfs /lvm/thin
check "/lvm/segmented was grown: an XFS of 448 MiB (xfs_growfs)" \
    test "$(($(xfs_val /lvm/segmented blocks) * $(xfs_val /lvm/segmented bsize) / MiB))" = 448
check "/lvm/thin holds files" test -s /lvm/thin/files/random-3.bin

echo
check "vmtoolsd is active" systemctl is-active --quiet vmtoolsd
check "sshd is active" systemctl is-active --quiet sshd
check "root password login over SSH is not permitted" \
    bash -c 'sshd -T | grep -qx "permitrootlogin without-password"'

echo
if [ "$fails" -gt 0 ]; then
    echo "guest checks: $fails failed"
    exit 1
fi
echo "guest checks: all passed"
