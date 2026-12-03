# shellcheck shell=bash
# Gate 3: Strict checks (see GLOSSARY.md, test/vm/README.md "Gate 3: Strict
# checks"): the Guest-side run and the Host-side run of each partition, each
# compared with the same Ground truth.
#
# The Validation VM is reachable only from the host, so on the host the
# validate command collects the VM's results first (test/vm/collect-vm.sh,
# into $RUN_DIR/vm/) and this gate, in the devcontainer, checks and compares
# them. Without that collection (validate.sh run inside the devcontainer),
# every check of this gate fails.

# shellcheck source=../lib/vm_checks.sh
source "$VALIDATE_LIB/vm_checks.sh"
# shellcheck source=../lib/vm_results.sh
source "$VALIDATE_LIB/vm_results.sh"

# The collection's outcome: the VM, the copy of the static guest build, and
# whether each static tool runs in the guest.
gate3_vm() {
    local vm=$RUN_DIR/vm state reason line
    vm_require_collected || return 1
    cat "$RUN_DIR/logs/vm-collect.log" 2>/dev/null
    if [[ -f $vm/vm.txt ]]; then
        while IFS= read -r line; do item_note "VM: $line"; done <"$vm/vm.txt"
    fi
    if [[ -f $vm/host.txt ]]; then
        while IFS= read -r line; do item_note "Host side: $line"; done <"$vm/host.txt"
    fi
    if [[ -f $vm/tools.txt ]]; then
        while IFS= read -r line; do
            case $line in
            OK*) item_note "static guest tool runs in the guest: ${line#OK }" ;;
            *) item_fail "static guest tool doesn't run in the guest: ${line#FAIL }" ;;
            esac
        done <"$vm/tools.txt"
    fi
    IFS=$'\t' read -r state reason <"$vm/status"
    if [[ $state != ok ]]; then
        item_fail "collecting the Validation VM's results failed: $reason (log: logs/vm-collect.log)"
        return 1
    fi
}

# The Test corpus generator's record (test/vm/corpus/): one note listing what
# it made, one per feature it couldn't make on this file system, with the
# reason. The full record is in the check's log.
gate3_corpus_record() {
    local mnt=$1 part=$2 log=$3 rc=$4 kind feature detail made= ok=1
    while IFS=$'\t' read -r kind feature detail; do
        case $kind in
        made) made+=${made:+, }$feature ;;
        not-made) item_note "$mnt ($part): Test corpus: not made here: $feature: $detail" ;;
        failed) item_fail "$mnt ($part): the Test corpus generator failed: $detail"; ok= ;;
        esac
    done <"$log"
    [[ -n $made ]] && item_note "$mnt ($part): Test corpus: made $made"
    if ((rc != 0)) && [[ -n $ok ]]; then
        item_fail "$mnt ($part): step corpus failed (exit $rc): $(tail -n1 "$log")"
        ok=
    fi
    [[ -n $ok ]]
}

# The corpus's XFS formats, checked with xfs_db in the frozen window: one
# note per path with its format, a failure for a path without the format it
# was made for. Nothing for a file system that isn't XFS.
gate3_corpus_formats() {
    local mnt=$1 part=$2 log=$3 rc=$4 line failed=
    while IFS= read -r line; do
        case $line in
        'OK   '*) item_note "$mnt ($part): XFS format: ${line#OK   }" ;;
        'FAIL '*) item_fail "$mnt ($part): XFS format: ${line#FAIL }"; failed=1 ;;
        esac
    done <"$log"
    if ((rc != 0)) && [[ -z $failed ]]; then
        item_fail "$mnt ($part): step corpus-formats failed (exit $rc): $(tail -n1 "$log")"
        failed=1
    fi
    [[ -z $failed ]]
}

# Strict check, Guest side, of one partition: the steps of the Strict check
# sequence, then the comparison of the Guest-side run with Ground truth.
gate3_strict_guest() {
    local part=$1 mnt=$2 dir=$RUN_DIR/vm/strict-guest/$1 name rc secs ok=1
    if [[ ! -f $dir/steps.tsv ]]; then
        item_fail "$mnt ($part) was not checked: the collection of the VM's results stopped before it (see the Validation VM check)"
        return 1
    fi
    echo "== steps of the Strict check sequence (name, exit status, seconds)"
    cat "$dir/steps.tsv"
    while IFS=$'\t' read -r name rc secs; do
        echo "== $name.log"
        cat "$dir/$name.log"
        case $name:$rc in
        corpus:*) gate3_corpus_record "$mnt" "$part" "$dir/$name.log" "$rc" || ok= ;;
        corpus-formats:*) gate3_corpus_formats "$mnt" "$part" "$dir/$name.log" "$rc" || ok= ;;
        *:0) ;;
        run:1) ;; # an incomplete or failed run: the comparison reports it
        capture:1) item_fail "$mnt ($part): Ground truth is incomplete (capture-ground-truth exit 1): $(head -n1 "$dir/$name.log")"; ok= ;;
        *) item_fail "$mnt ($part): step $name failed (exit $rc): $(tail -n1 "$dir/$name.log")"; ok= ;;
        esac
    done <"$dir/steps.tsv"
    local required=(check-mount corpus freeze capture flush corpus-formats run unfreeze)
    vm_is_lvm "$part" && required=(pool-volume "${required[@]}")
    for name in "${required[@]}"; do
        grep -q "^$name"$'\t' "$dir/steps.tsv" && continue
        item_fail "$mnt ($part): step $name did not run"
        ok=
    done
    if [[ -s $dir/pool-volume ]]; then
        item_note "$mnt ($part): read as pool volume $(<"$dir/pool-volume") (-B) of the volume group $LVM_VG, members: partition(s) ${LVM_MEMBERS[$part]} of /dev/$LVM_DISK and of the LVM disk's .vmdk"
    fi
    if [[ ! -s $dir/ground-truth.manifest || ! -s $dir/guest.manifest ]]; then
        item_fail "$mnt ($part): no Manifest to compare (Ground truth or the Guest-side run is missing)"
        return 1
    fi
    gate3_compare "$dir/ground-truth.manifest" "$dir/guest.manifest" strict-guest "$part" \
        "$dir/compare.txt" || ok=
    [[ -n $ok ]]
}

# gate3_compare <ground truth> <run> <check> <partition> <output>: the Strict
# comparison of a run's Manifest with Ground truth, its findings as items.
gate3_compare() {
    echo "== comparison"
    vm_compare "$5" "$3" "$4" --ground-truth "$1" --run "$2" --mode strict
}

# Strict check, Host side, of one partition: the Host-side run on the .vmdk
# in its one-off container (test/vm/host-run.sh), compared with the Ground
# truth of the same frozen window. The Guest side's check reports the steps
# of the sequence they share.
gate3_strict_host() {
    local part=$1 mnt=$2 dir=$RUN_DIR/vm/strict-host/$1 gt=$RUN_DIR/vm/strict-guest/$1/ground-truth.manifest
    local ok=1
    if [[ ! -f $dir/steps.tsv ]]; then
        item_fail "$mnt ($part) was not checked on the Host side: the Strict check sequence stopped before the Host-side run (see the Guest side check)"
        return 1
    fi
    vm_host_run "$dir" "$mnt ($part)" || return 1
    if [[ ! -s $gt || ! -s $dir/host.manifest ]]; then
        item_fail "$mnt ($part): no Manifest to compare (Ground truth or the Host-side run is missing)"
        return 1
    fi
    gate3_compare "$gt" "$dir/host.manifest" strict-host "$part" "$dir/compare.txt" || ok=
    [[ -n $ok ]]
}

# TskAuto walk check of one side of an LVM volume's Strict check (#68): the
# harness's TskAuto walk of the whole LVM disk (tsk-harness --auto; the
# Guest side on /dev/sdb, the Host side on the LVM disk's .vmdk in a one-off
# container), for the volume's pool volume, run in the same frozen window
# and compared with the same Ground truth. Check name in the Known failure
# list: auto-<side>. TskAuto's errors for the volumes it cannot walk are in
# the log.
gate3_auto() {
    local side=$1 part=$2 mnt=$3 gt=$RUN_DIR/vm/strict-guest/$2/ground-truth.manifest
    local dir=$RUN_DIR/vm/strict-$1/$2/auto name rc secs
    if [[ ! -f $dir/steps.tsv ]]; then
        item_fail "$mnt ($part) was not walked with TskAuto on the $side side: the Strict check sequence stopped before it (see the Strict check, Guest side)"
        return 1
    fi
    if [[ $side == host ]]; then
        vm_host_run "$dir" "$mnt ($part), TskAuto walk" || return 1
    else
        if ! IFS=$'\t' read -r name rc secs < <(grep "^run"$'\t' "$dir/steps.tsv"); then
            item_fail "$mnt ($part): the TskAuto walk did not run in the guest (see the Strict check, Guest side)"
            return 1
        fi
        echo "== run (exit status $rc, ${secs}s)"
        cat "$dir/run.log"
        if ((rc != 0 && rc != 1)); then
            item_fail "$mnt ($part): the TskAuto walk failed (exit $rc): $(tail -n1 "$dir/run.log")"
            return 1
        fi
    fi
    if [[ ! -s $gt || ! -s $dir/$side.manifest ]]; then
        item_fail "$mnt ($part): no Manifest to compare (Ground truth or the TskAuto walk is missing)"
        return 1
    fi
    gate3_compare "$gt" "$dir/$side.manifest" "auto-$side" "$part" "$dir/compare.txt"
}

# CLI tool check of one tool on one side of a partition's Strict check
# (test/vm/README.md, "Gate 3: CLI tool checks"): the tool's output, run in
# the same frozen window as the harness, compared with Ground truth by
# check-tool. Check name in the Known failure list: <tool>-<side>.
gate3_tool() {
    local tool=$1 side=$2 part=$3 mnt=$4 gt=$RUN_DIR/vm/strict-guest/$3
    local dir=$RUN_DIR/vm/strict-$2/$3 step=run-tools name rc secs line f
    local override=()
    [[ $side == host ]] && step=host-tools
    # The tool steps' exit statuses (collect-vm.sh): capture-tools and
    # run-tools in the guest's tool-steps/, host-tools in the host's.
    if ! IFS=$'\t' read -r name rc secs < <(grep "^capture-tools"$'\t' "$gt/tool-steps/steps.tsv" 2>/dev/null); then
        item_fail "$mnt ($part): the tool checks' Ground truth was not captured: the Strict check sequence stopped before it (see the Strict check, Guest side)"
        return 1
    fi
    if [[ $rc != 0 ]]; then
        item_fail "$mnt ($part): capturing the tool checks' Ground truth failed (capture-tools, exit $rc): $(tail -n1 "$gt/tool-steps/capture-tools.log")"
        return 1
    fi
    # The walk checks' Ground truth (capture-walks, after the cache flush).
    if [[ " ${WALK_TOOL_CHECKS[*]} " == *" $tool "* ]]; then
        if ! IFS=$'\t' read -r name rc secs < <(grep "^capture-walks"$'\t' "$gt/tool-steps/steps.tsv" 2>/dev/null); then
            item_fail "$mnt ($part): the walk checks' Ground truth was not captured: the Strict check sequence stopped before it (see the Strict check, Guest side)"
            return 1
        fi
        echo "== capture-walks (exit status $rc, ${secs}s)"
        cat "$gt/tool-steps/capture-walks.log"
        if [[ $rc != 0 ]]; then
            item_fail "$mnt ($part): capturing the walk checks' Ground truth failed (capture-walks, exit $rc): $(tail -n1 "$gt/tool-steps/capture-walks.log")"
            return 1
        fi
    fi
    if ! IFS=$'\t' read -r name rc secs < <(grep "^$step"$'\t' "$dir/tool-steps/steps.tsv" 2>/dev/null); then
        item_fail "$mnt ($part): the CLI tools did not run on the $side side (step $step; see the Strict check of this side)"
        return 1
    fi
    echo "== $step (exit status $rc, ${secs}s)"
    cat "$dir/tool-steps/$step.log"
    if [[ $side == host ]]; then
        while IFS= read -r line; do
            item_fail "one-off container: ${line#WRITABLE: } is writable; it must be mounted read-only"
        done < <(grep '^WRITABLE: ' "$dir/tool-steps/$step.log")
    fi
    if [[ $rc != 0 ]]; then
        item_fail "$mnt ($part): the $side side's tool run failed (step $step, exit $rc): $(tail -n1 "$dir/tool-steps/$step.log")"
        return 1
    fi
    if [[ $tool == fsstat && -f $gt/summary-override ]]; then
        override=(--override "$(<"$gt/summary-override")")
    elif [[ -f $gt/override-$tool ]]; then
        override=(--override "$(<"$gt/override-$tool")")
    fi
    echo "== $tool: exit statuses and standard error"
    for f in "$dir/tools/$tool"*.status "$dir/tools/$tool"/*.status; do
        [[ -f $f ]] || continue
        printf '%s: exit %s %s\n' "${f#"$dir/tools/"}" "$(<"$f")" "$(head -n1 "${f%.status}.err")"
    done
    echo "== comparison"
    if ! make -s -j"$JOBS" -f test/vm/manifest/manifest.mk build/vm-tools/check-tool; then
        item_fail "could not build check-tool; see the log"
        return 1
    fi
    build/vm-tools/check-tool "$tool" --ground-truth-dir "$gt" --run-dir "$dir/tools" \
        --known-failures "$KNOWN_FAILURES" --check "$tool-$side" --partition "$part" \
        --items "$VALIDATE_ITEMS" "${override[@]}" | tee "$dir/$tool-compare.txt"
    rc=${PIPESTATUS[0]}
    vm_known_failure_notes "$dir/$tool-compare.txt"
    ((rc == 0))
}

# The pool volume list check (#66) of one side: pstat's output for the
# volume group's first physical volume (collect-vm.sh pstat_check,
# run-pstat.sh) against the metadata the guest's LVM tools wrote
# (vgcfgbackup): the volume group's identifier, then every volume's
# identifier and name in the metadata's order (lib/pstat_check.py).
gate3_pstat() {
    local side=$1 gdir=$RUN_DIR/vm/pstat/guest dir=$RUN_DIR/vm/pstat/$1 name rc secs line ok=1
    local what="$LVM_VG, partition $LVM_PSTAT_MEMBER of /dev/$LVM_DISK"
    vm_require_collected || return 1
    if [[ ! -s $gdir/steps.tsv || ! -s $dir/steps.tsv ]]; then
        item_fail "$what: not checked: the collection of the VM's results stopped before it (see the Validation VM check)"
        return 1
    fi
    IFS=$'\t' read -r name rc secs <"$gdir/steps.tsv"
    echo "== Ground truth and the Guest side: step $name (exit status $rc, ${secs}s)"
    cat "$gdir/pstat.log"
    if [[ ! -s $gdir/vgcfgbackup.txt ]]; then
        item_fail "$what: no Ground truth: the guest's step failed (exit $rc): $(tail -n1 "$gdir/pstat.log")"
        return 1
    fi
    if [[ $side == host ]]; then
        what="$LVM_VG, partition $LVM_PSTAT_MEMBER of the LVM disk's .vmdk"
        vm_host_run "$dir" "$what" || return 1
    elif [[ $rc != 0 ]]; then
        item_fail "$what: the guest's step failed (exit $rc): $(tail -n1 "$gdir/pstat.log")"
        return 1
    fi
    if [[ ! -f $dir/pstat.out || ! -f $dir/pstat.status ]]; then
        item_fail "$what: pstat did not run (see the log)"
        return 1
    fi
    echo "== pstat (exit status $(<"$dir/pstat.status"))"
    cat "$dir/pstat.out" "$dir/pstat.err" 2>/dev/null
    if [[ $(<"$dir/pstat.status") != 0 ]]; then
        item_fail "$what: pstat failed (exit $(<"$dir/pstat.status")): $(head -n1 "$dir/pstat.err")"
        ok=
    fi
    if [[ -s $dir/pstat.err && $(<"$dir/pstat.status") == 0 ]]; then
        item_warn "$what: pstat wrote to standard error: $(head -n1 "$dir/pstat.err")"
    fi
    echo "== comparison with vgcfgbackup"
    while IFS= read -r line; do
        echo "$line"
        case $line in
        'OK   '*) item_note "$what: ${line#OK   }" ;;
        'FAIL '*) item_fail "$what: ${line#FAIL }"; ok= ;;
        *) item_fail "$what: pstat_check.py: $line"; ok= ;;
        esac
    done < <("$VALIDATE_LIB/pstat_check.py" compare "$gdir/vgcfgbackup.txt" "$dir/pstat.out" 2>&1)
    [[ -n $ok ]]
}

# The pool volume flags check (#70) of one side: the harness's volume list
# of the pool of all the volume group's physical volumes (collect-vm.sh
# pstat_check, run-pstat.sh, tsk-harness --list-pool-volumes) against the
# metadata the guest's LVM tools wrote (vgcfgbackup): every volume in the
# metadata's order with its -B number, hidden exactly when LVM doesn't show
# it, and not openable exactly when a segment is of a type other than
# striped or linear (lib/pstat_check.py compare-volumes).
gate3_pool_volumes() {
    local side=$1 gdir=$RUN_DIR/vm/pstat/guest dir=$RUN_DIR/vm/pstat/$1 name rc secs line ok=1
    local what="$LVM_VG, partitions $LVM_POOL_MEMBERS of /dev/$LVM_DISK"
    vm_require_collected || return 1
    if [[ ! -s $gdir/steps.tsv || ! -s $dir/steps.tsv ]]; then
        item_fail "$what: not checked: the collection of the VM's results stopped before it (see the Validation VM check)"
        return 1
    fi
    IFS=$'\t' read -r name rc secs <"$gdir/steps.tsv"
    echo "== Ground truth and the Guest side: step $name (exit status $rc, ${secs}s)"
    cat "$gdir/pstat.log"
    if [[ ! -s $gdir/vgcfgbackup.txt ]]; then
        item_fail "$what: no Ground truth: the guest's step failed (exit $rc): $(tail -n1 "$gdir/pstat.log")"
        return 1
    fi
    if [[ $side == host ]]; then
        what="$LVM_VG, partitions $LVM_POOL_MEMBERS of the LVM disk's .vmdk"
        vm_host_run "$dir" "$what" || return 1
    elif [[ $rc != 0 ]]; then
        item_fail "$what: the guest's step failed (exit $rc): $(tail -n1 "$gdir/pstat.log")"
        return 1
    fi
    if [[ ! -f $dir/pool-volumes.out || ! -f $dir/pool-volumes.status ]]; then
        item_fail "$what: the harness did not list the volumes (see the log)"
        return 1
    fi
    echo "== tsk-harness --list-pool-volumes (exit status $(<"$dir/pool-volumes.status"))"
    cat "$dir/pool-volumes.out" "$dir/pool-volumes.err" 2>/dev/null
    if [[ $(<"$dir/pool-volumes.status") != 0 ]]; then
        item_fail "$what: the harness failed (exit $(<"$dir/pool-volumes.status")): $(tail -n1 "$dir/pool-volumes.err")"
        ok=
    fi
    echo "== comparison with vgcfgbackup"
    while IFS= read -r line; do
        echo "$line"
        case $line in
        'OK   '*) item_note "$what: ${line#OK   }" ;;
        'FAIL '*) item_fail "$what: ${line#FAIL }"; ok= ;;
        *) item_fail "$what: pstat_check.py: $line"; ok= ;;
        esac
    done < <("$VALIDATE_LIB/pstat_check.py" compare-volumes "$gdir/vgcfgbackup.txt" "$dir/pool-volumes.out" 2>&1)
    [[ -n $ok ]]
}

# The VM cross-check of the LVM Fixture images (#65): what the guest's real
# LVM tools saw on each fixture (collect-vm.sh, tsk-validate.sh lvm-fixture)
# against the generator's record: every volume listed with its size, every
# visible openable volume activated with the recorded content hash.
gate3_lvm_fixtures() {
    local dir=$RUN_DIR/vm/lvm-fixtures src name rc secs line ok=1 rec
    local committed=$PWD/test/vm/fixtures/lvm
    vm_require_collected || return 1
    if [[ ! -f $dir/steps.tsv ]]; then
        item_fail "the LVM Fixture images were not checked: the collection of the VM's results stopped before them"
        return 1
    fi
    src=$(<"$dir/source")
    if [[ $src != "$committed" ]]; then
        item_warn "test hook: the Fixture images came from $src (TSK_VALIDATE_LVM_FIXTURES), not $committed"
    fi
    echo "== steps (fixture, exit status, seconds)"
    cat "$dir/steps.tsv"
    if grep -q '^copy'$'\t' "$dir/steps.tsv"; then
        item_fail "could not copy the Fixture images to the guest: $(tail -n1 "$dir/copy.log")"
        return 1
    fi
    for rec in "$src"/*.volumes; do
        name=$(basename "$rec" .volumes)
        if ! IFS=$'\t' read -r _ rc secs < <(grep "^$name"$'\t' "$dir/steps.tsv"); then
            item_fail "$name: not checked in the guest"
            ok=
            continue
        fi
        echo "== $name (exit status $rc, ${secs}s)"
        cat "$dir/$name.txt" "$dir/$name.err"
        while IFS=$'\t' read -r _ line; do
            item_warn "$name: LVM said: $line"
        done < <(grep '^warning'$'\t' "$dir/$name.txt")
        if ((rc != 0)); then
            item_fail "$name: the guest's step failed (exit $rc): $(tail -n1 "$dir/$name.err")"
            ok=
            [[ -s $dir/$name.txt ]] || continue
        fi
        echo "== comparison with $rec"
        while IFS= read -r line; do
            echo "$line"
            case $line in
            'OK   '*) item_note "${line#OK   }" ;;
            'FAIL '*) item_fail "${line#FAIL }"; ok= ;;
            esac
        done < <(test/vm/fixtures/lvm/lvm-fixtures.py vm-compare "$name" "$dir/$name.txt" --record "$rec" 2>&1)
    done
    [[ -n $ok ]]
}

gate_3() {
    gate_begin 3 "Strict checks"
    run_check vm "Validation VM and the static guest tools" gate3_vm
    local entry part mnt
    for entry in "${STRICT_PARTITIONS[@]}"; do
        read -r part mnt <<<"$entry"
        run_check "strict-guest-$part" "Strict check, Guest side: $mnt ($part)" \
            gate3_strict_guest "$part" "$mnt"
        run_check "strict-host-$part" "Strict check, Host side: $mnt ($part), .vmdk" \
            gate3_strict_host "$part" "$mnt"
        vm_auto_checks "$part" || continue
        run_check "auto-guest-$part" "TskAuto walk, Guest side: $mnt ($part), whole /dev/$LVM_DISK" \
            gate3_auto guest "$part" "$mnt"
        run_check "auto-host-$part" "TskAuto walk, Host side: $mnt ($part), whole LVM disk .vmdk" \
            gate3_auto host "$part" "$mnt"
    done
    local tool side
    for entry in "${STRICT_PARTITIONS[@]}"; do
        read -r part mnt <<<"$entry"
        vm_tool_checks "$part" || continue
        for side in guest host; do
            for tool in "${TOOL_CHECKS[@]}"; do
                run_check "$tool-$side-$part" \
                    "CLI tool check, ${side^} side: $tool, $mnt ($part)$([[ $side == host ]] && echo ', .vmdk')" \
                    gate3_tool "$tool" "$side" "$part" "$mnt"
            done
        done
    done
    run_check pstat-guest "Pool volume list, Guest side: pstat, $LVM_VG (partition $LVM_PSTAT_MEMBER of /dev/$LVM_DISK)" \
        gate3_pstat guest
    run_check pstat-host "Pool volume list, Host side: pstat, $LVM_VG (partition $LVM_PSTAT_MEMBER of the LVM disk's .vmdk)" \
        gate3_pstat host
    run_check pool-volumes-guest "Pool volume flags, Guest side: $LVM_VG (partitions $LVM_POOL_MEMBERS of /dev/$LVM_DISK)" \
        gate3_pool_volumes guest
    run_check pool-volumes-host "Pool volume flags, Host side: $LVM_VG (partitions $LVM_POOL_MEMBERS of the LVM disk's .vmdk)" \
        gate3_pool_volumes host
    run_check lvm-fixtures "LVM fixture images in real LVM (Validation VM)" gate3_lvm_fixtures
    gate_end
}
