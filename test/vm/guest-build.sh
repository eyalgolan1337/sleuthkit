#!/usr/bin/env bash
# The static guest build (test/vm/README.md, "The static guest build"): the
# library, fls, icat, fsstat, istat, ils, ifind, blkls, the harness, Ground
# truth capture, the Test corpus generator and check-tool (which plans the
# walk checks' questions), fully statically linked so that they run in the
# Validation VM, whose glibc (AlmaLinux 9: 2.34) is older than the
# devcontainer's. Run in the devcontainer, from anywhere:
#
#   test/vm/guest-build.sh            # incremental
#   test/vm/guest-build.sh --fresh    # start over: new copy, bootstrap, configure
#
# It works on a copy of the working tree (tracked files and untracked files
# that .gitignore doesn't exclude) in build/guest-static/src, configured
# static-only and without the optional image-format libraries. The binaries
# end up in build/guest-static/bin. Exit status 0 if all of them were built
# and are statically linked.
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
OUT=$REPO/build/guest-static
SRC=$OUT/src
BIN=$OUT/bin
JOBS=${JOBS:-$(nproc)}
# The same flags as the devcontainer build (.devcontainer/build-compile-db.sh):
# without -fno-strict-aliasing, GCC 16.1 breaks file system autodetection.
BUILD_FLAGS="-g -O2 -fno-strict-aliasing"
TOOLS=(fls icat fsstat istat ils ifind blkls)

case ${1:-} in
--fresh) rm -rf "$OUT" ;;
'') ;;
*)
    sed -n '2,16p' "$0" >&2
    exit 2
    ;;
esac

# A failed build must not leave the previous binaries for the guest to run.
rm -rf "$BIN"
echo "== copy of the working tree"
python3 "$REPO/test/vm/lib/sync_tree.py" "$REPO" "$SRC"
cd "$SRC"

if [[ ! -f config.status ]]; then
    echo "== bootstrap and configure (static only, no image-format libraries)"
    ./bootstrap
    ./configure --disable-shared --enable-static --disable-java \
        --without-afflib --without-libewf --without-libvhdi --without-libvmdk \
        --without-libbfio --without-libvslvm \
        CFLAGS="$BUILD_FLAGS" CXXFLAGS="$BUILD_FLAGS"
fi

echo "== library and tools"
make -j"$JOBS" -C tsk
# -all-static: libtool links everything statically, glibc and libstdc++
# included, not only the libtool libraries (the tools' own LDFLAGS = -static).
make -j"$JOBS" -C tools/fstools LDFLAGS=-all-static "${TOOLS[@]}"
# mmls: run-tools.sh finds the LVM volumes' physical volumes (partitions of
# /dev/sdb) with it (#65).
make -j"$JOBS" -C tools/vstools LDFLAGS=-all-static mmls
# pstat: the pool volume list check (#66).
make -j"$JOBS" -C tools/pooltools LDFLAGS=-all-static pstat

echo "== harness and Ground truth capture"
make -j"$JOBS" -f test/vm/manifest/manifest.mk BUILD_DIR="$OUT/vm-tools" \
    harness-static capture-static corpus-static check-tool-static

mkdir -p "$BIN"
bad=0
for f in "${TOOLS[@]/#/tools/fstools/}" tools/vstools/mmls tools/pooltools/pstat \
    "$OUT/vm-tools/static/tsk-harness" \
    "$OUT/vm-tools/static/capture-ground-truth" "$OUT/vm-tools/static/tsk-corpus" \
    "$OUT/vm-tools/static/check-tool"; do
    # Stripped: the guest copy is sent over SSH on every run.
    strip --strip-debug -o "$BIN/${f##*/}" "$f"
    desc=$(file -b "$BIN/${f##*/}")
    if [[ $desc != *'statically linked'* ]]; then
        echo "error: ${f##*/} is not statically linked: $desc" >&2
        bad=1
    fi
done
ls -l "$BIN"
exit "$bad"
