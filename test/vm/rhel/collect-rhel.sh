#!/usr/bin/env bash
# Host side of the RHEL VM's checks for gate 3 (#78; test/vm/README.md, "The RHEL VM").
# Runs on the host, never in the devcontainer, after test/vm/collect-vm.sh: it needs
# vmrun and the RHEL VM's SSH key, and builds nothing (the static guest build must be in
# build/guest-static/bin, the normal build's harness in build/vm-tools/).
#
#   test/vm/rhel/collect-rhel.sh RUN_DIR
#
# It starts the RHEL VM, copies tsk-corpus, capture-ground-truth and rhel-guest.sh to
# it, generates the Test corpus afresh on /data (the logical volume on the whole-disk
# physical volume), captures Ground truth of /data, and writes both volume groups'
# metadata (vgcfgbackup) and blkid's type of each visible volume. Then it shuts the VM
# down cleanly and, with the VM off, runs the harness in one-off containers of the
# devcontainer image (as collect-vm.sh's Host-side runs) on the two .vmdk files:
#   auto-host/  TskAuto walk of the whole sdb .vmdk, the file system of /data's pool
#               volume (host-run.sh --auto --pool-volume N)
#   walk-sda/   the record of a TskAuto walk of the whole sda .vmdk (the stock install:
#               /boot, and the volume group with root and swap)
#   walk-sdb/   the same for the sdb .vmdk
# Results go to RUN_DIR/vm-rhel/ for gate 3, which compares them in the devcontainer.
#
# Exit status: 0 when it ran to the end (the checks may still have found problems; gate
# 3 reports them), 1 if it couldn't collect, 130 if interrupted. The VM is stopped on
# every exit path.
#
# Environment: TSK_RHEL_VM_DIR (rhel-common.sh); TSK_VALIDATE_IMAGE and
# TSK_VALIDATE_WORKSPACE as for collect-vm.sh; TSK_VALIDATE_STEP_TIMEOUT (600 s) per
# guest step and per Host-side run.
set -uo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
# shellcheck source=rhel-common.sh
. "$HERE/rhel-common.sh"

RUN_DIR=${1:?usage: collect-rhel.sh RUN_DIR}
OUT=$RUN_DIR/vm-rhel
GUEST_DIR=/root/tsk-validate
GOUT=$GUEST_DIR/out
STEP_TIMEOUT=${TSK_VALIDATE_STEP_TIMEOUT:-600}
# The size of the corpus's /files/large.bin on the 640 MiB /data.
LARGE_SIZE=192M

rm -rf "$OUT"
mkdir -p "$OUT/guest"
OUT=$(cd "$OUT" && pwd)
status() { printf '%s\n' "$*" >"$OUT/status"; }
vmnote() { printf '%s\n' "$*" >>"$OUT/vm.txt"; }
log() { printf '[collect-rhel] %s\n' "$*" >&2; }
status $'failed\tthe collection did not finish'

HOST_CONTAINER=
GUEST_IP=
SSH_OPTS=()
mapfile -t SSH_OPTS < <(vm_ssh_opts)

gssh() { # gssh <timeout> <command...>
    local t=$1
    shift
    [[ -n $GUEST_IP ]] || GUEST_IP=$(vm_ip) || return 255
    timeout --foreground "$t" ssh "${SSH_OPTS[@]}" "root@$GUEST_IP" "$(printf '%q ' "$@")"
}

cleanup() {
    local rc=$?
    trap - EXIT
    trap '' INT TERM
    if [[ -n $HOST_CONTAINER ]]; then
        docker rm -f "$HOST_CONTAINER" >/dev/null 2>&1
    fi
    if vm_is_running; then
        log "stopping the RHEL VM"
        if "$TSK_VM_SCRIPTS/vm.sh" stop; then vmnote "stopped the VM"; else vmnote "could not stop the VM"; fi
    fi
    exit "$rc"
}
trap cleanup EXIT
trap 'log "interrupted"; exit 130' INT TERM

fail_collect() {
    status "failed"$'\t'"$*"
    log "error: $*"
    exit 1
}

# step <name> <rhel-guest.sh args...>: one guest step, its output in
# guest/<name>.log, its exit status appended to guest/steps.tsv.
step() {
    local name=$1 rc start=$SECONDS
    shift
    gssh "$STEP_TIMEOUT" "$GUEST_DIR/rhel-guest.sh" "$@" >"$OUT/guest/$name.log" 2>&1
    rc=$?
    ((rc == 124)) && echo "timed out after ${STEP_TIMEOUT}s" >>"$OUT/guest/$name.log"
    printf '%s\t%s\t%s\n' "$name" "$rc" $((SECONDS - start)) >>"$OUT/guest/steps.tsv"
    return "$rc"
}

fetch() { gssh "$STEP_TIMEOUT" cat "$GOUT/$1" >"$OUT/guest/$1" || rm -f "$OUT/guest/$1"; }

# --- Prerequisites ---
for t in tsk-corpus capture-ground-truth; do
    [[ -x $REPO/build/guest-static/bin/$t ]] ||
        fail_collect "the static guest build has no $t (test/vm/guest-build.sh failed; see gate 1)"
done
[[ -f $TSK_VM_VMX ]] || fail_collect "no RHEL VM at $TSK_VM_VMX (build it with test/vm/rhel/build-vm.sh)"
command -v vmrun >/dev/null || fail_collect "vmrun is not installed (VMware Workstation)"
command -v docker >/dev/null || fail_collect "docker is not installed on the host"
[[ -x $REPO/build/vm-tools/tsk-harness ]] ||
    fail_collect "the devcontainer build has no build/vm-tools/tsk-harness (test/vm/host-build.sh failed; see logs/vm-host-build.log)"
HOST_IMAGE=${TSK_VALIDATE_IMAGE:-}
if [[ -z $HOST_IMAGE ]]; then
    workspace=${TSK_VALIDATE_WORKSPACE:-$REPO}
    HOST_IMAGE=$(docker ps --filter "label=devcontainer.local_folder=$workspace" --format '{{.Image}}' | head -n1)
fi
[[ -n $HOST_IMAGE ]] || fail_collect "no devcontainer image: no running devcontainer, and TSK_VALIDATE_IMAGE is not set"
printf 'one-off containers of the devcontainer image %s, reading the .vmdk files in %s with the VM off\n' \
    "$HOST_IMAGE" "$TSK_VM_DIR" >"$OUT/host.txt"

# --- In the guest ---
if vm_is_running; then vmnote "the VM was already running"; else vmnote "started the VM"; fi
"$TSK_VM_SCRIPTS/vm.sh" up || fail_collect "the RHEL VM did not start or SSH did not answer"
log "copying the guest tools to $GUEST_DIR"
tar -C "$REPO/build/guest-static" -c bin/tsk-corpus bin/capture-ground-truth -C "$HERE" rhel-guest.sh |
    gssh "$STEP_TIMEOUT" sh -c "rm -rf $GUEST_DIR && mkdir -p $GOUT && tar -x -C $GUEST_DIR" ||
    fail_collect "could not copy the guest tools to the RHEL VM"
gssh 60 cat /etc/redhat-release >"$OUT/release.txt" 2>&1
gssh 60 sh -c 'lvm version | head -n1' >>"$OUT/release.txt" 2>&1

sda_vg=
pool_volume=
if step check-mount check-mount "$WHOLE_MOUNT" "$WHOLE_VG" "$WHOLE_LV" &&
    step corpus corpus "$WHOLE_MOUNT" "$LARGE_SIZE" "$GOUT"; then
    step capture capture "$WHOLE_MOUNT" "$GOUT/ground-truth.manifest"
fi
if step vg-of vg-of /dev/sda2; then
    sda_vg=$(tail -n1 "$OUT/guest/vg-of.log")
    step lvm-sda lvm "$sda_vg" "$GOUT" sda
fi
if step lvm-sdb lvm "$WHOLE_VG" "$GOUT" sdb &&
    step pool-volume pool-volume "$GOUT/sdb-vgcfgbackup.txt" "$WHOLE_LV"; then
    pool_volume=$(sed -nE 's/^pool volume: .* is volume ([0-9]+)$/\1/p' "$OUT/guest/pool-volume.log")
fi
for f in ground-truth.manifest sda-vgcfgbackup.txt sda-lv-types.txt \
    sdb-vgcfgbackup.txt sdb-lv-types.txt; do
    fetch "$f"
done
printf '%s\n' "$sda_vg" >"$OUT/sda-vg"
printf '%s\n' "$pool_volume" >"$OUT/pool-volume"

# --- The VM off, its disks on the host ---
"$TSK_VM_SCRIPTS/vm.sh" stop || fail_collect "the RHEL VM did not stop"
vmnote "shut the VM down before reading its disks"

# host_run <dir> <host-run.sh args before OUT> -- <image>: one Host-side run in a
# one-off container, as collect-vm.sh's host_run, its output in <dir>/<out>.
host_run() {
    local dir=$OUT/$1 out=$2 image rc start=$SECONDS args=()
    shift 2
    while [[ $1 != -- ]]; do
        args+=("$1")
        shift
    done
    image=$2
    mkdir -p "$dir"
    : >"$dir/steps.tsv"
    log "Host-side run: ${args[*]} $image"
    HOST_CONTAINER=tsk-validate-rhel-$$-${dir##*/}
    timeout --foreground "$STEP_TIMEOUT" docker run --rm --init --name "$HOST_CONTAINER" \
        --network none --user "$(id -u):$(id -g)" --workdir "$REPO" \
        --mount "type=bind,source=$REPO,target=$REPO,readonly" \
        --mount "type=bind,source=$TSK_VM_DIR,target=$TSK_VM_DIR,readonly" \
        --mount "type=bind,source=$dir,target=$dir" \
        "$HOST_IMAGE" "$REPO/test/vm/host-run.sh" "${args[@]}" "$dir/$out" - \
        "$image" "$TSK_VM_DIR" "$REPO" >"$dir/host-run.log" 2>&1
    rc=$?
    if ((rc == 124)); then
        echo "timed out after ${STEP_TIMEOUT}s" >>"$dir/host-run.log"
        docker rm -f "$HOST_CONTAINER" >/dev/null 2>&1
    fi
    HOST_CONTAINER=
    printf '%s\t%s\t%s\n' host-run "$rc" $((SECONDS - start)) >>"$dir/steps.tsv"
}

if [[ -n $pool_volume ]]; then
    host_run auto-host host.manifest --auto --pool-volume "$pool_volume" -- "$TSK_VM_VMDK_LVM"
fi
host_run walk-sda walk.out --auto --walk-record -- "$TSK_VM_VMDK"
host_run walk-sdb walk.out --auto --walk-record -- "$TSK_VM_VMDK_LVM"

status ok
log "done"
