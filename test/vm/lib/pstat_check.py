#!/usr/bin/env python3
"""The pool volume list check (test/vm/README.md, "Gate 3: pool volume list"; #66).

    pstat_check.py compare VGCFGBACKUP PSTAT-OUT   # exit 1 if they differ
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

`compare` prints one line per finding: "OK   <text>" or "FAIL <text>".
"""

import re
import sys


class Malformed(Exception):
    pass


def read_vgcfgbackup(text):
    """(volume group name, its id, [(logical volume id, name), ...] in the
    metadata's order) from the text vgcfgbackup wrote: sections open with
    "name {" and close with "}", logical volumes are the sections directly
    inside logical_volumes, which is inside the volume group's."""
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
                lvs.append([None, path[2]])
            continue
        if line == '}':
            if not path:
                raise Malformed('a "}" with no open section')
            path.pop()
            continue
        m = re.fullmatch(r'id\s*=\s*"([^"]*)"', line)
        if not m:
            continue
        if len(path) == 1 and vg_id is None:
            vg_id = m.group(1)
        elif len(path) == 3 and path[1] == 'logical_volumes':
            lvs[-1][0] = m.group(1)
    if path:
        raise Malformed('section %s is not closed' % path[-1])
    if vg_name is None or vg_id is None:
        raise Malformed('no volume group with an id')
    for ident, name in lvs:
        if ident is None:
            raise Malformed('logical volume %s has no id' % name)
    return vg_name, vg_id, [tuple(lv) for lv in lvs]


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
    for name in failed:
        print('FAIL self-test: %s' % name)
    if failed:
        return 1
    print('PASS: pstat_check.py self-test')
    return 0


def main(argv):
    if argv == ['self-test']:
        return self_test()
    if len(argv) != 3 or argv[0] != 'compare':
        sys.stderr.write(__doc__)
        return 2
    with open(argv[1]) as f:
        backup = f.read()
    with open(argv[2]) as f:
        pstat = f.read()
    rc = 0
    for ok, text in compare(backup, pstat):
        print('%s %s' % ('OK  ' if ok else 'FAIL', text))
        rc = rc or (0 if ok else 1)
    return rc


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
