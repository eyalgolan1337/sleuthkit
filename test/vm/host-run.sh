#!/usr/bin/env bash
# The Host-side run of a Strict check (test/vm/README.md, "Gate 3: Strict
# checks"), inside the one-off container that test/vm/collect-vm.sh starts
# from the devcontainer image with the repository and the VM directory
# mounted read-only:
#
#   test/vm/host-run.sh [--pool-volume N] OUT PARTITION IMAGE [READ-ONLY-DIR...]
#   test/vm/host-run.sh --auto --pool-volume N OUT - IMAGE [READ-ONLY-DIR...]
#   test/vm/host-run.sh --auto --walk-record OUT - IMAGE [READ-ONLY-DIR...]
#   test/vm/host-run.sh --auto --reopen --pool-volume N OUT - IMAGE [READ-ONLY-DIR...]
#   test/vm/host-run.sh --tools GT-DIR [--pool-volume N] OUT PARTITION IMAGE [READ-ONLY-DIR...]
#   test/vm/host-run.sh --pstat [--members M,N] OUT PARTITION IMAGE [READ-ONLY-DIR...]
#
# First it tries to write to IMAGE (an open for appending, which writes no
# data) and to create a file in each READ-ONLY-DIR. Each attempt must fail:
# it prints "read-only: PATH: <error>" for each one that does, and
# "WRITABLE: PATH" for each one that doesn't. If anything is writable, it
# stops there. Otherwise it runs the harness of the normal devcontainer build
# (build/vm-tools/tsk-harness) on PARTITION of IMAGE, opened read-only, with
# the Manifest in OUT. With --pool-volume (an LVM volume, #65), PARTITION is
# the pool's members, comma-separated (1,2), and the harness reads pool
# volume N (its --pool-volume, the fstools' -B). With --auto (#68), the
# harness walks the whole IMAGE with TskAuto instead and writes the file
# system it finds in pool volume N (tsk-harness --auto); PARTITION is -.
# With --auto --walk-record (#78), OUT is the record of that whole walk
# (tsk-harness --auto --walk-record) instead of a Manifest. With --auto
# --reopen (#88), the file system of pool volume N is opened again after the
# walk from the location the walk took (tsk-harness --auto --reopen).
#
# Exit status: the harness's (0 complete, 1 incomplete, 2 error), 3 if
# something was writable, 127 if the harness isn't built.
#
# With --tools, it runs the CLI tool checks instead of the harness, after
# the same write attempts: test/vm/toolcheck/run-tools.sh with fls, icat,
# fsstat, istat, ils, ifind, blkls and mmls of the normal build
# (tools/fstools, tools/vstools), reading GT-DIR's ground-truth.manifest,
# stat.txt and ifind-blocks.txt and writing to the directory OUT. Exit
# status: run-tools.sh's (0 ran, 2 error), 3 and 127 as above.
#
# With --pstat, it runs the pool volume list check's Host side instead (#66),
# after the same write attempts: test/vm/toolcheck/run-pstat.sh with pstat
# and mmls of the normal build on PARTITION of IMAGE, a physical volume,
# writing to the directory OUT; with --members, also the harness's volume
# list of the pool of those partitions (the pool volume flags check, #70).
# Exit status: run-pstat.sh's (0 ran, 2 error), 3 and 127 as above.
set -uo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
HARNESS=$REPO/build/vm-tools/tsk-harness

gt_dir= pool_volume= pstat= auto= pool_members= walk_record= reopen=
if [[ ${1:-} == --auto ]]; then
    auto=1
    shift
    if [[ ${1:-} == --walk-record ]]; then
        walk_record=1
        shift
    elif [[ ${1:-} == --reopen ]]; then
        reopen=1
        shift
    fi
elif [[ ${1:-} == --tools ]]; then
    gt_dir=${2:-}
    shift 2
elif [[ ${1:-} == --pstat ]]; then
    pstat=1
    shift
    if [[ ${1:-} == --members ]]; then
        pool_members=${2:-}
        shift 2
    fi
fi
if [[ ${1:-} == --pool-volume ]]; then
    pool_volume=${2:-}
    shift 2
fi
if (($# < 3)); then
    sed -n '2,45p' "$0" >&2
    exit 2
fi
out=$1 partition=$2 image=$3
shift 3
# The harness's arguments for the partition(s): one --partition per member;
# none for --auto, which walks the whole image.
where=()
IFS=, read -r -a members <<<"$partition"
if [[ -n $walk_record ]]; then
    [[ -z $pool_volume ]] || { echo "host-run.sh: --walk-record excludes --pool-volume" >&2; exit 2; }
    where+=(--auto --walk-record)
elif [[ -n $auto ]]; then
    [[ -n $pool_volume ]] || { echo "host-run.sh: --auto needs --pool-volume or --walk-record" >&2; exit 2; }
    where+=(--auto)
    [[ -z $reopen ]] || where+=(--reopen)
else
    for m in "${members[@]}"; do
        where+=(--partition "$m")
    done
fi
[[ -z $pool_volume ]] || where+=(--pool-volume "$pool_volume")

writable=0
# probe PATH ACTION...: ACTION is the write attempt; it must fail.
probe() {
    local path=$1 err
    shift
    if err=$("$@" 2>&1); then
        echo "WRITABLE: $path"
        writable=1
    else
        # The shell's message ends with the error, e.g. "Read-only file system".
        echo "read-only: $path: ${err##*: }"
    fi
}
append_open() { LC_ALL=C bash -c ': >>"$1"' _ "$1"; }
create_in() {
    local f
    f=$(LC_ALL=C mktemp -p "$1" .tsk-validate-write-probe.XXXXXX) || return 1
    rm -f "$f"
}

# A path that isn't there (a missing mount) would fail its write probe too.
[[ -f $image ]] || { echo "host-run.sh: no image at $image" >&2; exit 2; }
for d in "$@"; do
    [[ -d $d ]] || { echo "host-run.sh: no directory $d (not mounted?)" >&2; exit 2; }
done
probe "$image" append_open "$image"
for d in "$@"; do
    probe "$d" create_in "$d"
done
if ((writable)); then
    echo "host-run.sh: refusing to run: the paths above must be read-only (mounted :ro)" >&2
    exit 3
fi

if [[ -n $pstat ]]; then
    for t in pooltools/pstat vstools/mmls; do
        [[ -x $REPO/tools/$t ]] || {
            echo "host-run.sh: $REPO/tools/$t is not built (test/vm/host-build.sh)" >&2
            exit 127
        }
    done
    [[ -z $pool_members || -x $HARNESS ]] || {
        echo "host-run.sh: $HARNESS is not built (test/vm/host-build.sh)" >&2
        exit 127
    }
    PATH=$REPO/tools/pooltools:$REPO/tools/vstools:$(dirname "$HARNESS"):$PATH exec \
        "$REPO/test/vm/toolcheck/run-pstat.sh" "$image" "$out" "$partition" ${pool_members:+"$pool_members"}
fi

if [[ -n $gt_dir ]]; then
    for t in fstools/fls fstools/icat fstools/fsstat fstools/istat fstools/ils \
        fstools/ifind fstools/blkls vstools/mmls; do
        [[ -x $REPO/tools/$t ]] || {
            echo "host-run.sh: $REPO/tools/$t is not built (test/vm/host-build.sh)" >&2
            exit 127
        }
    done
    # The fstools take one pool member (#65): no CLI tool checks for a
    # volume on several.
    ((${#members[@]} == 1)) || {
        echo "host-run.sh: the CLI tools read one partition, not $partition" >&2
        exit 2
    }
    PATH=$REPO/tools/fstools:$REPO/tools/vstools:$PATH exec \
        "$REPO/test/vm/toolcheck/run-tools.sh" "$image" "$out" \
        "$gt_dir/ground-truth.manifest" "$gt_dir/stat.txt" \
        "$gt_dir/ifind-blocks.txt" "$partition" ${pool_volume:+"$pool_volume"}
fi

[[ -x $HARNESS ]] || {
    echo "host-run.sh: $HARNESS is not built (test/vm/host-build.sh)" >&2
    exit 127
}
exec "$HARNESS" "${where[@]}" -o "$out" "$image"
