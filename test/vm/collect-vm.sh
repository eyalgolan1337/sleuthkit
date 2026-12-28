#!/usr/bin/env bash
# Host side of the validate command's VM gates (test/vm/README.md, "Gate 3:
# Strict checks" and "Gate 4: Best-effort checks"). Runs on the host, never in the devcontainer: it needs vmrun
# and the VM's SSH key. It builds nothing; the static guest build
# (test/vm/guest-build.sh) must already be in build/guest-static/bin.
#
#   test/vm/collect-vm.sh RUN_DIR [--keep-running]
#
# It starts the Validation VM if it isn't running, copies the static guest
# build to it, and for each Strict check partition runs the Strict check
# sequence: generate the Test corpus, sync and freeze, capture Ground truth
# (with the CLI tool checks' file-system summary and stat records), flush the
# block-device cache and drop page caches, check the corpus's XFS formats, the
# Guest-side run on /dev/sdN and its CLI tool checks, the Host-side run on the
# .vmdk and its CLI tool checks, unfreeze. An LVM volume of the second disk
# (#65) is read as a pool volume of /dev/sdb and of the second .vmdk, its
# number taken from LVM's metadata first (pool-volume). Results go to
# RUN_DIR/vm/ for gate 3, which compares them in the devcontainer. Before the
# Strict checks, it runs the Best-effort check of /, /boot and one LVM volume
# for gate 4 (README "Gate 4: Best-effort checks"): Ground truth, the
# Guest-side run and the Host-side run, with no freeze and no cache flush.
# After them, the pool volume list check (pstat on the volume group's first
# physical volume, both sides, README "Gate 3: pool volume list"), with the
# pool volume flags check (the harness's volume list of the pool of all its
# physical volumes, README "Gate 3: pool volume flags") and the VM
# cross-check of the LVM Fixture images (README "LVM fixture images"). Then
# it stops the VM, unless --keep-running is given.
#
# The Host-side run uses the harness of the normal devcontainer build
# (build/vm-tools/tsk-harness; test/vm/host-build.sh builds it) in a one-off
# container of the devcontainer image (TSK_VALIDATE_IMAGE, or the image of the
# running devcontainer of the folder TSK_VALIDATE_WORKSPACE, default this
# checkout; validate.sh passes it), with the repository and the VM
# directory mounted read-only and only the partition's result directory
# writable. test/vm/host-run.sh runs in it.
#
# The file system is unfrozen on every exit path: after each sequence, from an
# EXIT trap on failures, timeouts and interrupts, and, if the host can't reach
# the guest any more, by a timer in the guest armed at each freeze.
#
# Exit status: 0 when it ran to the end (the checks themselves may have found
# problems; gates 3 and 4 report them), 1 if it couldn't collect, 130 if
# interrupted.
#
# Test-only hooks (environment):
#   TSK_VALIDATE_BREAK=PART:PATH   after Ground truth, flip one byte of the file
#                                  PATH on PART's device, and put it back after
#                                  the Host-side run (e.g. sda6:/corpus/links/target.txt)
#   TSK_VALIDATE_FROZEN_PAUSE=N    wait N seconds in each frozen window
#   TSK_VALIDATE_WRONG_SUMMARY=PART:FIELD=VALUE
#                                  gate 3's fsstat checks of PART expect VALUE
#                                  for FIELD instead of the guest's value
#                                  (e.g. sda6:block-size=2048)
#   TSK_VALIDATE_LVM_FIXTURES=DIR  cross-check the LVM Fixture images in DIR
#                                  instead of test/vm/fixtures/lvm (e.g. one
#                                  lvm-fixtures.py build --break wrote)
#   TSK_VALIDATE_WRONG_EXPECTED=PART:TOOL:SPEC
#                                  gate 3's TOOL checks of PART (ils, ifind,
#                                  blkls) get check-tool --override SPEC: an
#                                  expected entry dropped (ils, e.g.
#                                  sda4:ils:/allocated/129=drop), a wrong
#                                  answer (ifind, e.g.
#                                  sda4:ifind:/free-block=128) or summary value
#                                  (blkls, e.g. sda6:blkls:block-count=1)
# Limits (seconds): TSK_VALIDATE_STEP_TIMEOUT (600) per guest step and per
# Host-side run,
# TSK_VALIDATE_FREEZE_LIMIT (1800) after which the guest unfreezes by itself.
set -uo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
# shellcheck source=vm-common.sh
. "$HERE/vm-common.sh"
# shellcheck source=lib/vm_checks.sh
. "$HERE/lib/vm_checks.sh"

RUN_DIR=${1:?usage: collect-vm.sh RUN_DIR [--keep-running]}
KEEP_RUNNING=
[[ ${2:-} == --keep-running ]] && KEEP_RUNNING=1
OUT=$RUN_DIR/vm
GUEST_DIR=/root/tsk-validate
GUEST=$GUEST_DIR/tsk-validate.sh
STEP_TIMEOUT=${TSK_VALIDATE_STEP_TIMEOUT:-600}
FREEZE_LIMIT=${TSK_VALIDATE_FREEZE_LIMIT:-1800}
BREAK=${TSK_VALIDATE_BREAK:-}
PAUSE=${TSK_VALIDATE_FROZEN_PAUSE:-}
WRONG_SUMMARY=${TSK_VALIDATE_WRONG_SUMMARY:-}
WRONG_EXPECTED=${TSK_VALIDATE_WRONG_EXPECTED:-}
LVM_FIXTURES_DIR=${TSK_VALIDATE_LVM_FIXTURES:-$REPO/test/vm/fixtures/lvm}

rm -rf "$OUT"
mkdir -p "$OUT"
# Absolute: the one-off container mounts the result directories by path.
OUT=$(cd "$OUT" && pwd)
# status: one line, "ok" or "failed<TAB>reason"; vm.txt: what happened to the VM.
status() { printf '%s\n' "$*" >"$OUT/status"; }
vmnote() { printf '%s\n' "$*" >>"$OUT/vm.txt"; }
log() { printf '[collect] %s\n' "$*" >&2; }
status $'failed\tthe collection did not finish'

FROZEN_MNT=     # the mount point frozen right now, if any
BROKEN=         # the break hook flipped a byte that isn't back yet
HOST_CONTAINER= # the one-off container of a Host-side run, while it runs

GUEST_IP=
SSH_OPTS=()
mapfile -t SSH_OPTS < <(vm_ssh_opts)

# gssh <timeout> <command...>: run a command in the guest as root. ssh is
# timeout's direct child, so a timeout kills it, and it stays in the
# foreground process group, so Ctrl-C reaches it at once.
gssh() {
    local t=$1
    shift
    [[ -n $GUEST_IP ]] || GUEST_IP=$(vm_ip) || return 255
    timeout --foreground "$t" ssh "${SSH_OPTS[@]}" "root@$GUEST_IP" "$(printf '%q ' "$@")"
}

# run_guest_step <timeout> <tsk-validate.sh args...>
run_guest_step() { gssh "$1" "$GUEST" "${@:2}"; }

cleanup() {
    local rc=$?
    trap - EXIT
    # A second Ctrl-C must not cut the unfreeze short. ssh inherits the
    # ignored signals; each call is still bounded by its timeout.
    trap '' INT TERM
    if [[ -n $HOST_CONTAINER ]]; then
        log "removing the one-off container $HOST_CONTAINER"
        docker rm -f "$HOST_CONTAINER" >/dev/null 2>&1
    fi
    if [[ -n $BROKEN ]]; then
        log "putting back the byte the break hook changed"
        run_guest_step 120 restore || log "error: could not put back the byte; the next run recreates the corpus"
    fi
    if [[ -n $FROZEN_MNT ]]; then
        log "unfreezing $FROZEN_MNT"
        if run_guest_step 120 unfreeze "$FROZEN_MNT"; then
            vmnote "unfroze $FROZEN_MNT on exit (status $rc)"
        else
            log "error: could not unfreeze $FROZEN_MNT; the guest's timer unfreezes it within ${FREEZE_LIMIT}s"
            vmnote "could not unfreeze $FROZEN_MNT on exit; the guest's timer unfreezes it within ${FREEZE_LIMIT}s"
        fi
    fi
    if [[ -z $KEEP_RUNNING ]] && vm_is_running; then
        log "stopping the Validation VM"
        if "$HERE/vm.sh" stop; then vmnote "stopped the VM"; else vmnote "could not stop the VM"; fi
    elif [[ -n $KEEP_RUNNING ]]; then
        vmnote "left the VM running (--keep-running)"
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

# --- The static guest build and the VM. ---
for t in "${GUEST_TOOLS[@]}"; do
    [[ -x $REPO/build/guest-static/bin/$t ]] ||
        fail_collect "the static guest build has no $t (test/vm/guest-build.sh failed; see gate 1)"
done
[[ -f $TSK_VM_VMX ]] || fail_collect "no Validation VM at $TSK_VM_VMX (build it with test/vm/build-vm.sh)"
command -v vmrun >/dev/null || fail_collect "vmrun is not installed (VMware Workstation)"

was_running=
vm_is_running && was_running=1
"$HERE/vm.sh" up || fail_collect "the Validation VM did not start or SSH did not answer"
if [[ -n $was_running ]]; then vmnote "the VM was already running"; else vmnote "started the VM"; fi

log "copying the static guest build to $GUEST_DIR"
tar -C "$REPO/build/guest-static" -c bin -C "$HERE/guest" tsk-validate.sh \
    -C "$HERE/toolcheck" run-tools.sh run-pstat.sh |
    gssh "$STEP_TIMEOUT" sh -c "rm -rf $GUEST_DIR && mkdir -p $GUEST_DIR && tar -x -C $GUEST_DIR" ||
    fail_collect "could not copy the static guest build to the guest"

run_guest_step "$STEP_TIMEOUT" tools >"$OUT/tools.txt" 2>&1 ||
    fail_collect "the static guest tools don't run in the guest: $(grep -m1 FAIL "$OUT/tools.txt")"

# --- The Host-side run's one-off container. ---
HOST_HARNESS=$REPO/build/vm-tools/tsk-harness
HOST_IMAGE=${TSK_VALIDATE_IMAGE:-}
HOST_ERR= # why Host-side runs can't happen, if they can't
if ! command -v docker >/dev/null; then
    HOST_ERR="docker is not installed on the host"
elif [[ ! -x $HOST_HARNESS ]]; then
    HOST_ERR="the devcontainer build has no build/vm-tools/tsk-harness (test/vm/host-build.sh failed; see logs/vm-host-build.log)"
elif [[ ! -f $TSK_VM_VMDK ]]; then
    HOST_ERR="no .vmdk at $TSK_VM_VMDK"
else
    if [[ -z $HOST_IMAGE ]]; then
        workspace=${TSK_VALIDATE_WORKSPACE:-$REPO}
        HOST_IMAGE=$(docker ps --filter "label=devcontainer.local_folder=$workspace" --format '{{.Image}}' | head -n1)
    fi
    if [[ -z $HOST_IMAGE ]]; then
        HOST_ERR="no devcontainer image: no running devcontainer for $workspace, and TSK_VALIDATE_IMAGE is not set"
    elif ! docker image inspect "$HOST_IMAGE" >/dev/null 2>&1; then
        HOST_ERR="the devcontainer image $HOST_IMAGE does not exist"
    fi
fi
if [[ -n $HOST_ERR ]]; then
    log "error: no Host-side runs: $HOST_ERR"
    printf 'no Host-side runs: %s\n' "$HOST_ERR" >"$OUT/host.txt"
else
    printf 'one-off containers of the devcontainer image %s, reading %s\n' "$HOST_IMAGE" "$TSK_VM_VMDK" >"$OUT/host.txt"
fi

# The pool volume number of each LVM volume in this run (pool_volume_step).
declare -A POOL_VOLUME=()

# host_where <partition>: what a Host-side run reads, one per line: the
# .vmdk, the partition(s) of it, and, for an LVM volume, --pool-volume N.
# The guest's sdaN is the Nth partition of the system disk's .vmdk; an LVM
# volume is a pool volume of the second .vmdk, at its members' partitions.
host_where() {
    if vm_is_lvm "$1"; then
        printf '%s\n' "$TSK_VM_VMDK_LVM" "${LVM_MEMBERS[$1]}" --pool-volume "${POOL_VOLUME[$1]:-}"
    else
        printf '%s\n' "$TSK_VM_VMDK" "${1#sda}"
    fi
}

# host_where_error <partition>: why the Host-side runs of the partition
# can't happen, if they can't.
host_where_error() {
    if [[ -n $HOST_ERR ]]; then
        echo "$HOST_ERR"
    elif vm_is_lvm "$1" && [[ ! -f $TSK_VM_VMDK_LVM ]]; then
        echo "no .vmdk of the LVM disk at $TSK_VM_VMDK_LVM (rebuild the VM with test/vm/build-vm.sh)"
    elif vm_is_lvm "$1" && [[ -z ${POOL_VOLUME[$1]:-} ]]; then
        echo "the pool volume number of $1 is not known (see the step pool-volume of the Guest side)"
    fi
}

# host_run <partition> [<result dir> [auto|reopen]]: the Host-side run of
# the partition, in a one-off container. Results in the result directory
# (default strict-host/<partition>/, the Strict check's), like a guest
# step's. With auto (an LVM volume, #68), the harness walks the whole .vmdk
# with TskAuto for the volume's pool volume instead (host-run.sh --auto);
# with reopen (#88), it opens that file system again after the walk
# (host-run.sh --auto --reopen).
host_run() {
    local part=$1 dir=${2:-$OUT/strict-host/$1} auto=${3:-} rc start err image where pool=()
    mkdir -p "$dir"
    : >"$dir/steps.tsv"
    start=$SECONDS
    err=$(host_where_error "$part")
    { read -r image; read -r where; mapfile -t pool; } < <(host_where "$part")
    if [[ $auto == reopen ]]; then
        pool=(--auto --reopen "${pool[@]}")
        where=-
    elif [[ -n $auto ]]; then
        pool=(--auto "${pool[@]}")
        where=-
    fi
    if [[ -n $err ]]; then
        echo "$err" >"$dir/host-run.log"
        rc=125
    elif [[ -n $auto ]]; then
        log "Host-side TskAuto walk$([[ $auto == reopen ]] && echo ", reopened after it"): $image, pool volume ${pool[-1]}"
    else
        log "Host-side run: $image, partition $where${pool[1]:+, pool volume ${pool[1]}}"
    fi
    if [[ -z $err ]]; then
        HOST_CONTAINER=tsk-validate-host-$$-$part
        timeout --foreground "$STEP_TIMEOUT" docker run --rm --init --name "$HOST_CONTAINER" \
            --network none --user "$(id -u):$(id -g)" --workdir "$REPO" \
            --mount "type=bind,source=$REPO,target=$REPO,readonly" \
            --mount "type=bind,source=$TSK_VM_DIR,target=$TSK_VM_DIR,readonly" \
            --mount "type=bind,source=$dir,target=$dir" \
            "$HOST_IMAGE" "$REPO/test/vm/host-run.sh" "${pool[@]}" "$dir/host.manifest" "$where" \
            "$image" "$TSK_VM_DIR" "$REPO" >"$dir/host-run.log" 2>&1
        rc=$?
        if ((rc == 124)); then
            echo "timed out after ${STEP_TIMEOUT}s" >>"$dir/host-run.log"
            docker rm -f "$HOST_CONTAINER" >/dev/null 2>&1
        fi
        HOST_CONTAINER=
    fi
    printf '%s\t%s\t%s\n' host-run "$rc" $((SECONDS - start)) >>"$dir/steps.tsv"
}

# host_tools <partition>: the CLI tool checks of the Host-side run, in a
# one-off container like host_run's (host-run.sh --tools): fls, icat, fsstat,
# istat, ils, ifind and blkls of the normal build on partition N of the
# .vmdk, against the Ground truth of the same frozen window, which is fetched
# first. Results in strict-host/<partition>/tools/, the step's log and exit
# status in strict-host/<partition>/tool-steps/ (apart from the harness's
# steps.tsv, so that gate 3 reports them in the CLI tool checks only).
host_tools() {
    local part=$1 dir=$OUT/strict-host/$1 gt=$OUT/strict-guest/$1 rc start
    local gout=$GUEST_DIR/out/$1 log=$OUT/strict-host/$1/tool-steps/host-tools.log
    local err image where pool=()
    mkdir -p "$dir/tools" "$dir/tool-steps"
    start=$SECONDS
    err=$(host_where_error "$part")
    { read -r image; read -r where; mapfile -t pool; } < <(host_where "$part")
    if [[ -n $err ]]; then
        echo "$err" >"$log"
        rc=125
    elif ! fetch "$gout/ground-truth.manifest" "$gt/ground-truth.manifest" ||
        ! fetch "$gout/stat.txt" "$gt/stat.txt" ||
        ! fetch "$gout/ifind-blocks.txt" "$gt/ifind-blocks.txt"; then
        echo "could not fetch Ground truth from the guest (see capture-tools)" >"$log"
        rc=125
    else
        log "CLI tool checks, Host side: $image, partition $where${pool[1]:+, pool volume ${pool[1]}}"
        HOST_CONTAINER=tsk-validate-host-tools-$$-$part
        timeout --foreground "$STEP_TIMEOUT" docker run --rm --init --name "$HOST_CONTAINER" \
            --network none --user "$(id -u):$(id -g)" --workdir "$REPO" \
            --mount "type=bind,source=$REPO,target=$REPO,readonly" \
            --mount "type=bind,source=$TSK_VM_DIR,target=$TSK_VM_DIR,readonly" \
            --mount "type=bind,source=$gt,target=$gt,readonly" \
            --mount "type=bind,source=$dir/tools,target=$dir/tools" \
            "$HOST_IMAGE" "$REPO/test/vm/host-run.sh" --tools "$gt" "${pool[@]}" "$dir/tools" \
            "$where" "$image" "$TSK_VM_DIR" "$REPO" >"$log" 2>&1
        rc=$?
        if ((rc == 124)); then
            echo "timed out after ${STEP_TIMEOUT}s" >>"$log"
            docker rm -f "$HOST_CONTAINER" >/dev/null 2>&1
        fi
        HOST_CONTAINER=
    fi
    printf '%s\t%s\t%s\n' host-tools "$rc" $((SECONDS - start)) >>"$dir/tool-steps/steps.tsv"
}

# --- Steps in the guest, for both kinds of check. ---
# step <part-dir> <tsk-validate.sh command> [args...]: runs one step, its
# output in <command>.log, its exit status appended to steps.tsv. Returns the
# exit status.
step() {
    local dir=$1 name=$2 rc start
    shift
    start=$SECONDS
    run_guest_step "$STEP_TIMEOUT" "$@" >"$dir/$name.log" 2>&1
    rc=$?
    ((rc == 124)) && echo "timed out after ${STEP_TIMEOUT}s" >>"$dir/$name.log"
    printf '%s\t%s\t%s\n' "$name" "$rc" $((SECONDS - start)) >>"$dir/steps.tsv"
    return "$rc"
}

fetch() { # fetch <guest-file> <host-file>
    gssh "$STEP_TIMEOUT" cat "$1" >"$2"
}

# pool_volume_step <partition> <dir>: for an LVM volume, the guest's
# pool-volume step, which reads the volume's -B number from LVM's metadata;
# it is kept in POOL_VOLUME and <dir>/pool-volume. Nothing for a partition.
pool_volume_step() {
    local part=$1 dir=$2 n
    vm_is_lvm "$part" || return 0
    step "$dir" pool-volume "$LVM_VG" "$(vm_lv_name "$part")" || return 1
    n=$(sed -nE 's/^pool volume: .* is volume ([0-9]+)$/\1/p' "$dir/pool-volume.log")
    [[ $n =~ ^[0-9]+$ ]] || return 1
    POOL_VOLUME[$part]=$n
    echo "$n" >"$dir/pool-volume"
}

# guest_read <partition>: what a Guest-side run reads, one per line: the
# device, then the harness's options. A partition is its own /dev/sdaN; an
# LVM volume is a pool volume of /dev/sdb, at its members' partitions.
guest_read() {
    local m members
    if vm_is_lvm "$1"; then
        echo "/dev/$LVM_DISK"
        IFS=, read -r -a members <<<"${LVM_MEMBERS[$1]}"
        for m in "${members[@]}"; do printf '%s\n' --partition "$m"; done
        printf '%s\n' --pool-volume "${POOL_VOLUME[$1]}"
    else
        echo "/dev/$1"
    fi
}

# guest_tools_where <partition>: run-tools's arguments after DEV and DIR: none
# for a partition, the member and the -B number for an LVM volume.
guest_tools_where() {
    vm_is_lvm "$1" && printf '%s\n' "${LVM_MEMBERS[$1]}" "${POOL_VOLUME[$1]}"
    return 0
}

# strict_check <partition> <mount point>: the Strict check sequence. The
# guest's steps go to strict-guest/<partition>/, the Host-side run's to
# strict-host/<partition>/.
strict_check() {
    local part=$1 mnt=$2 dev dir=$OUT/strict-guest/$1 gout=$GUEST_DIR/out/$1
    local break_path= rc spots walk_spots tdir=$dir/tool-steps target=() tools_where=()
    local flush_devs tools= auto= adir=$dir/auto reopen= rdir=$dir/reopen
    dev=$(vm_fs_device "$part")
    flush_devs=("$dev")
    vm_is_lvm "$part" && flush_devs+=("/dev/$LVM_DISK")
    vm_tool_checks "$part" && tools=1
    vm_auto_checks "$part" && auto=1
    vm_reopen_checks "$part" && reopen=1
    mkdir -p "$dir" "$tdir"
    : >"$dir/steps.tsv"
    # The TskAuto walk check's guest step (#68), apart from the harness's.
    if [[ -n $auto ]]; then
        mkdir -p "$adir"
        : >"$adir/steps.tsv"
    fi
    # The reopen check's guest step (#88), likewise.
    if [[ -n $reopen ]]; then
        mkdir -p "$rdir"
        : >"$rdir/steps.tsv"
    fi
    # The CLI tool checks' guest steps, apart from the harness's.
    : >"$tdir/steps.tsv"
    log "Strict check: $mnt ($part)"
    mapfile -t spots < <(spot_check_paths "$part")
    # ifind -d's spot checks: the istat spot-check paths and the extent
    # B+tree file.
    walk_spots=("${spots[@]}" /corpus/fragmented/extents.bin)
    if [[ $WRONG_SUMMARY == "$part":* ]]; then
        printf '%s\n' "${WRONG_SUMMARY#*:}" >"$dir/summary-override"
    fi
    if [[ $WRONG_EXPECTED == "$part":*:* ]]; then
        local spec=${WRONG_EXPECTED#*:}
        printf '%s\n' "${spec#*:}" >"$dir/override-${spec%%:*}"
    fi
    [[ $BREAK == "$part":* ]] && break_path=${BREAK#*:}

    step "$dir" check-mount "$dev" "$mnt" || return 0
    pool_volume_step "$part" "$dir" || return 0
    mapfile -t target < <(guest_read "$part")
    mapfile -t tools_where < <(guest_tools_where "$part")
    gssh "$STEP_TIMEOUT" sh -c "rm -rf $gout && mkdir -p $gout" || return 0
    step "$dir" corpus "$mnt" "$(corpus_large_size "$part")" \
        "$(corpus_churn_files "$part")" "$gout/corpus-deleted.txt" || return 0
    if [[ -n $break_path ]]; then
        step "$dir" break-locate "$mnt" "$dev" "$break_path" || return 0
    fi

    FROZEN_MNT=$mnt
    if ! step "$dir" freeze "$mnt" "$FREEZE_LIMIT"; then
        # A half-done freeze: unfreeze, or stop here so cleanup tries again.
        step "$dir" unfreeze "$mnt" || fail_collect "could not unfreeze $mnt"
        FROZEN_MNT=
        return 0
    fi
    if step "$dir" capture "$mnt" "$gout/ground-truth.manifest" || (($? == 1)); then
        [[ -n $tools ]] && step "$tdir" capture-tools "$mnt" "$dev" "$gout" "${spots[@]}"
        if [[ -n $break_path ]]; then
            BROKEN=1
            step "$dir" break
        fi
        if step "$dir" flush "${flush_devs[@]}"; then
            step "$dir" corpus-formats "$mnt" "$dev" "$(corpus_churn_files "$part")"
            [[ -n $tools ]] && step "$tdir" capture-walks "$mnt" "$dev" "$gout" "${walk_spots[@]}"
            step "$dir" run "${target[0]}" "$gout/guest.manifest" "${target[@]:1}"
            [[ -n $tools ]] && step "$tdir" run-tools "${target[0]}" "$gout" "${tools_where[@]}"
            [[ -n $auto ]] && step "$adir" run "/dev/$LVM_DISK" "$gout/auto.manifest" \
                --auto --pool-volume "${POOL_VOLUME[$part]}"
            [[ -n $reopen ]] && step "$rdir" run "/dev/$LVM_DISK" "$gout/reopen.manifest" \
                --auto --reopen --pool-volume "${POOL_VOLUME[$part]}"
        fi
        host_run "$part"
        [[ -n $tools ]] && host_tools "$part"
        [[ -n $auto ]] && host_run "$part" "$OUT/strict-host/$part/auto" auto
        [[ -n $reopen ]] && host_run "$part" "$OUT/strict-host/$part/reopen" reopen
        if [[ -n $PAUSE ]]; then
            log "test hook: waiting ${PAUSE}s with $mnt frozen"
            sleep "$PAUSE"
        fi
        if [[ -n $BROKEN ]]; then
            step "$dir" restore && BROKEN=
        fi
    fi
    step "$dir" unfreeze "$mnt"
    rc=$?
    ((rc == 0)) && FROZEN_MNT=
    # A step that failed to unfreeze stops the collection: cleanup tries again.
    ((rc == 0)) || fail_collect "could not unfreeze $mnt"

    fetch "$gout/ground-truth.manifest" "$dir/ground-truth.manifest" || rm -f "$dir/ground-truth.manifest"
    fetch "$gout/guest.manifest" "$dir/guest.manifest" || rm -f "$dir/guest.manifest"
    if [[ -n $auto ]]; then
        fetch "$gout/auto.manifest" "$adir/guest.manifest" || rm -f "$adir/guest.manifest"
    fi
    if [[ -n $reopen ]]; then
        fetch "$gout/reopen.manifest" "$rdir/guest.manifest" || rm -f "$rdir/guest.manifest"
    fi
    # The CLI tool checks' Ground truth and the Guest side's tool output.
    fetch "$gout/fs-summary.txt" "$dir/fs-summary.txt" || rm -f "$dir/fs-summary.txt"
    fetch "$gout/stat.txt" "$dir/stat.txt" || rm -f "$dir/stat.txt"
    # The walk checks' Ground truth.
    local f
    for f in walk-record.txt ifind-blocks.txt corpus-deleted.txt; do
        fetch "$gout/$f" "$dir/$f" || rm -f "$dir/$f"
    done
    rm -rf "$dir/tools"
    gssh "$STEP_TIMEOUT" sh -c "cd $gout && tar -c tools" | tar -x -C "$dir" ||
        rm -rf "$dir/tools"
    return 0
}

# --- Best-effort checks (gate 4). ---
# Their outputs go to tmpfs in the guest, not to the file systems they check.
BEST_EFFORT_GUEST_OUT=/run/tsk-validate/out

# guest_time <file>: the guest's clock now, in nanoseconds since the epoch.
# A run's timestamp comes from the guest's clock, which also set the ctimes it
# is compared with.
guest_time() {
    gssh 60 date +%s%N >"$1" 2>&1 || : >"$1"
}

# best_effort_check <partition> <mount point>: the Best-effort check of a file
# system in use. No freeze and no cache flush: Ground truth of the file system
# alone (capture-fs), the Guest-side run on /dev/sdN, the Host-side run on the
# .vmdk. The guest's clock is read when Ground truth capture starts
# (gt-start-time) and when each run finishes (run-time). The guest's steps go
# to best-effort-guest/<partition>/, the Host-side run's to
# best-effort-host/<partition>/.
best_effort_check() {
    local part=$1 mnt=$2 dir=$OUT/best-effort-guest/$1 host_dir=$OUT/best-effort-host/$1
    local gout=$BEST_EFFORT_GUEST_OUT/$1
    mkdir -p "$dir" "$host_dir"
    : >"$dir/steps.tsv"
    log "Best-effort check: $mnt ($part)"
    best_effort_steps "$part" "$mnt" "$dir" "$host_dir" "$gout"
    fetch "$gout/ground-truth.manifest" "$dir/ground-truth.manifest" || rm -f "$dir/ground-truth.manifest"
    fetch "$gout/guest.manifest" "$dir/guest.manifest" || rm -f "$dir/guest.manifest"
    gssh "$STEP_TIMEOUT" rm -rf "$gout"
}

# best_effort_steps <partition> <mount point> <guest dir> <host dir> <guest
# output dir>: the steps of best_effort_check; stops at the first step that
# leaves nothing to compare.
best_effort_steps() {
    local part=$1 mnt=$2 dir=$3 host_dir=$4 gout=$5 dev target=()
    dev=$(vm_fs_device "$part")
    step "$dir" check-mount "$dev" "$mnt" || return 0
    pool_volume_step "$part" "$dir" || return 0
    mapfile -t target < <(guest_read "$part")
    gssh "$STEP_TIMEOUT" sh -c "rm -rf $gout && mkdir -p $gout" || return 0
    guest_time "$dir/gt-start-time"
    # 1: Ground truth is incomplete (an entry vanished while it was read);
    # gate 4 reports it, and the comparison still runs.
    step "$dir" capture-fs "$mnt" "$gout/ground-truth.manifest" || (($? == 1)) || return 0
    step "$dir" run "${target[0]}" "$gout/guest.manifest" "${target[@]:1}"
    guest_time "$dir/run-time"
    host_run "$part" "$host_dir"
    guest_time "$host_dir/run-time"
}

# First, so the guest's caches are as normal use leaves them: the Strict
# checks drop the page caches.
for entry in "${BEST_EFFORT_PARTITIONS[@]}"; do
    read -r part mnt <<<"$entry"
    best_effort_check "$part" "$mnt"
done

# --- Strict checks (gate 3). ---
for entry in "${STRICT_PARTITIONS[@]}"; do
    read -r part mnt <<<"$entry"
    strict_check "$part" "$mnt"
done

# --- The pool volume list (gate 3, #66). ---
# pstat_check: pstat on the volume group's first physical volume, and the
# harness's volume list of the pool of all of them (LVM_POOL_MEMBERS),
# against the metadata the guest's LVM tools write (tsk-validate.sh pstat): the Guest
# side on /dev/sdb, results in pstat/guest/ with Ground truth
# (vgcfgbackup.txt), the Host side on the LVM disk's .vmdk in a one-off
# container (host-run.sh --pstat), results in pstat/host/. Gate 3 compares.
pstat_check() {
    local dir=$OUT/pstat/guest hdir=$OUT/pstat/host gout=$GUEST_DIR/out/pstat f rc start err=
    mkdir -p "$dir" "$hdir"
    : >"$dir/steps.tsv"
    : >"$hdir/steps.tsv"
    log "Pool volume list: pstat on partition $LVM_PSTAT_MEMBER of /dev/$LVM_DISK and of the LVM disk's .vmdk"
    gssh "$STEP_TIMEOUT" sh -c "rm -rf $gout && mkdir -p $gout" || return 0
    step "$dir" pstat "$LVM_VG" "/dev/$LVM_DISK" "$LVM_PSTAT_MEMBER" "$gout" "$LVM_POOL_MEMBERS"
    for f in vgcfgbackup.txt lv-types.txt pstat.out pstat.err pstat.status \
        pool-volumes.out pool-volumes.err pool-volumes.status \
        walk.out walk.err walk.status; do
        fetch "$gout/$f" "$dir/$f" || rm -f "$dir/$f"
    done

    start=$SECONDS
    if [[ -n $HOST_ERR ]]; then
        err=$HOST_ERR
    elif [[ ! -f $TSK_VM_VMDK_LVM ]]; then
        err="no .vmdk of the LVM disk at $TSK_VM_VMDK_LVM (rebuild the VM with test/vm/build-vm.sh)"
    fi
    if [[ -n $err ]]; then
        echo "$err" >"$hdir/host-run.log"
        rc=125
    else
        HOST_CONTAINER=tsk-validate-host-pstat-$$
        timeout --foreground "$STEP_TIMEOUT" docker run --rm --init --name "$HOST_CONTAINER" \
            --network none --user "$(id -u):$(id -g)" --workdir "$REPO" \
            --mount "type=bind,source=$REPO,target=$REPO,readonly" \
            --mount "type=bind,source=$TSK_VM_DIR,target=$TSK_VM_DIR,readonly" \
            --mount "type=bind,source=$hdir,target=$hdir" \
            "$HOST_IMAGE" "$REPO/test/vm/host-run.sh" --pstat --members "$LVM_POOL_MEMBERS" \
            "$hdir" "$LVM_PSTAT_MEMBER" \
            "$TSK_VM_VMDK_LVM" "$TSK_VM_DIR" "$REPO" >"$hdir/host-run.log" 2>&1
        rc=$?
        if ((rc == 124)); then
            echo "timed out after ${STEP_TIMEOUT}s" >>"$hdir/host-run.log"
            docker rm -f "$HOST_CONTAINER" >/dev/null 2>&1
        fi
        HOST_CONTAINER=
    fi
    printf '%s\t%s\t%s\n' host-run "$rc" $((SECONDS - start)) >>"$hdir/steps.tsv"
}
pstat_check

# --- The LVM Fixture images in real LVM (gate 3, #65). ---
# lvm_fixtures_check: copies the Fixture images (.img.xz) and their records
# to the guest, and has the guest attach each fixture on read-only loop
# devices, list its volumes and hash the ones it can activate
# (tsk-validate.sh lvm-fixture). Gate 3 compares that with the records. The
# results go to lvm-fixtures/<fixture>.txt, the source directory to
# lvm-fixtures/source.
lvm_fixtures_check() {
    local dir=$OUT/lvm-fixtures gdir=$GUEST_DIR/lvm-fixtures files=() rec name rc start
    mkdir -p "$dir"
    : >"$dir/steps.tsv"
    printf '%s\n' "$LVM_FIXTURES_DIR" >"$dir/source"
    log "LVM Fixture images in real LVM: $LVM_FIXTURES_DIR"
    if ! mapfile -t files < <(cd "$LVM_FIXTURES_DIR" && ls -- *.img.xz *.volumes) || ((${#files[@]} == 0)); then
        echo "no Fixture images in $LVM_FIXTURES_DIR" >"$dir/copy.log"
        printf 'copy\t1\t0\n' >>"$dir/steps.tsv"
        return 0
    fi
    if ! tar -C "$LVM_FIXTURES_DIR" -c -- "${files[@]}" |
        gssh "$STEP_TIMEOUT" sh -c "rm -rf $gdir && mkdir -p $gdir && tar -x -C $gdir" >"$dir/copy.log" 2>&1; then
        printf 'copy\t1\t0\n' >>"$dir/steps.tsv"
        return 0
    fi
    for rec in "$LVM_FIXTURES_DIR"/*.volumes; do
        name=$(basename "$rec" .volumes)
        start=$SECONDS
        run_guest_step "$STEP_TIMEOUT" lvm-fixture "$gdir" "$name" >"$dir/$name.txt" 2>"$dir/$name.err"
        rc=$?
        printf '%s\t%s\t%s\n' "$name" "$rc" $((SECONDS - start)) >>"$dir/steps.tsv"
    done
    gssh "$STEP_TIMEOUT" rm -rf "$gdir"
}
lvm_fixtures_check

status ok
log "done"
