#!/bin/bash
# Check that the RHEL VM (#78) is running and has the layout the TskAuto walk checks
# rely on (test/vm/README.md, "The RHEL VM"). Exit status 0 if every check passes.
#
# Usage: test/vm/rhel/verify-vm.sh
# Environment: TSK_RHEL_VM_DIR (default ~/vmware/tsk-rhel7).

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=rhel-common.sh
. "$here/rhel-common.sh"

vm_is_running || vm_die "the RHEL VM is not running (test/vm/vm.sh up, with this script's environment)"

# Everything runs in one SSH call; each check prints "ok ..." or "FAIL ...".
vm_ssh bash -s -- "$WHOLE_VG" "$WHOLE_LV" "$WHOLE_MOUNT" <<'EOF' | tee /dev/stderr | { ! grep -q '^FAIL'; }
whole_vg=$1 whole_lv=$2 whole_mnt=$3
check() { # check <what> <command...>
    local what=$1
    shift
    if "$@" >/dev/null 2>&1; then echo "ok   $what"; else echo "FAIL $what"; fi
}
check "RHEL 7.6" grep -q 'release 7.6' /etc/redhat-release
check "lvm2 2.02" sh -c 'lvm version | grep -q "LVM version: *2\.02\."'
check "sda has an MBR (dos) partition table" sh -c '[ "$(blkid -p -s PTTYPE -o value /dev/sda)" = dos ]'
check "/boot is XFS on sda1" sh -c '[ "$(findmnt -n -o SOURCE /boot)" = /dev/sda1 ] && [ "$(findmnt -n -o FSTYPE /boot)" = xfs ]'
check "sda2 is a physical volume" sh -c '[ "$(blkid -p -s TYPE -o value /dev/sda2)" = LVM2_member ]'
vg=$(pvs --noheadings -o vg_name /dev/sda2 2>/dev/null | tr -d ' ')
echo "info the installer's volume group: ${vg:-none}"
# Device-mapper names double a hyphen in a name (rhel_tsk--rhel7-root), so devices are
# compared by their resolved /dev/dm-N node.
same_dev() { [ -n "$1" ] && [ "$(readlink -f "$1")" = "$(readlink -f "$2")" ]; }
check "/ is XFS on $vg/root" sh -c "$(declare -f same_dev); same_dev \"\$(findmnt -n -o SOURCE /)\" /dev/$vg/root && [ \"\$(findmnt -n -o FSTYPE /)\" = xfs ]"
check "$vg/swap is swap, in use" sh -c "[ \"\$(blkid -p -s TYPE -o value /dev/$vg/swap)\" = swap ] && swapon --show=NAME --noheadings | grep -q ."
check "sdb is a physical volume on the whole disk" sh -c '[ "$(blkid -p -s TYPE -o value /dev/sdb)" = LVM2_member ] && [ -z "$(lsblk -n -o NAME /dev/sdb | sed 1d | grep sdb)" ]'
check "sdb is the only physical volume of $whole_vg" sh -c "[ \"\$(pvs --noheadings -o pv_name -S vg_name=$whole_vg | tr -d ' ')\" = /dev/sdb ]"
check "$whole_mnt is XFS on $whole_vg/$whole_lv" sh -c "$(declare -f same_dev); same_dev \"\$(findmnt -n -o SOURCE $whole_mnt)\" /dev/$whole_vg/$whole_lv && [ \"\$(findmnt -n -o FSTYPE $whole_mnt)\" = xfs ]"
check "open-vm-tools runs" systemctl is-active -q vmtoolsd
lvs -a -o lv_name,vg_name,lv_size,segtype,devices 2>/dev/null | sed 's/^/info /'
EOF
vm_log "RHEL VM verified"
