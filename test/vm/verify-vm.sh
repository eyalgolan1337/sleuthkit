#!/bin/bash
# Check that the Validation VM matches its specification.
#
# Usage: test/vm/verify-vm.sh
#
# Host side: no snapshots, two thin single-file .vmdk files (sda and sdb), VM files and
# credentials outside the
# repository. Guest side (the VM is started if needed and left in the state it was found
# in): partition layout, file-system features, services; see guest/verify-layout.sh.
# Exits 1 if any check fails.

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=vm-common.sh
. "$here/vm-common.sh"

[ -f "$TSK_VM_VMX" ] || vm_die "no Validation VM at $TSK_VM_VMX"

fails=0
pass() { printf 'PASS  %s\n' "$*"; }
fail() {
    printf 'FAIL  %s\n' "$*"
    fails=$((fails + 1))
}

echo "== host checks ($TSK_VM_DIR)"

snapshots=$(vm_vmrun listSnapshots "$TSK_VM_VMX" | sed -n 's/^Total snapshots: //p') || true
if [ "$snapshots" = 0 ]; then pass "no snapshots"; else fail "no snapshots (vmrun reports '$snapshots')"; fi

if grep -q '^snapshot.disabled = "TRUE"' "$TSK_VM_VMX"; then
    pass "snapshots disabled in the .vmx"
else
    fail "snapshots disabled in the .vmx"
fi

shopt -s nullglob
vmdks=("$TSK_VM_DIR"/*.vmdk)
snapfiles=("$TSK_VM_DIR"/*.vmsn)
shopt -u nullglob
found_vmdks=$(printf '%s\n' "${vmdks[@]}" | LC_ALL=C sort | tr '\n' ' ')
want_vmdks=$(printf '%s\n' "$TSK_VM_VMDK" "$TSK_VM_VMDK_LVM" | LC_ALL=C sort | tr '\n' ' ')
if [ "$found_vmdks" = "$want_vmdks" ]; then
    pass "exactly two .vmdk files ($TSK_VM_NAME.vmdk, $TSK_VM_NAME-lvm.vmdk)"
else
    fail "exactly two .vmdk files, $TSK_VM_NAME.vmdk and $TSK_VM_NAME-lvm.vmdk (found: ${vmdks[*]})"
fi
if [ "${#snapfiles[@]}" = 0 ]; then pass "no snapshot (.vmsn) files"; else fail "no snapshot (.vmsn) files"; fi
for vmdk in "$TSK_VM_VMDK" "$TSK_VM_VMDK_LVM"; do
    if [ "$(vm_vmdk_create_type "$vmdk")" = monolithicSparse ]; then
        pass "${vmdk##*/} is a single-file growable (monolithicSparse) disk"
    else
        fail "${vmdk##*/} is a single-file growable (monolithicSparse) disk"
    fi
done
disks=$(grep -E '^scsi[0-9]+:[0-9]+\.fileName = ' "$TSK_VM_VMX" | sort | tr '\n' ' ')
if [ "$disks" = "scsi0:0.fileName = \"$TSK_VM_NAME.vmdk\" scsi0:1.fileName = \"$TSK_VM_NAME-lvm.vmdk\" " ]; then
    pass "the VM's disks are $TSK_VM_NAME.vmdk (scsi0:0, sda) and $TSK_VM_NAME-lvm.vmdk (scsi0:1, sdb)"
else
    fail "the VM's disks are $TSK_VM_NAME.vmdk (scsi0:0, sda) and $TSK_VM_NAME-lvm.vmdk (scsi0:1, sdb) (found: $disks)"
fi
if grep -Eq '^(ide|sata)[0-9]+:[0-9]+\.present = "TRUE"' "$TSK_VM_VMX"; then
    fail "no installer ISO attached"
else
    pass "no installer ISO attached"
fi
for key in 'numvcpus = "1"' 'memsize = "1536"' 'firmware = "bios"'; do
    if grep -qx "$key" "$TSK_VM_VMX"; then pass ".vmx has $key"; else fail ".vmx has $key"; fi
done

repo=$(cd "$here/../.." && pwd) # test/vm/../.. (no git needed)
case $TSK_VM_DIR/ in
"$repo"/*) fail "VM directory is outside the repository" ;;
*) pass "VM directory is outside the repository" ;;
esac

echo
echo "== guest checks"
if ! vm_up_for_script; then
    fail "the VM starts and answers SSH"
elif ! "$here/vm.sh" ssh 'bash -s' <"$here/guest/verify-layout.sh"; then
    fails=$((fails + 1))
fi

echo
if [ "$fails" -gt 0 ]; then
    echo "verify-vm: FAILED"
    exit 1
fi
echo "verify-vm: all checks passed"
