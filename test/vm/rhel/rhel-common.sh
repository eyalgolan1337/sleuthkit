# Settings for the RHEL VM (#78): a stock RHEL 7.6 install with LVM, next to the
# Validation VM. Source it instead of vm-common.sh; do not run it.
#
# It exports TSK_VM_NAME and TSK_VM_DIR, so vm-common.sh and the commands run from here
# (test/vm/vm.sh) work on this VM. Override the location with TSK_RHEL_VM_DIR and the ISO
# with TSK_RHEL_VM_ISO; TSK_VM_DIR and TSK_VM_ISO stay the Validation VM's.

export TSK_VM_NAME=tsk-rhel7
export TSK_VM_DIR=${TSK_RHEL_VM_DIR:-$HOME/vmware/tsk-rhel7}
export TSK_VM_ISO=${TSK_RHEL_VM_ISO:-$TSK_VM_DIR/iso/rhel-client-7.6-x86_64-dvd.iso}
# shellcheck source=../vm-common.sh
. "$(dirname "${BASH_SOURCE[0]}")/../vm-common.sh"

# Red Hat Enterprise Linux 7.6 Client DVD (lvm2 2.02.180, xfsprogs 4.5.0, kernel 3.10).
# Red Hat publishes its checksums only behind a customer login; this is the SHA-256 of
# the copy the RHEL VM was first built from (2026-12-06).
TSK_VM_ISO_NAME=rhel-client-7.6-x86_64-dvd.iso
TSK_VM_ISO_SHA256=81e44bbc7ade7a02118efdcf100141770975ebe814407e637881cbd7ea80f52f

# The guest's disks. sda: the stock install (autopart --type=lvm: sda1 /boot, sda2 the
# physical volume of the installer's volume group, named by Anaconda, with root and
# swap). sdb (TSK_VM_VMDK_LVM): one physical volume on the whole disk, volume group
# WHOLE_VG, logical volume WHOLE_LV holding the Test corpus at WHOLE_MOUNT.
WHOLE_VG=tskwhole
WHOLE_LV=data
WHOLE_MOUNT=/data
