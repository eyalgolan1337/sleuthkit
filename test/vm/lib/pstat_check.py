#!/usr/bin/env python3
"""The pool volume list check (test/vm/README.md, "Gate 3: pool volume list"; #66).

    pstat_check.py compare VGCFGBACKUP PSTAT-OUT   # exit 1 if they differ
    pstat_check.py compare-volumes VGCFGBACKUP LIST  # the pool volume flags check (#70)
    pstat_check.py compare-walk VGCFGBACKUP LV-TYPES RECORD [--pool-offset BYTES]
                                                     # the TskAuto walk record check (#78)
    pstat_check.py self-test

Compares what pstat printed for a physical volume of an LVM volume group
(test/vm/toolcheck/run-pstat.sh) with Ground truth: the volume group's
metadata as the guest's own LVM tools write it (vgcfgbackup). pstat must
print the volume group's identifier, then every logical volume's identifier
and name, hidden ones included, in the metadata's order, in the upstream
layout and with no other line:

    POOL CONTAINER INFORMATION
    --------------------------------------------

    Volume group <id>
    ==============================================
    Type: LVM
    |
    +-> Volume <id>
    |   ===========================================
    |   Name: <name>

`compare-volumes` compares the volume list of the pool of all the volume
group's physical volumes (tsk-harness --list-pool-volumes: a header line,
then per volume its -B number, name, visible|hidden, openable|not-openable,
tab-separated) with what the metadata says each volume must be (#6's
brief): hidden when its status has no VISIBLE, not openable when it has no
segment or a segment of a type other than striped or linear (every physical
volume is a member).

`compare-walk` compares the record of a whole TskAuto walk (tsk-harness
--auto --walk-record) with the metadata and blkid's type of each visible
volume (LV-TYPES: "<name>\t<type>" lines, "-" for no type, "?" if blkid
could not read the volume): every visible volume
offered under its name, and walked as its type with no error when it is
openable and holds a file system libtsk detects (XFS, ext2/3/4), otherwise
not walked with exactly one error; hidden volumes neither offered, walked
nor reported; exactly one pool (at BYTES, with --pool-offset), and no
error outside its volumes.

All print one line per finding: "OK   <text>" or "FAIL <text>".
"""

import re
import sys


class Malformed(Exception):
    pass


def read_metadata(text):
    """(volume group name, its id, [logical volume, ...] in the metadata's
    order) from the text vgcfgbackup wrote, each logical volume a dict with
    its 'name', 'id', 'status' (the flags) and 'types' (of its segments, in
    order). Sections open with "name {" and close with "}", logical volumes
    are the sections directly inside logical_volumes, which is inside the
    volume group's, and their segments the sections inside them."""
    path = []
    vg_name = vg_id = None
    lvs = []
    for raw in text.splitlines():
        line = re.sub(r'#.*', '', raw).strip()
        if not line:
            continue
        m = re.fullmatch(r'(\S+)\s*\{', line)
        if m:
            path.append(m.group(1))
            if len(path) == 1 and vg_name is None:
                vg_name = path[0]
            elif len(path) == 3 and path[1] == 'logical_volumes':
                lvs.append({'name': path[2], 'id': None, 'status': None, 'types': []})
            continue
        if line == '}':
            if not path:
                raise Malformed('a "}" with no open section')
            path.pop()
            continue
        in_lv = len(path) >= 3 and path[1] == 'logical_volumes'
        m = re.fullmatch(r'(\w+)\s*=\s*(.*)', line)
        if not m:
            continue
        key, value = m.groups()
        if key == 'id':
            m = re.fullmatch(r'"([^"]*)"', value)
            if not m:
                continue
            if len(path) == 1 and vg_id is None:
                vg_id = m.group(1)
            elif len(path) == 3 and in_lv:
                lvs[-1]['id'] = m.group(1)
        elif key == 'status' and len(path) == 3 and in_lv:
            if not re.fullmatch(r'\[\s*("[^"]*"\s*(,\s*"[^"]*"\s*)*)?\]', value):
                raise Malformed('logical volume %s: status %s is not one list' % (path[2], value))
            lvs[-1]['status'] = re.findall(r'"([^"]*)"', value)
        elif key == 'type' and len(path) == 4 and in_lv:
            m = re.fullmatch(r'"([^"]*)"', value)
            if not m:
                raise Malformed('logical volume %s: segment type %s' % (path[2], value))
            lvs[-1]['types'].append(m.group(1))
    if path:
        raise Malformed('section %s is not closed' % path[-1])
    if vg_name is None or vg_id is None:
        raise Malformed('no volume group with an id')
    for lv in lvs:
        if lv['id'] is None:
            raise Malformed('logical volume %s has no id' % lv['name'])
    return vg_name, vg_id, lvs


def read_vgcfgbackup(text):
    """(volume group name, its id, [(logical volume id, name), ...] in the
    metadata's order) from the text vgcfgbackup wrote."""
    vg_name, vg_id, lvs = read_metadata(text)
    return vg_name, vg_id, [(lv['id'], lv['name']) for lv in lvs]


HEAD = ['POOL CONTAINER INFORMATION', '-' * 44, '']
VG_RULE = '=' * 46
LV_RULE = '|   ' + '=' * 43


def read_pstat(text):
    """(volume group id, [(volume id, name), ...]) from pstat's output for an
    LVM pool. Raises Malformed, naming the line, for anything else."""
    lines = text.split('\n')
    if lines and lines[-1] == '':
        lines.pop()
    pos = 0

    def take(what, want=None, prefix=None):
        nonlocal pos
        if pos >= len(lines):
            raise Malformed('the output ends at line %d, where %s is expected' % (pos + 1, what))
        line = lines[pos]
        pos += 1
        if want is not None and line != want:
            raise Malformed('line %d is %r, not %s' % (pos, line, what))
        if prefix is not None:
            if not line.startswith(prefix) or len(line) == len(prefix):
                raise Malformed('line %d is %r, not %s' % (pos, line, what))
            return line[len(prefix):]
        return line

    for i, want in enumerate(HEAD):
        take('the heading (line %d)' % (i + 1), want=want)
    vg_id = take('"Volume group <id>"', prefix='Volume group ')
    take('the rule under the volume group', want=VG_RULE)
    take('"Type: LVM"', want='Type: LVM')
    lvs = []
    while pos < len(lines):
        take('"|"', want='|')
        ident = take('"+-> Volume <id>"', prefix='+-> Volume ')
        take('the rule under the volume', want=LV_RULE)
        lvs.append((ident, take('"|   Name: <name>"', prefix='|   Name: ')))
    return vg_id, lvs


def compare(backup_text, pstat_text):
    """The findings, as (ok, text)."""
    try:
        vg_name, vg_id, want = read_vgcfgbackup(backup_text)
    except Malformed as e:
        return [(False, 'Ground truth (vgcfgbackup) is malformed: %s' % e)]
    try:
        got_vg, got = read_pstat(pstat_text)
    except Malformed as e:
        return [(False, 'pstat: %s' % e)]
    out = []
    if got_vg == vg_id:
        out.append((True, 'volume group %s: identifier %s' % (vg_name, vg_id)))
    else:
        out.append((False, 'volume group %s: identifier %s by LVM, %s by pstat' % (vg_name, vg_id, got_vg)))
    for i in range(max(len(want), len(got))):
        n = i + 1
        if i >= len(got):
            out.append((False, 'volume %d: %s (%s) by LVM, not listed by pstat' % (n, want[i][1], want[i][0])))
        elif i >= len(want):
            out.append((False, 'volume %d: %s (%s) by pstat, not in LVM\'s metadata' % (n, got[i][1], got[i][0])))
        elif want[i] != got[i]:
            out.append((False, 'volume %d: %s (%s) by LVM, %s (%s) by pstat'
                        % (n, want[i][1], want[i][0], got[i][1], got[i][0])))
        else:
            out.append((True, 'volume %d (-B %d): %s, identifier %s' % (n, n, got[i][1], got[i][0])))
    return out


# --- The pool volume flags check (#70) ----------------------------------------

LIST_HEADER = '#tsk-pool-volumes v1'
MAPPED_TYPES = ('striped', 'linear')


def expected_flags(lv):
    """(visible|hidden, openable|not-openable) the metadata gives a volume:
    hidden without VISIBLE in its status, not openable without segments or
    with one of a type other than striped or linear."""
    if lv['status'] is None:
        raise Malformed('logical volume %s has no status' % lv['name'])
    visible = 'visible' if 'VISIBLE' in lv['status'] else 'hidden'
    mapped = bool(lv['types']) and all(t in MAPPED_TYPES for t in lv['types'])
    return visible, 'openable' if mapped else 'not-openable'


def read_list(text):
    """[(-B number, name, visible|hidden, openable|not-openable), ...] from
    tsk-harness --list-pool-volumes. Raises Malformed, naming the line."""
    lines = text.split('\n')
    if lines and lines[-1] == '':
        lines.pop()
    if not lines or lines[0] != LIST_HEADER:
        bad = next((l for l in lines if l.startswith('!error')), None)
        if bad is not None:
            raise Malformed('the harness could not list the volumes: %s' % bad.replace('\t', ' '))
        raise Malformed('line 1 is %r, not %r' % (lines[0] if lines else '', LIST_HEADER))
    out = []
    for n, line in enumerate(lines[1:], 2):
        f = line.split('\t')
        if (len(f) != 4 or not re.fullmatch(r'[1-9][0-9]*', f[0]) or
                f[2] not in ('visible', 'hidden') or f[3] not in ('openable', 'not-openable')):
            raise Malformed('line %d is %r, not "<-B>\\t<name>\\tvisible|hidden\\topenable|not-openable"' % (n, line))
        out.append((int(f[0]), f[1], f[2], f[3]))
    return out


def compare_volumes(backup_text, list_text):
    """The findings, as (ok, text)."""
    try:
        vg_name, _, lvs = read_metadata(backup_text)
        want = [(i + 1, lv['name']) + expected_flags(lv) for i, lv in enumerate(lvs)]
    except Malformed as e:
        return [(False, 'Ground truth (vgcfgbackup) is malformed: %s' % e)]
    try:
        got = read_list(list_text)
    except Malformed as e:
        return [(False, 'the volume list: %s' % e)]

    def show(v):
        return '%s, %s, %s' % (v[1], v[2], v[3])

    out = []
    for i in range(max(len(want), len(got))):
        n = i + 1
        if i >= len(got):
            out.append((False, 'volume %d: %s by LVM, not listed by libtsk' % (n, show(want[i]))))
        elif i >= len(want):
            out.append((False, 'volume %d: %s by libtsk, not in LVM\'s metadata' % (n, show(got[i]))))
        elif want[i] != got[i]:
            out.append((False, 'volume %d: %s by LVM\'s metadata, %s (-B %d) by libtsk'
                        % (n, show(want[i]), show(got[i]), got[i][0])))
        else:
            out.append((True, 'volume %d (-B %d): %s' % (n, n, show(got[i]))))
    return out


# --- The TskAuto walk record check (#78) -------------------------------------

WALK_HEADER = '#tsk-auto-walk v1'
# blkid TYPEs of the file systems TskAuto must walk on an openable volume:
# those libtsk autodetects (swap, for one, it doesn't).
WALKED_TYPES = ('xfs', 'ext2', 'ext3', 'ext4')


def read_types(text):
    """{volume name: blkid TYPE or '-'} from the guest's lv-types.txt: one
    "<name>\t<type>" line per visible volume."""
    out = {}
    for n, line in enumerate(text.splitlines(), 1):
        f = line.split('\t')
        if len(f) != 2 or not f[0] or not f[1]:
            raise Malformed('lv-types line %d is %r, not "<volume>\\t<type>"' % (n, line))
        out[f[0]] = f[1]
    return out


def read_walk(text):
    """(pool lines, [(-B, name, visible|hidden)] offered in order, {-B: [fs
    type]}, {-B: [error text]}, [fs type outside volumes], [error text
    outside volumes]) from tsk-harness --auto --walk-record. Raises
    Malformed, naming the line."""
    lines = text.split('\n')
    if lines and lines[-1] == '':
        lines.pop()
    if not lines or lines[0] != WALK_HEADER:
        bad = next((l for l in lines if l.startswith('!error')), None)
        if bad is not None:
            raise Malformed('the harness wrote no walk record: %s' % bad.replace('\t', ' '))
        raise Malformed('line 1 is %r, not %r' % (lines[0] if lines else '', WALK_HEADER))
    pools, offered, fss, errors, fs_out, err_out = [], [], {}, {}, [], []
    shapes = {'pool': 2, 'volume': 4, 'fs': 3, 'error': 3}
    for n, line in enumerate(lines[1:], 2):
        f = line.split('\t')
        if f[0] not in shapes or len(f) != shapes[f[0]] or '' in f:
            raise Malformed('line %d is %r, not a walk record line' % (n, line))
        if f[0] == 'pool':
            pools.append(f[1])
            continue
        if f[1] != '-' and not re.fullmatch(r'[1-9][0-9]*', f[1]):
            raise Malformed('line %d: %r is not a -B number' % (n, f[1]))
        if f[0] == 'volume':
            if f[1] == '-' or f[3] not in ('visible', 'hidden'):
                raise Malformed('line %d is %r, not "volume\\t<-B>\\t<name>\\tvisible|hidden"' % (n, line))
            offered.append((int(f[1]), f[2], f[3]))
        elif f[1] == '-':
            (fs_out if f[0] == 'fs' else err_out).append(f[2])
        else:
            (fss if f[0] == 'fs' else errors).setdefault(int(f[1]), []).append(f[2])
    return pools, offered, fss, errors, fs_out, err_out


def compare_walk(backup_text, types_text, record_text, pool_offset=None):
    """The findings, as (ok, text): the record of a whole TskAuto walk
    against the volume group's metadata and blkid's type of each visible
    volume. Every visible volume must be offered to the walk under its
    name; if it is openable and holds a file system libtsk detects, walked
    once as that type with no error, otherwise not walked with exactly one
    error. A hidden volume is neither offered nor walked nor has an error.
    The walk opens exactly one pool (at byte pool_offset, if given: 0 for a
    physical volume on the whole disk), and registers no error outside its
    volumes. A visible openable volume blkid could not read ("?") makes
    Ground truth incomplete."""
    try:
        _, _, lvs = read_metadata(backup_text)
        types = read_types(types_text)
        want = []
        for i, lv in enumerate(lvs):
            visible, openable = expected_flags(lv)
            if visible == 'visible' and lv['name'] not in types:
                raise Malformed('no blkid type for the visible volume %s' % lv['name'])
            fstype = types.get(lv['name'], '-')
            if visible == 'visible' and openable == 'openable' and fstype == '?':
                return [(False, 'Ground truth (vgcfgbackup, lv-types) is incomplete: '
                         'blkid could not read the openable volume %s' % lv['name'])]
            want.append((i + 1, lv['name'], visible, openable, fstype))
    except Malformed as e:
        return [(False, 'Ground truth (vgcfgbackup, lv-types) is malformed: %s' % e)]
    try:
        pools, offered, fss, errors, fs_out, err_out = read_walk(record_text)
    except Malformed as e:
        return [(False, 'the walk record: %s' % e)]

    out = []
    if len(pools) == 1 and pool_offset is not None and pools[0] != pool_offset:
        out.append((False, 'the walk opened its pool at byte %s, not at byte %s' % (pools[0], pool_offset)))
    elif len(pools) == 1:
        out.append((True, 'the walk opened one pool, at byte %s' % pools[0]))
    else:
        out.append((False, 'the walk opened %s' % ('no pool' if not pools else '%d pools' % len(pools))))
    by_block = {}
    for block, name, shown in offered:
        by_block.setdefault(block, []).append((name, shown))

    def errs(b):
        e = errors.get(b, [])
        return '%d error%s%s' % (len(e), '' if len(e) == 1 else 's', (': ' + '; '.join(e)) if e else '')

    for block, name, visible, openable, fstype in want:
        what = 'volume %d (-B %d): %s' % (block, block, name)
        got = by_block.pop(block, [])
        walked, e = fss.get(block, []), errors.get(block, [])
        if visible == 'hidden':
            if got or walked or e:
                out.append((False, '%s: hidden, but %s' % (what, ', '.join(
                    x for x in ['offered to the walk' if got else '',
                                'walked as %s' % '/'.join(walked) if walked else '',
                                errs(block) if e else ''] if x))))
            else:
                out.append((True, '%s: hidden, not offered' % what))
            continue
        if not got:
            out.append((False, '%s: visible, but not offered to the walk' % what))
            continue
        if len(got) > 1:
            out.append((False, '%s: offered %d times' % (what, len(got))))
            continue
        if got[0] != (name, 'visible'):
            out.append((False, '%s: offered as %s, %s' % (what, got[0][0], got[0][1])))
            continue
        if openable == 'openable' and fstype in WALKED_TYPES:
            if walked == [fstype] and not e:
                out.append((True, '%s: walked as %s' % (what, fstype)))
            elif not walked:
                out.append((False, '%s: not walked (%s), but it is openable and blkid says %s'
                            % (what, errs(block), fstype)))
            elif len(walked) == 1 and not e:
                out.append((False, '%s: walked as %s, but blkid says %s' % (what, walked[0], fstype)))
            else:
                out.append((False, '%s: walked as %s with %s; blkid says %s'
                            % (what, '/'.join(walked), errs(block), fstype)))
            continue
        why = 'not openable' if openable != 'openable' else 'blkid says %s' % fstype
        if walked:
            out.append((False, '%s: walked as %s, but it can\'t be walked (%s)' % (what, '/'.join(walked), why)))
        elif len(e) == 1:
            out.append((True, '%s: one error, not walked (%s): %s' % (what, why, e[0])))
        elif not e:
            out.append((False, '%s: no error and not walked, but it can\'t be walked (%s): one error expected'
                        % (what, why)))
        else:
            out.append((False, '%s: %s, but it can\'t be walked (%s): one error expected' % (what, errs(block), why)))
    for block in sorted(by_block):
        for name, _ in by_block[block]:
            out.append((False, 'volume %d (-B %d): %s: offered to the walk, not in LVM\'s metadata'
                        % (block, block, name)))
    for t in fs_out:
        out.append((True, 'a file system outside the pool volumes: %s' % t))
    for t in err_out:
        out.append((False, 'an error outside the pool volumes: %s' % t))
    return out


# --- Self-test ---------------------------------------------------------------

BACKUP = '''# Generated by LVM2 version 2.03.33(2)-RHEL9 (2025-05-05): Mon Nov 30 2026
contents = "Text Format Volume Group"
version = 1

tskvg {
\tid = "VGVGVG-0000-1111-2222-3333-4444-VGVGVG"
\tseqno = 14
\tstatus = ["RESIZEABLE", "READ", "WRITE"]
\textent_size = 8192\t\t# 4 Megabytes

\tphysical_volumes {

\t\tpv0 {
\t\t\tid = "PVPVPV-0000-1111-2222-3333-4444-PVPVPV"
\t\t\tdevice = "/dev/sdb1"\t# Hint only
\t\t}
\t}

\tlogical_volumes {

\t\txfs {
\t\t\tid = "AAAAAA-0000-1111-2222-3333-4444-AAAAAA"
\t\t\tsegment_count = 1

\t\t\tsegment1 {
\t\t\t\tstart_extent = 0
\t\t\t\ttype = "striped"
\t\t\t\tstripes = [
\t\t\t\t\t"pv0", 0
\t\t\t\t]
\t\t\t}
\t\t}

\t\tthinpool_tmeta {
\t\t\tid = "BBBBBB-0000-1111-2222-3333-4444-BBBBBB"
\t\t\tsegment_count = 0
\t\t}
\t}

}
'''

PSTAT = '''POOL CONTAINER INFORMATION
--------------------------------------------

Volume group VGVGVG-0000-1111-2222-3333-4444-VGVGVG
==============================================
Type: LVM
|
+-> Volume AAAAAA-0000-1111-2222-3333-4444-AAAAAA
|   ===========================================
|   Name: xfs
|
+-> Volume BBBBBB-0000-1111-2222-3333-4444-BBBBBB
|   ===========================================
|   Name: thinpool_tmeta
'''


FLAGS_BACKUP = '''tskvg {
\tid = "VGVGVG-0000-1111-2222-3333-4444-VGVGVG"
\tlogical_volumes {

\t\txfs {
\t\t\tid = "AAAAAA-0000-1111-2222-3333-4444-AAAAAA"
\t\t\tstatus = ["READ", "WRITE", "VISIBLE"]
\t\t\tsegment_count = 2

\t\t\tsegment1 {
\t\t\t\ttype = "striped"
\t\t\t\tstripe_count = 2
\t\t\t}
\t\t\tsegment2 {
\t\t\t\ttype = "linear"
\t\t\t}
\t\t}

\t\tpool {
\t\t\tid = "BBBBBB-0000-1111-2222-3333-4444-BBBBBB"
\t\t\tstatus = ["READ", "WRITE", "VISIBLE"]
\t\t\tsegment1 {
\t\t\t\ttype = "thin-pool"
\t\t\t\tmetadata = "pool_tmeta"
\t\t\t}
\t\t}

\t\tpool_tdata {
\t\t\tid = "CCCCCC-0000-1111-2222-3333-4444-CCCCCC"
\t\t\tstatus = ["READ", "WRITE"]
\t\t\tsegment1 {
\t\t\t\ttype = "striped"
\t\t\t}
\t\t}

\t\tmirror_rimage_0 {
\t\t\tid = "DDDDDD-0000-1111-2222-3333-4444-DDDDDD"
\t\t\tstatus = ["READ", "WRITE"]
\t\t\tsegment1 {
\t\t\t\ttype = "striped"
\t\t\t}
\t\t\tsegment2 {
\t\t\t\ttype = "raid1"
\t\t\t}
\t\t}
\t}
}
'''

WALK_BACKUP = FLAGS_BACKUP.replace('\t}\n}\n', '''
\t\tswap {
\t\t\tid = "EEEEEE-0000-1111-2222-3333-4444-EEEEEE"
\t\t\tstatus = ["READ", "WRITE", "VISIBLE"]
\t\t\tsegment1 {
\t\t\t\ttype = "striped"
\t\t\t}
\t\t}
\t}
}
''')

# blkid's TYPE of each visible volume, as the guest writes it.
WALK_TYPES = 'xfs\txfs\npool\t-\nswap\tswap\n'

WALK_RECORD = ('''#tsk-auto-walk v1
pool\t1048576
volume\t1\txfs\tvisible
fs\t1\txfs
volume\t2\tpool\tvisible
error\t2\tGeneral pool error (Block: 2)
volume\t5\tswap\tvisible
error\t5\tCannot determine file system type (Block: 5)
''')

FLAGS_LIST = (LIST_HEADER + '\n'
              '1\txfs\tvisible\topenable\n'
              '2\tpool\tvisible\tnot-openable\n'
              '3\tpool_tdata\thidden\topenable\n'
              '4\tmirror_rimage_0\thidden\tnot-openable\n')


def self_test():
    failed = []

    def check(name, cond):
        if not cond:
            failed.append(name)

    def fails(backup, pstat):
        return [text for ok, text in compare(backup, pstat) if not ok]

    vg = read_vgcfgbackup(BACKUP)
    check('vgcfgbackup: volume group', vg[:2] == ('tskvg', 'VGVGVG-0000-1111-2222-3333-4444-VGVGVG'))
    check('vgcfgbackup: volumes in order, ids of their own (not a segment\'s, not a PV\'s)',
          vg[2] == [('AAAAAA-0000-1111-2222-3333-4444-AAAAAA', 'xfs'),
                    ('BBBBBB-0000-1111-2222-3333-4444-BBBBBB', 'thinpool_tmeta')])
    check('pstat: read', read_pstat(PSTAT) == (vg[1], vg[2]))
    check('identical: no failure, three findings',
          fails(BACKUP, PSTAT) == [] and len(compare(BACKUP, PSTAT)) == 3)
    swapped = PSTAT.replace('AAAAAA', 'CCCCCC').replace('BBBBBB', 'AAAAAA').replace('CCCCCC', 'BBBBBB')
    check('identifiers swapped: both volumes fail', len(fails(BACKUP, swapped)) == 2)
    check('a name differs', len(fails(BACKUP, PSTAT.replace('Name: xfs', 'Name: xfs2'))) == 1)
    check('another volume group', len(fails(BACKUP, PSTAT.replace('group VGVGVG', 'group XGVGVG'))) == 1)
    one = PSTAT[:PSTAT.index('|\n+-> Volume BBBBBB')]
    check('a volume not listed', fails(BACKUP, one) == [
        'volume 2: thinpool_tmeta (BBBBBB-0000-1111-2222-3333-4444-BBBBBB) by LVM, not listed by pstat'])
    extra = PSTAT + '|\n+-> Volume DDDDDD-0000-1111-2222-3333-4444-DDDDDD\n' + LV_RULE + '\n|   Name: more\n'
    check('a volume too many', len(fails(BACKUP, extra)) == 1 and 'not in LVM' in fails(BACKUP, extra)[0])
    order = PSTAT.replace('xfs', 'X').replace('thinpool_tmeta', 'xfs').replace('X', 'thinpool_tmeta')
    check('names in another order', len(fails(BACKUP, order)) == 2)
    check('an added label is malformed output',
          len(fails(BACKUP, PSTAT.replace('|   Name: xfs\n', '|   Name: xfs\n|   Hidden: no\n'))) == 1)
    check('not an LVM pool', len(fails(BACKUP, PSTAT.replace('Type: LVM', 'Type: APFS'))) == 1)
    check('empty output (pstat failed)', len(fails(BACKUP, '')) == 1)
    check('truncated output', len(fails(BACKUP, PSTAT[:PSTAT.rindex('|   Name')])) == 1)
    check('no volumes: a volume group alone', read_pstat(PSTAT[:PSTAT.index('|\n')]) == (vg[1], []))
    check('malformed Ground truth', 'Ground truth' in fails(BACKUP.replace('\n}\n', '\n'), PSTAT)[0])

    def flag_fails(backup, listing):
        return [text for ok, text in compare_volumes(backup, listing) if not ok]

    lvs = read_metadata(FLAGS_BACKUP)[2]
    check('metadata: status and segment types per volume',
          [(lv['name'], lv['status'][-1], lv['types']) for lv in lvs] ==
          [('xfs', 'VISIBLE', ['striped', 'linear']), ('pool', 'VISIBLE', ['thin-pool']),
           ('pool_tdata', 'WRITE', ['striped']), ('mirror_rimage_0', 'WRITE', ['striped', 'raid1'])])
    check('flags: identical, four findings, no failure',
          flag_fails(FLAGS_BACKUP, FLAGS_LIST) == [] and
          len(compare_volumes(FLAGS_BACKUP, FLAGS_LIST)) == 4)
    check('flags: a striped volume flagged not openable fails',
          flag_fails(FLAGS_BACKUP, FLAGS_LIST.replace('xfs\tvisible\topenable', 'xfs\tvisible\tnot-openable')) ==
          ['volume 1: xfs, visible, openable by LVM\'s metadata, xfs, visible, not-openable (-B 1) by libtsk'])
    check('flags: the thin pool not flagged fails',
          len(flag_fails(FLAGS_BACKUP, FLAGS_LIST.replace('pool\tvisible\tnot-openable', 'pool\tvisible\topenable'))) == 1)
    check('flags: hidden shown as visible fails',
          len(flag_fails(FLAGS_BACKUP, FLAGS_LIST.replace('pool_tdata\thidden', 'pool_tdata\tvisible'))) == 1)
    check('flags: a wrong -B number fails',
          len(flag_fails(FLAGS_BACKUP, FLAGS_LIST.replace('3\tpool_tdata', '4\tpool_tdata'))) == 1)
    check('flags: a volume missing',
          flag_fails(FLAGS_BACKUP, FLAGS_LIST[:FLAGS_LIST.index('4\t')]) ==
          ['volume 4: mirror_rimage_0, hidden, not-openable by LVM, not listed by libtsk'])
    check('flags: a volume too many',
          len(flag_fails(FLAGS_BACKUP, FLAGS_LIST + '5\tmore\tvisible\topenable\n')) == 1)
    check('flags: no segments is not openable',
          expected_flags({'name': 'x', 'status': ['VISIBLE'], 'types': []}) == ('visible', 'not-openable'))
    check('flags: the harness\'s !error Manifest',
          'could not list' in flag_fails(FLAGS_BACKUP, '#tsk-manifest v1\n!error\tpool-open\tx\n')[0])
    check('flags: an empty list file', len(flag_fails(FLAGS_BACKUP, '')) == 1)
    check('flags: a malformed line', len(flag_fails(FLAGS_BACKUP, FLAGS_LIST + '5\tmore\tvisible\n')) == 1)
    check('flags: a volume without status is malformed Ground truth',
          'Ground truth' in flag_fails(FLAGS_BACKUP.replace('\t\t\tstatus = ["READ", "WRITE"]\n', '', 1), FLAGS_LIST)[0])
    check('flags: pstat\'s Ground truth sample has no status: malformed',
          'Ground truth' in flag_fails(BACKUP, FLAGS_LIST)[0])

    def walk_fails(record, backup=WALK_BACKUP, types=WALK_TYPES):
        return [text for ok, text in compare_walk(backup, types, record) if not ok]

    check('walk: as LVM says, no failure, one finding per volume and the pool',
          walk_fails(WALK_RECORD) == [] and len(compare_walk(WALK_BACKUP, WALK_TYPES, WALK_RECORD)) == 6)
    check('walk: a file system of another type',
          walk_fails(WALK_RECORD.replace('fs\t1\txfs', 'fs\t1\text4')) ==
          ['volume 1 (-B 1): xfs: walked as ext4, but blkid says xfs'])
    check('walk: a supported volume not walked, one error',
          walk_fails(WALK_RECORD.replace('fs\t1\txfs', 'error\t1\tsome error')) ==
          ['volume 1 (-B 1): xfs: not walked (1 error: some error), but it is openable and blkid says xfs'])
    check('walk: a walked volume with an error',
          len(walk_fails(WALK_RECORD.replace('fs\t1\txfs\n', 'fs\t1\txfs\nerror\t1\tx\n'))) == 1)
    check('walk: a hidden volume offered',
          walk_fails(WALK_RECORD + 'volume\t3\tpool_tdata\thidden\n') ==
          ['volume 3 (-B 3): pool_tdata: hidden, but offered to the walk'])
    check('walk: a hidden volume walked, with an error',
          len(walk_fails(WALK_RECORD + 'volume\t4\tmirror_rimage_0\thidden\nfs\t4\text4\nerror\t4\tx\n')) == 1)
    check('walk: a visible volume not offered',
          walk_fails(WALK_RECORD.replace('volume\t5\tswap\tvisible\nerror\t5\tCannot determine file system type (Block: 5)\n', '')) ==
          ['volume 5 (-B 5): swap: visible, but not offered to the walk'])
    check('walk: swap with no error',
          walk_fails(WALK_RECORD.replace('error\t5\tCannot determine file system type (Block: 5)\n', '')) ==
          ['volume 5 (-B 5): swap: no error and not walked, but it can\'t be walked (blkid says swap): one error expected'])
    check('walk: swap with two errors',
          len(walk_fails(WALK_RECORD + 'error\t5\tagain\n')) == 1)
    check('walk: the thin pool walked',
          len(walk_fails(WALK_RECORD.replace('error\t2\tGeneral pool error (Block: 2)', 'fs\t2\txfs'))) == 1)
    check('walk: offered under another name',
          len(walk_fails(WALK_RECORD.replace('volume\t1\txfs', 'volume\t1\tother'))) == 1)
    check('walk: offered twice',
          len(walk_fails(WALK_RECORD + 'volume\t1\txfs\tvisible\n')) == 1)
    check('walk: a volume not in the metadata',
          walk_fails(WALK_RECORD + 'volume\t6\tmore\tvisible\n') ==
          ['volume 6 (-B 6): more: offered to the walk, not in LVM\'s metadata'])
    check('walk: an error outside any pool volume',
          walk_fails(WALK_RECORD + 'error\t-\tCannot determine file system type\n') ==
          ['an error outside the pool volumes: Cannot determine file system type'])
    check('walk: a file system outside the pool is a note',
          walk_fails(WALK_RECORD + 'fs\t-\txfs\n') == [] and
          (True, 'a file system outside the pool volumes: xfs') in
          compare_walk(WALK_BACKUP, WALK_TYPES, WALK_RECORD + 'fs\t-\txfs\n'))
    check('walk: no pool', walk_fails(WALK_RECORD.replace('pool\t1048576\n', '')) ==
          ['the walk opened no pool'] + walk_fails(WALK_RECORD.replace('pool\t1048576\n', ''))[1:])
    check('walk: two pools', 'the walk opened 2 pools' in walk_fails(WALK_RECORD + 'pool\t0\n'))
    check('walk: the harness\'s !error Manifest',
          'the walk record' in walk_fails('#tsk-manifest v1\n!error\timg-open\tx\n')[0])
    check('walk: a malformed line', len(walk_fails(WALK_RECORD + 'fs\t1\n')) == 1)
    check('walk: a pool at the expected offset (a physical volume on the whole disk)',
          [t for ok, t in compare_walk(WALK_BACKUP, WALK_TYPES, WALK_RECORD, '1048576') if not ok] == [])
    check('walk: a pool elsewhere than expected',
          [t for ok, t in compare_walk(WALK_BACKUP, WALK_TYPES, WALK_RECORD, '0') if not ok] ==
          ['the walk opened its pool at byte 1048576, not at byte 0'])
    check('walk: blkid could not read an openable visible volume',
          walk_fails(WALK_RECORD, types='xfs\t?\npool\t-\nswap\tswap\n') ==
          ['Ground truth (vgcfgbackup, lv-types) is incomplete: blkid could not read the openable volume xfs'])
    check('walk: blkid could not read a volume that is not openable (the thin pool)',
          walk_fails(WALK_RECORD, types='xfs\txfs\npool\t?\nswap\tswap\n') == [])
    check('walk: a visible volume with no blkid type is malformed Ground truth',
          'Ground truth' in walk_fails(WALK_RECORD, types='xfs\txfs\npool\t-\n')[0])
    for name in failed:
        print('FAIL self-test: %s' % name)
    if failed:
        return 1
    print('PASS: pstat_check.py self-test')
    return 0


def main(argv):
    if argv == ['self-test']:
        return self_test()
    commands = {'compare': compare, 'compare-volumes': compare_volumes,
                'compare-walk': compare_walk}
    # The number of files each command reads.
    files = {'compare': 2, 'compare-volumes': 2, 'compare-walk': 3}
    extra = []
    if argv[:1] == ['compare-walk'] and len(argv) == 6 and argv[4] == '--pool-offset':
        extra = [argv[5]]
        argv = argv[:4]
    if not argv or argv[0] not in commands or len(argv) != files[argv[0]] + 1:
        sys.stderr.write(__doc__)
        return 2
    texts = []
    for path in argv[1:]:
        with open(path) as f:
            texts.append(f.read())
    rc = 0
    for ok, text in commands[argv[0]](*(texts + extra)):
        print('%s %s' % ('OK  ' if ok else 'FAIL', text))
        rc = rc or (0 if ok else 1)
    return rc


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
