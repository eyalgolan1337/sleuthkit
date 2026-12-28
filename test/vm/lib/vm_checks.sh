# shellcheck shell=bash
# What the Validation VM's checks cover, shared by the host-side collection
# (test/vm/collect-vm.sh) and gates 3 and 4 (test/vm/gates/gate3.sh,
# gate4.sh).

# Strict checks: "partition mount-point", one per file system. The partition
# name is the /dev name in the guest, and the name used in the Known failure
# list. / and /boot get Best-effort checks instead (gate 4). The LVM volumes
# on the second disk (#65) are named after their device-mapper device,
# /dev/mapper/<name> (see LVM_MEMBERS).
STRICT_PARTITIONS=(
    "sda4 /data"
    "sda5 /data-compat"
    "sda6 /control"
    "tskvg-xfs /lvm/xfs"
    "tskvg-control /lvm/control"
    "tskvg-segmented /lvm/segmented"
    "tskvg-spanning /lvm/spanning"
    "tskvg-striped /lvm/striped"
)

# Best-effort checks (gate 4): "partition mount-point", for the file systems
# in use that can't be frozen. Each has a committed Volatile path list,
# $VOLATILE_PATHS_DIR/<partition>.txt, relative to the repository root.
BEST_EFFORT_PARTITIONS=(
    "sda2 /boot"
    "sda3 /"
    "tskvg-segmented /lvm/segmented"
)
VOLATILE_PATHS_DIR=test/vm/volatile-paths

# The Control file system.
CONTROL_PARTITION=sda6

# The LVM volumes (#65): the logical volumes of the volume group tskvg on the
# second disk, /dev/sdb (test/vm/kickstart/ks.cfg.in), whose .vmdk is
# TSK_VM_VMDK_LVM. TSK reads them as the fstools do (-o, -B): the volume group
# is a pool, opened at its members, the partitions of sdb listed here (comma-
# separated), and the volume is its pool volume -B (pool volume index + 1),
# which the guest reads from LVM's own metadata in each run (tsk-validate.sh
# pool-volume). The fstools take one member, so only the volumes on one
# physical volume get CLI tool checks. The thin volume isn't checked (#64).
LVM_DISK=sdb
LVM_VG=tskvg
declare -gA LVM_MEMBERS=(
    [tskvg-xfs]=1
    [tskvg-control]=1
    [tskvg-segmented]=1
    [tskvg-spanning]=1,2
    [tskvg-striped]=1,2
)

# The pool volume list check (#66): pstat on this physical volume, a
# partition of sdb, against the volume group's metadata as the guest's LVM
# tools write it.
LVM_PSTAT_MEMBER=1

# The pool volume flags check (#70): the harness's volume list (each
# volume's hidden and not-openable flags) of the pool of all the volume
# group's physical volumes, these partitions of sdb, against what the same
# metadata says each volume must be.
LVM_POOL_MEMBERS=1,2

# The RHEL VM (#78; test/vm/rhel/): a stock RHEL 7.6 LVM install on sda and a
# physical volume on the whole of sdb, read on the host with the VM off
# (test/vm/rhel/collect-rhel.sh). Its TskAuto walk check of the logical
# volume on sdb compares with Ground truth as the Strict checks do, check
# name auto-host, partition RHEL_PARTITION (the volume's device-mapper name)
# in the Known failure list. Its walk record checks cover both disks.
RHEL_PARTITION=tskwhole-data
RHEL_MOUNT=/data
RHEL_DISKS=(sda sdb)

# vm_is_lvm <partition>: true for an LVM volume.
vm_is_lvm() { [[ -n ${LVM_MEMBERS[$1]:-} ]]; }

# vm_fs_device <partition>: the guest's block device of the file system:
# /dev/sdaN, or the volume's /dev/mapper/<name>.
vm_fs_device() {
    if vm_is_lvm "$1"; then echo "/dev/mapper/$1"; else echo "/dev/$1"; fi
}

# vm_lv_name <partition>: the logical volume's name in the volume group.
vm_lv_name() { echo "${1#"$LVM_VG"-}"; }

# The TskAuto walk checks (#68): on each LVM volume, in the Strict check's
# frozen window, the harness walks the whole LVM disk with TskAuto
# (tsk-harness --auto) and writes the file system it finds in the volume's
# pool volume; compared with the same Ground truth. Check names auto-guest
# and auto-host (also in the Known failure list).
vm_auto_checks() { vm_is_lvm "$1"; }

# The reopen checks (#88): on each LVM volume, in the same frozen window, the
# harness walks the whole LVM disk with TskAuto, takes the location of the
# file system in the volume's pool volume (TskFsLocation) and writes it as
# opened again after the walk (TskFsHandle; tsk-harness --auto --reopen);
# compared with the same Ground truth. Check names reopen-guest and
# reopen-host (also in the Known failure list).
vm_reopen_checks() { vm_is_lvm "$1"; }

# vm_tool_checks <partition>: true if the partition gets the CLI tool checks:
# every Strict check partition, but an LVM volume only on one member.
vm_tool_checks() {
    ! vm_is_lvm "$1" || [[ ${LVM_MEMBERS[$1]} != *,* ]]
}

# The Test corpus (test/vm/corpus/, #19) is generated in <mount>/corpus on
# every Strict check partition. corpus_large_size <partition> prints the size
# of its /files/large.bin: about 1 GiB on /data, proportionally smaller on the
# smaller partitions, so each file system stays at most about a third full.
corpus_large_size() {
    case $1 in
    sda4) echo 1G ;;
    sda5) echo 512M ;;
    sda6) echo 256M ;;
    tskvg-xfs) echo 256M ;;        # 768 MiB
    tskvg-control) echo 128M ;;    # 512 MiB
    tskvg-segmented) echo 192M ;;  # 448 MiB, five segments
    tskvg-spanning) echo 160M ;;   # 384 MiB, both physical volumes
    tskvg-striped) echo 128M ;;    # 320 MiB, two stripes
    *) return 1 ;;
    esac
}

# corpus_churn_files <partition>: the number of empty files the corpus makes
# in /corpus/churn and deletes every other one of (#58), leaving free inodes
# that were once in use in partly used chunks. On XFS, enough for interior
# levels in the inode B+tree of the directory's AG (a 4 KiB v5 leaf holds 252
# chunk records); none on the Control file system.
corpus_churn_files() {
    case $1 in
    sda4 | sda5) echo 17000 ;;
    sda6) echo 0 ;;
    tskvg-*) echo 0 ;; # the churn's formats are covered on sda4 and sda5
    *) return 1 ;;
    esac
}

# The committed Known failure list, relative to the repository root.
KNOWN_FAILURES=test/vm/known-failures.txt

# The static guest build's binaries (test/vm/guest-build.sh), in build/guest-static/bin.
GUEST_TOOLS=(fls icat fsstat istat ils ifind blkls mmls pstat tsk-harness
    capture-ground-truth tsk-corpus check-tool)

# The CLI tool checks of each Strict check (gate 3): one check per tool and
# side, named <tool>-guest and <tool>-host (also in the Known failure list).
TOOL_CHECKS=(fls icat fsstat istat ils ifind blkls)

# The tool checks of the inode walk and the block walk (#58), whose Ground
# truth is the walk record (tsk-validate.sh capture-walks).
WALK_TOOL_CHECKS=(ils ifind blkls)

# vm_comparisons: every comparison gates 3 and 4 run, as CHECK:PARTITION
# separated by commas (compare-manifests --lint-known-failures --comparisons).
# The check names are the ones the gates pass with --check.
vm_comparisons() {
    local entry part side tool pairs=()
    for entry in "${STRICT_PARTITIONS[@]}"; do
        read -r part _ <<<"$entry"
        for side in guest host; do
            pairs+=("strict-$side:$part")
            vm_auto_checks "$part" && pairs+=("auto-$side:$part")
            vm_reopen_checks "$part" && pairs+=("reopen-$side:$part")
            vm_tool_checks "$part" || continue
            for tool in "${TOOL_CHECKS[@]}"; do
                pairs+=("$tool-$side:$part")
            done
        done
    done
    for entry in "${BEST_EFFORT_PARTITIONS[@]}"; do
        read -r part _ <<<"$entry"
        for side in guest host; do
            pairs+=("best-effort-$side:$part")
        done
    done
    pairs+=("auto-host:$RHEL_PARTITION")
    local IFS=,
    printf '%s\n' "${pairs[*]}"
}

# spot_check_paths <partition>: the istat spot-check paths of a partition,
# one per line, from the committed list test/vm/istat-spot-checks.txt.
spot_check_paths() {
    awk -v p="$1" '$1 !~ /^#/ && $1 == p { print $2 }' \
        "$(dirname "${BASH_SOURCE[0]}")/../istat-spot-checks.txt"
}
