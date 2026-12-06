#!/usr/bin/env bash
# Runs pstat on a physical volume of an LVM volume group for the pool volume
# list check (test/vm/README.md, "Gate 3: pool volume list"; #66), and the
# harness's volume list of the pool of all its physical volumes for the pool
# volume flags check (#70):
#
#   run-pstat.sh IMAGE OUT PARTITION [MEMBERS]
#
# IMAGE is what the tools read: /dev/sdb in the guest (the Guest side), the
# LVM disk's .vmdk in the one-off container (the Host side). pstat and mmls
# come from PATH: the static guest build in the guest, the normal build on
# the Host side. PARTITION is the physical volume: the Nth allocated
# partition mmls lists, as for run-tools.sh. MEMBERS are the physical
# volumes of the pool volume flags check, comma-separated partition numbers
# (1,2), listed with tsk-harness --list-pool-volumes (also from PATH); with
# them, the harness also walks the whole IMAGE with TskAuto and writes the
# walk's record for the TskAuto walk record check (#78).
# Nothing is written to IMAGE.
#
# Results in the directory OUT: pstat.out, pstat.err and pstat.status
# (pstat's exit status); with MEMBERS, pool-volumes.out, pool-volumes.err
# and pool-volumes.status (the harness's), and walk.out, walk.err and
# walk.status (tsk-harness --auto --walk-record). test/vm/lib/pstat_check.py
# compares them with the volume group's metadata as the guest's LVM tools
# print it.
#
# Exit status 0 when pstat ran (it may have failed; the comparison reports
# that), 2 on bad usage or when the partition can't be found.
set -uo pipefail
export LC_ALL=C

if (($# != 3 && $# != 4)); then
    sed -n '2,25p' "$0" >&2
    exit 2
fi
image=$1 out=$2 part=$3 members=${4:-}

die() {
    echo "run-pstat.sh: $*" >&2
    exit 2
}

mkdir -p "$out" || die "cannot create $out"
mm=$(mmls -a "$image" 2>&1) || die "mmls -a $image failed: $mm"
units=$(sed -nE 's/^Units are in ([0-9]+)-byte sectors.*/\1/p' <<<"$mm")
start=$(awk -v n="$part" '/^[0-9]+:/ { if (++i == n) { print $3 + 0; exit } }' <<<"$mm")
[[ $units =~ ^[0-9]+$ && $start =~ ^[0-9]+$ ]] ||
    die "no allocated partition $part in $image: $mm"
echo "partition $part of $image: sector $start, $units-byte sectors"

pstat -b "$units" -o "$start" "$image" >"$out/pstat.out" 2>"$out/pstat.err"
st=$?
echo "$st" >"$out/pstat.status"
echo "pstat -b $units -o $start: exit $st, $(grep -c '' "$out/pstat.out") lines"

if [[ -n $members ]]; then
    where=()
    IFS=, read -r -a parts <<<"$members"
    for m in "${parts[@]}"; do
        [[ $m =~ ^[1-9][0-9]*$ ]] || die "MEMBERS must be partition numbers, not '$members'"
        where+=(--partition "$m")
    done
    tsk-harness --list-pool-volumes "${where[@]}" "$image" \
        >"$out/pool-volumes.out" 2>"$out/pool-volumes.err"
    st=$?
    echo "$st" >"$out/pool-volumes.status"
    echo "tsk-harness --list-pool-volumes ${where[*]}: exit $st, $(grep -c '' "$out/pool-volumes.out") lines"
    tsk-harness --auto --walk-record "$image" >"$out/walk.out" 2>"$out/walk.err"
    st=$?
    echo "$st" >"$out/walk.status"
    echo "tsk-harness --auto --walk-record: exit $st, $(grep -c '' "$out/walk.out") lines"
fi
exit 0
