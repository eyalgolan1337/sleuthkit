#!/usr/bin/env python3
"""The pool volume list check (test/vm/README.md, "Gate 3: pool volume list"; #66).

    pstat_check.py compare VGCFGBACKUP PSTAT-OUT   # exit 1 if they differ
    pstat_check.py compare-volumes VGCFGBACKUP LIST  # the pool volume flags check (#70)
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

Both print one line per finding: "OK   <text>" or "FAIL <text>".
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
    for name in failed:
        print('FAIL self-test: %s' % name)
    if failed:
        return 1
    print('PASS: pstat_check.py self-test')
    return 0


def main(argv):
    if argv == ['self-test']:
        return self_test()
    commands = {'compare': compare, 'compare-volumes': compare_volumes}
    if len(argv) != 3 or argv[0] not in commands:
        sys.stderr.write(__doc__)
        return 2
    with open(argv[1]) as f:
        backup = f.read()
    with open(argv[2]) as f:
        output = f.read()
    rc = 0
    for ok, text in commands[argv[0]](backup, output):
        print('%s %s' % ('OK  ' if ok else 'FAIL', text))
        rc = rc or (0 if ok else 1)
    return rc


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
